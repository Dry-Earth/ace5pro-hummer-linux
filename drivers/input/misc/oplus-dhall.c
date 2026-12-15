// SPDX-License-Identifier: GPL-2.0
/*
 * OnePlus alert slider hall sensor (stock "oplus,dhall-ak09970").
 *
 * The sensor is an AKM AK09973D class 3D hall IC sitting on the hub I2C bus
 * at 0x10. The stock DT calls it AK09970; the chip reports company ID 0x48
 * and device ID 0xC1, which is the AK09973D ID, and speaks the 16-bit
 * register layout of that part.
 *
 * Each read from the 0x17 "burst" address returns the status byte followed
 * by HZ, HY and HX as big-endian 16-bit two's complement words:
 *
 *	byte 0: ST	(bit 0 = DRDY)
 *	byte 1-2: HZ
 *	byte 3-4: HY
 *	byte 5-6: HX
 *
 * Registers are not read atomically against the measurement engine: in
 * continuous mode a burst read can tear across an update. We therefore
 * trigger a single measurement per poll (CNTL2 = 0x01), wait for DRDY and
 * only then read the data. On the Ace 5 Pro the slider moves a magnet that
 * changes HX by thousands of counts between the three detents:
 *
 *	up:	HX ~= +9100
 *	middle:	HX ~= +330
 *	down:	HX ~= -9490
 *
 * The detent noise is a few counts, so plain thresholds with a small
 * debounce are more than enough; intermediate values while sliding are
 * discarded by the debounce.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

#define DHALL_REG_WIA		0x00
#define DHALL_REG_DATA		0x17
#define DHALL_REG_CNTL2		0x21
#define DHALL_REG_SRST		0x30

#define DHALL_WIA_COMPANY	0x48
#define DHALL_WIA_DEVICE	0xc1

#define DHALL_ST_DRDY		BIT(0)

#define DHALL_CNTL2_SINGLE	0x01

/* HX thresholds between the three detents (counts). */
#define DHALL_UP_MIN		4700	/* above: up */
#define DHALL_DOWN_MAX		-4580	/* below: down */

#define DHALL_POLL_MS		100
#define DHALL_DEBOUNCE		3	/* consecutive identical samples */

enum dhall_pos {
	DHALL_POS_UP,
	DHALL_POS_MID,
	DHALL_POS_DOWN,
	DHALL_POS_UNKNOWN,
};

static const unsigned int dhall_keycode[] = {
	[DHALL_POS_UP] = KEY_F1,
	[DHALL_POS_MID] = KEY_F2,
	[DHALL_POS_DOWN] = KEY_F3,
};

struct dhall {
	struct i2c_client *client;
	struct input_dev *input;
	struct regulator *vcc;
	struct delayed_work work;
	struct mutex lock;
	int state;
	int candidate;
	unsigned int stable;
};

static int dhall_read(struct dhall *d, u8 reg, u8 *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = d->client->addr,
			.len = 1,
			.buf = &reg,
		}, {
			.addr = d->client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(d->client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;

	return ret == ARRAY_SIZE(msgs) ? 0 : -EIO;
}

static int dhall_write(struct dhall *d, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = d->client->addr,
		.len = sizeof(buf),
		.buf = buf,
	};
	int ret;

	ret = i2c_transfer(d->client->adapter, &msg, 1);
	if (ret < 0)
		return ret;

	return ret == 1 ? 0 : -EIO;
}

static int dhall_measure(struct dhall *d, s16 *hx)
{
	u8 buf[7];
	int ret;
	int tries;

	ret = dhall_write(d, DHALL_REG_CNTL2, DHALL_CNTL2_SINGLE);
	if (ret)
		return ret;

	for (tries = 0; tries < 3; tries++) {
		usleep_range(15000, 20000);

		ret = dhall_read(d, DHALL_REG_DATA, buf, sizeof(buf));
		if (ret)
			return ret;

		if (buf[0] & DHALL_ST_DRDY) {
			*hx = (s16)((buf[5] << 8) | buf[6]);
			return 0;
		}
	}

	return -ETIMEDOUT;
}

static int dhall_classify(s16 hx)
{
	if (hx > DHALL_UP_MIN)
		return DHALL_POS_UP;
	if (hx < DHALL_DOWN_MAX)
		return DHALL_POS_DOWN;
	return DHALL_POS_MID;
}

