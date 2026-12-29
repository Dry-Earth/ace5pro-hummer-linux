// SPDX-License-Identifier: GPL-2.0-only
/*
 * Dongwoon Anatech DW9784/DW9828 OIS controller for the OnePlus Ace 5 Pro
 * (hummer) main camera. The chip runs OIS firmware from its own flash and
 * has an on-chip gyro; the vendor OISDriver data names it dw9828_ois at
 * 7-bit address 0x0e on CCI0 master 1. Register setup follows the
 * Fairphone 6 / Motorola DW9784 OIS driver (Dongwoon GPL-2.0 sequences).
 *
 * The driver only powers and configures the OIS chip. Mode is exposed as
 * sysfs: 0 = OIS on (stabilisation), 1 = servo on (centred), 2 = servo off.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/kstrtox.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/sysfs.h>

#include <media/v4l2-cci.h>

#define DW9784_REG_CHIP_EN		CCI_REG16(0xd000)
#define DW9784_REG_DSP_CTRL		CCI_REG16(0xd001)
#define DW9784_REG_LOGIC_RESET		CCI_REG16(0xd002)
#define DW9784_REG_CHIP_ID		CCI_REG16(0x7000)
#define DW9784_CHIP_ID			0x9784
#define DW9784_CHIP_ID_9828		0x9828
#define DW9784_REG_FW_VERSION		CCI_REG16(0x7001)
#define DW9784_REG_FW_DATE		CCI_REG16(0x7002)
#define DW9784_REG_CHECKSUM		CCI_REG16(0x700d)
#define DW9784_REG_OIS_STATUS		CCI_REG16(0x7010)
#define DW9784_REG_OIS_MODE		CCI_REG16(0x7011)
#define DW9784_REG_CONTROL_MODE		CCI_REG16(0x7012)
#define DW9784_REG_USER_PROTECT		CCI_REG16(0xebf1)
#define DW9784_USER_PROTECT_MAGIC	0x56fa
#define DW9784_CONTROL_MODE_USER	0x0001
#define DW9784_OIS_MODE_ON		0x0000
#define DW9784_OIS_MODE_SERVO_ON	0x0001
#define DW9784_OIS_MODE_SERVO_OFF	0x0002

#define DW9784_DEFAULT_MODE		DW9784_OIS_MODE_ON

static const char * const dw9784_supply_names[] = {
	"vio",	/* digital I/O, 1.8 V (stock cam_vio, L5M) */
	"vdd",	/* OIS core/AF rail, 2.8 V (stock cam_vaf, L7M) */
};

struct dw9784 {
	struct device *dev;
	struct regmap *cci;
	struct regulator_bulk_data supplies[ARRAY_SIZE(dw9784_supply_names)];
	struct mutex lock;
	bool powered;
	u64 chip_id;
	u64 fw_version;
	u64 status;
	int mode;
};

static int dw9784_power_on(struct dw9784 *d)
{
	int ret, i;

	if (d->powered)
		return 0;

	for (i = 0; i < ARRAY_SIZE(d->supplies); i++) {
		ret = regulator_enable(d->supplies[i].consumer);
		if (ret) {
			while (i--)
				regulator_disable(d->supplies[i].consumer);
			return ret;
		}
	}
	usleep_range(10000, 11000);
	d->powered = true;
	return 0;
}

static void dw9784_power_off(struct dw9784 *d)
{
	if (!d->powered)
		return;
	cci_write(d->cci, DW9784_REG_CHIP_EN, 0, NULL);
	regulator_bulk_disable(ARRAY_SIZE(d->supplies), d->supplies);
	d->powered = false;
}

static int dw9784_chip_init(struct dw9784 *d, int mode)
{
	u64 status = 0;
	int ret = 0, retries = 50;

	cci_write(d->cci, DW9784_REG_CHIP_EN, 1, &ret);
	if (ret)
		return ret;
	usleep_range(4000, 5000);

	cci_write(d->cci, DW9784_REG_LOGIC_RESET, 1, &ret);
	if (ret)
		return ret;
	usleep_range(4000, 5000);

	cci_write(d->cci, DW9784_REG_DSP_CTRL, 1, &ret);
	if (ret)
		return ret;
	/* Gyro self-test needs 25 ms after DSP start. */
	usleep_range(25000, 26000);

	cci_write(d->cci, DW9784_REG_USER_PROTECT,
		  DW9784_USER_PROTECT_MAGIC, &ret);
	if (ret)
		return ret;

	cci_write(d->cci, DW9784_REG_CONTROL_MODE,
		  DW9784_CONTROL_MODE_USER, &ret);
	if (ret)
		return ret;
	usleep_range(1000, 1500);

	cci_write(d->cci, DW9784_REG_OIS_MODE, mode, &ret);
	if (ret)
		return ret;

	do {
		ret = cci_read(d->cci, DW9784_REG_OIS_STATUS, &status, NULL);
		if (!ret && status)
			break;
		usleep_range(2000, 2500);
	} while (--retries);

	if (ret)
		return ret;

	d->status = status;
	d->mode = mode;
	return 0;
}