static void dhall_report(struct dhall *d, int pos)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(dhall_keycode); i++)
		input_report_key(d->input, dhall_keycode[i], i == pos);
	input_sync(d->input);
}

static void dhall_poll(struct work_struct *work)
{
	struct dhall *d = container_of(to_delayed_work(work), struct dhall,
				       work);
	s16 hx;
	int pos;

	mutex_lock(&d->lock);

	if (dhall_measure(d, &hx) == 0) {
		pos = dhall_classify(hx);

		if (pos == d->state) {
			d->candidate = pos;
			d->stable = 0;
		} else if (pos == d->candidate) {
			if (++d->stable >= DHALL_DEBOUNCE) {
				d->state = pos;
				d->stable = 0;
				dhall_report(d, pos);
			}
		} else {
			d->candidate = pos;
			d->stable = 1;
		}
	}

	mutex_unlock(&d->lock);

	schedule_delayed_work(&d->work, msecs_to_jiffies(DHALL_POLL_MS));
}

static void dhall_cancel_work(void *data)
{
	struct dhall *d = data;

	cancel_delayed_work_sync(&d->work);
}

static int dhall_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct dhall *d;
	u8 wia[2];
	s16 hx;
	int ret;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	d->client = client;
	mutex_init(&d->lock);
	d->state = DHALL_POS_UNKNOWN;
	d->candidate = DHALL_POS_UNKNOWN;

	d->vcc = devm_regulator_get(dev, "vcc_1v8");
	if (IS_ERR(d->vcc))
		return dev_err_probe(dev, PTR_ERR(d->vcc),
				     "failed to get vcc_1v8 supply\n");

	ret = regulator_enable(d->vcc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable vcc_1v8\n");

	msleep(20);

	ret = dhall_read(d, DHALL_REG_WIA, wia, sizeof(wia));
	if (ret) {
		dev_err_probe(dev, ret, "failed to read chip ID\n");
		goto err_disable;
	}

	if (wia[0] != DHALL_WIA_COMPANY || wia[1] != DHALL_WIA_DEVICE) {
		dev_err(dev, "unexpected chip ID %02x:%02x\n", wia[0], wia[1]);
		ret = -ENODEV;
		goto err_disable;
	}

	/* Soft reset so that the part starts from its OTP defaults. */
	dhall_write(d, DHALL_REG_SRST, 0x01);
	msleep(2);
	dhall_write(d, DHALL_REG_SRST, 0x00);
	msleep(10);

	d->input = devm_input_allocate_device(dev);
	if (!d->input) {
		ret = -ENOMEM;
		goto err_disable;
	}

	d->input->name = "oplus-dhall";
	d->input->id.bustype = BUS_I2C;
	d->input->dev.parent = dev;

	input_set_capability(d->input, EV_KEY, dhall_keycode[DHALL_POS_UP]);
	input_set_capability(d->input, EV_KEY, dhall_keycode[DHALL_POS_MID]);
	input_set_capability(d->input, EV_KEY, dhall_keycode[DHALL_POS_DOWN]);

	ret = input_register_device(d->input);
	if (ret) {
		dev_err_probe(dev, ret, "failed to register input device\n");
		goto err_disable;
	}

	if (dhall_measure(d, &hx) == 0) {
		d->state = dhall_classify(hx);
		dhall_report(d, d->state);
		dev_info(dev, "initial slider position %d (hx=%d)\n",
			 d->state, hx);
	}

	INIT_DELAYED_WORK(&d->work, dhall_poll);
	ret = devm_add_action_or_reset(dev, dhall_cancel_work, d);
	if (ret)
		goto err_disable;

	schedule_delayed_work(&d->work, msecs_to_jiffies(DHALL_POLL_MS));

	return 0;

err_disable:
	regulator_disable(d->vcc);
	return ret;
}

static const struct of_device_id dhall_of_match[] = {
	{ .compatible = "oplus,dhall-ak09970" },
	{ }
};
MODULE_DEVICE_TABLE(of, dhall_of_match);

static const struct i2c_device_id dhall_id[] = {
	{ "dk-dhall-ak09970" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, dhall_id);

static struct i2c_driver dhall_driver = {
	.driver = {
		.name = "oplus-dhall",
		.of_match_table = dhall_of_match,
	},
	.probe = dhall_probe,
	.id_table = dhall_id,
};
module_i2c_driver(dhall_driver);

MODULE_DESCRIPTION("OnePlus alert slider hall sensor driver");
MODULE_LICENSE("GPL");