static int dw9784_read_info(struct dw9784 *d)
{
	u64 id = 0, fw = 0, date = 0, csum = 0;
	int ret = 0;

	cci_read(d->cci, DW9784_REG_CHIP_ID, &id, &ret);
	if (ret)
		return ret;
	cci_read(d->cci, DW9784_REG_FW_VERSION, &fw, &ret);
	if (ret)
		return ret;
	cci_read(d->cci, DW9784_REG_FW_DATE, &date, &ret);
	if (ret)
		return ret;
	cci_read(d->cci, DW9784_REG_CHECKSUM, &csum, &ret);
	if (ret)
		return ret;

	d->chip_id = id;
	d->fw_version = fw;
	dev_info(d->dev,
		 "chip 0x%04llx fw 0x%04llx date 0x%04llx checksum 0x%04llx\n",
		 id, fw, date, csum);

	if (id != DW9784_CHIP_ID && id != DW9784_CHIP_ID_9828)
		dev_warn(d->dev, "unknown DW9784/DW9828 chip id 0x%04llx\n", id);
	return 0;
}

static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct dw9784 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", d->mode);
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct dw9784 *d = dev_get_drvdata(dev);
	int mode, ret;

	if (kstrtoint(buf, 0, &mode) || mode < 0 || mode > 2)
		return -EINVAL;

	mutex_lock(&d->lock);
	if (!d->powered) {
		ret = -ENODEV;
	} else {
		ret = cci_write(d->cci, DW9784_REG_OIS_MODE, mode, NULL);
		if (!ret)
			d->mode = mode;
	}
	mutex_unlock(&d->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(mode);

static ssize_t status_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct dw9784 *d = dev_get_drvdata(dev);
	u64 status = 0;
	int ret;

	mutex_lock(&d->lock);
	if (!d->powered) {
		ret = -ENODEV;
	} else {
		ret = cci_read(d->cci, DW9784_REG_OIS_STATUS, &status, NULL);
		if (!ret)
			d->status = status;
	}
	mutex_unlock(&d->lock);
	return ret ? ret : sysfs_emit(buf, "0x%04llx\n", status);
}
static DEVICE_ATTR_RO(status);

static ssize_t chip_id_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct dw9784 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "0x%04llx 0x%04llx\n", d->chip_id,
			  d->fw_version);
}
static DEVICE_ATTR_RO(chip_id);

static struct attribute *dw9784_attrs[] = {
	&dev_attr_mode.attr,
	&dev_attr_status.attr,
	&dev_attr_chip_id.attr,
	NULL,
};
static const struct attribute_group dw9784_attr_group = {
	.attrs = dw9784_attrs,
};

static int dw9784_suspend(struct device *dev)
{
	struct dw9784 *d = dev_get_drvdata(dev);

	mutex_lock(&d->lock);
	dw9784_power_off(d);
	mutex_unlock(&d->lock);
	return 0;
}

static int dw9784_resume(struct device *dev)
{
	struct dw9784 *d = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&d->lock);
	ret = dw9784_power_on(d);
	if (!ret)
		ret = dw9784_chip_init(d, d->mode);
	mutex_unlock(&d->lock);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(dw9784_pm_ops, dw9784_suspend, dw9784_resume);

static int dw9784_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct dw9784 *d;
	int ret, i;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	d->dev = dev;
	d->mode = DW9784_DEFAULT_MODE;
	mutex_init(&d->lock);
	i2c_set_clientdata(client, d);

	d->cci = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(d->cci))
		return dev_err_probe(dev, PTR_ERR(d->cci), "failed to init CCI\n");

	for (i = 0; i < ARRAY_SIZE(d->supplies); i++)
		d->supplies[i].supply = dw9784_supply_names[i];
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(d->supplies), d->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	pm_runtime_enable(dev);
	ret = pm_runtime_resume_and_get(dev);
	if (ret) {
		pm_runtime_disable(dev);
		return dev_err_probe(dev, ret, "failed to enable camera power domain\n");
	}

	ret = dw9784_power_on(d);
	if (ret)
		goto err_rpm;

	ret = dw9784_read_info(d);
	if (ret)
		goto err_off;

	ret = dw9784_chip_init(d, d->mode);
	if (ret)
		goto err_off;

	ret = devm_device_add_group(dev, &dw9784_attr_group);
	if (ret)
		goto err_off;

	dev_info(dev, "OIS configured, mode %d status 0x%04llx\n",
		 d->mode, d->status);
	return 0;

err_off:
	dw9784_power_off(d);
err_rpm:
	pm_runtime_put_sync(dev);
	pm_runtime_disable(dev);
	return dev_err_probe(dev, ret, "OIS init failed\n");
}

static void dw9784_remove(struct i2c_client *client)
{
	struct dw9784 *d = i2c_get_clientdata(client);

	dw9784_power_off(d);
	pm_runtime_put_sync(&client->dev);
	pm_runtime_disable(&client->dev);
}

static const struct i2c_device_id dw9784_id[] = {
	{ "dw9784" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, dw9784_id);

static const struct of_device_id dw9784_of_match[] = {
	{ .compatible = "dongwoon,dw9784" },
	{ }
};
MODULE_DEVICE_TABLE(of, dw9784_of_match);

static struct i2c_driver dw9784_driver = {
	.driver = {
		.name = "dw9784",
		.pm = &dw9784_pm_ops,
		.of_match_table = dw9784_of_match,
	},
	.probe = dw9784_probe,
	.remove = dw9784_remove,
	.id_table = dw9784_id,
};
module_i2c_driver(dw9784_driver);

MODULE_DESCRIPTION("Dongwoon DW9784/DW9828 OIS controller");
MODULE_LICENSE("GPL");
