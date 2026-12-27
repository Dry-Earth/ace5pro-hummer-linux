// SPDX-License-Identifier: GPL-2.0
/*
 * OmniVision OV02B10 2MP macro CMOS image sensor driver.
 *
 * The 1600x1200 register table and power-on sequence come from the GPL-2.0
 * Rockchip ov02b10 driver (Copyright (C) 2020 Rockchip Electronics Co., Ltd.).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define OV02B10_REG_PAGE_SEL			CCI_REG8(0xfd)
#define OV02B10_REG_CHIP_ID_HI			CCI_REG8(0x02)
#define OV02B10_REG_CHIP_ID_LO			CCI_REG8(0x03)
#define OV02B10_CHIP_ID				0x022b

#define OV02B10_REG_EXPOSURE_HI			CCI_REG8(0x0e)
#define OV02B10_REG_EXPOSURE_LO			CCI_REG8(0x0f)
#define OV02B10_REG_VBLANK_HI			CCI_REG8(0x14)
#define OV02B10_REG_VBLANK_LO			CCI_REG8(0x15)
#define OV02B10_REG_ANALOG_GAIN			CCI_REG8(0x22)
#define OV02B10_REG_DIGITAL_GAIN		CCI_REG8(0x9b)
#define OV02B10_REG_RESTART			CCI_REG8(0xfe)
#define OV02B10_REG_STREAM			CCI_REG8(0xfb)
#define OV02B10_STREAM_ON			0x01
#define OV02B10_STREAM_OFF			0x00

#define OV02B10_XCLK_FREQ			24000000
#define OV02B10_LINK_FREQ			360000000LL
/*
 * Measured on the OnePlus Ace 5 Pro: frame time grows by 28.5 us per line of
 * vertical blanking, so a 1708-pixel line takes about 28.5 us and the pixel
 * clock is 60 MHz.  Reporting 288 MHz made userspace under-estimate exposure
 * and blanking by nearly 5x: a 100 ms preview exposure became a 480 ms frame
 * at 2 fps instead of 10 fps.
 */
#define OV02B10_PIXEL_RATE			60000000ULL

#define OV02B10_WIDTH				1600
#define OV02B10_HEIGHT				1200
#define OV02B10_HTS				1708
#define OV02B10_VBLANK_DEF			8
#define OV02B10_VBLANK_MAX			(0xffff - OV02B10_HEIGHT)
#define OV02B10_EXPOSURE_MIN			4
#define OV02B10_EXPOSURE_DEFAULT		0x02ea
#define OV02B10_EXPOSURE_MARGIN			7

#define OV02B10_GAIN_MIN			0x10
#define OV02B10_GAIN_MAX			0x3ff
#define OV02B10_GAIN_DEFAULT			0x10

static const char * const ov02b10_supply_names[] = {
	"avdd",
	"dovdd",
};

static const s64 ov02b10_link_freqs[] = {
	OV02B10_LINK_FREQ,
};

static const struct cci_reg_sequence ov02b10_init_regs[] = {
	{ CCI_REG8(0xfc), 0x01 }, { CCI_REG8(0xfd), 0x00 }, { CCI_REG8(0xfd), 0x00 }, { CCI_REG8(0x24), 0x02 },
	{ CCI_REG8(0x25), 0x06 }, { CCI_REG8(0x29), 0x03 }, { CCI_REG8(0x2a), 0x34 }, { CCI_REG8(0x1e), 0x17 },
	{ CCI_REG8(0x33), 0x07 }, { CCI_REG8(0x35), 0x07 }, { CCI_REG8(0x4a), 0x0c }, { CCI_REG8(0x3a), 0x05 },
	{ CCI_REG8(0x3b), 0x02 }, { CCI_REG8(0x3e), 0x00 }, { CCI_REG8(0x46), 0x01 }, { CCI_REG8(0x6d), 0x03 },
	{ CCI_REG8(0xfd), 0x01 }, { CCI_REG8(0x0e), 0x02 }, { CCI_REG8(0x0f), 0x1a }, { CCI_REG8(0x18), 0x00 },
	{ CCI_REG8(0x22), 0xff }, { CCI_REG8(0x23), 0x02 }, { CCI_REG8(0x17), 0x2c }, { CCI_REG8(0x19), 0x20 },
	{ CCI_REG8(0x1b), 0x06 }, { CCI_REG8(0x1c), 0x04 }, { CCI_REG8(0x20), 0x03 }, { CCI_REG8(0x30), 0x01 },
	{ CCI_REG8(0x33), 0x01 }, { CCI_REG8(0x31), 0x0a }, { CCI_REG8(0x32), 0x09 }, { CCI_REG8(0x38), 0x01 },
	{ CCI_REG8(0x39), 0x01 }, { CCI_REG8(0x3a), 0x01 }, { CCI_REG8(0x3b), 0x01 }, { CCI_REG8(0x4f), 0x04 },
	{ CCI_REG8(0x4e), 0x05 }, { CCI_REG8(0x50), 0x01 }, { CCI_REG8(0x35), 0x0c }, { CCI_REG8(0x45), 0x2a },
	{ CCI_REG8(0x46), 0x2a }, { CCI_REG8(0x47), 0x2a }, { CCI_REG8(0x48), 0x2a }, { CCI_REG8(0x4a), 0x2c },
	{ CCI_REG8(0x4b), 0x2c }, { CCI_REG8(0x4c), 0x2c }, { CCI_REG8(0x4d), 0x2c }, { CCI_REG8(0x56), 0x3a },
	{ CCI_REG8(0x57), 0x0a }, { CCI_REG8(0x58), 0x24 }, { CCI_REG8(0x59), 0x20 }, { CCI_REG8(0x5a), 0x0a },
	{ CCI_REG8(0x5b), 0xff }, { CCI_REG8(0x37), 0x0a }, { CCI_REG8(0x42), 0x0e }, { CCI_REG8(0x68), 0x90 },
	{ CCI_REG8(0x69), 0xcd }, { CCI_REG8(0x6a), 0x8f }, { CCI_REG8(0x7c), 0x0a }, { CCI_REG8(0x7d), 0x0a },
	{ CCI_REG8(0x7e), 0x0a }, { CCI_REG8(0x7f), 0x08 }, { CCI_REG8(0x83), 0x14 }, { CCI_REG8(0x84), 0x14 },
	{ CCI_REG8(0x86), 0x14 }, { CCI_REG8(0x87), 0x07 }, { CCI_REG8(0x88), 0x0f }, { CCI_REG8(0x94), 0x02 },
	{ CCI_REG8(0x98), 0xd1 }, { CCI_REG8(0xfe), 0x02 }, { CCI_REG8(0xfd), 0x03 }, { CCI_REG8(0x97), 0x6c },
	{ CCI_REG8(0x98), 0x60 }, { CCI_REG8(0x99), 0x60 }, { CCI_REG8(0x9a), 0x6c }, { CCI_REG8(0xa1), 0x40 },
	{ CCI_REG8(0xaf), 0x04 }, { CCI_REG8(0xb1), 0x40 }, { CCI_REG8(0xae), 0x0d }, { CCI_REG8(0x88), 0x5b },
	{ CCI_REG8(0x89), 0x7c }, { CCI_REG8(0xb4), 0x05 }, { CCI_REG8(0x8c), 0x40 }, { CCI_REG8(0x8e), 0x40 },
	{ CCI_REG8(0x90), 0x40 }, { CCI_REG8(0x92), 0x40 }, { CCI_REG8(0x9b), 0x46 }, { CCI_REG8(0xac), 0x40 },
	{ CCI_REG8(0xfd), 0x00 }, { CCI_REG8(0x5a), 0x15 }, { CCI_REG8(0x74), 0x01 }, { CCI_REG8(0xfd), 0x00 },
	{ CCI_REG8(0x50), 0x40 }, { CCI_REG8(0x52), 0xb0 }, { CCI_REG8(0xfd), 0x01 }, { CCI_REG8(0x03), 0x70 },
	{ CCI_REG8(0x05), 0x10 }, { CCI_REG8(0x07), 0x20 }, { CCI_REG8(0x09), 0xb0 }, { CCI_REG8(0xfd), 0x03 },
	{ CCI_REG8(0xc2), 0x01 },
};

struct ov02b10 {
	struct device *dev;
	struct regmap *regmap;
	struct clk *xclk;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[ARRAY_SIZE(ov02b10_supply_names)];

	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;
};

static inline struct ov02b10 *to_ov02b10(struct v4l2_subdev *sd)
{
	return container_of(sd, struct ov02b10, sd);
}

static int ov02b10_set_gain(struct ov02b10 *ov02b10, u32 val)
{
	u8 again, dgain;
	int ret = 0;

	if (val > 248) {
		again = 248;
		dgain = min_t(u32, val * 64 / 248, 0xff);
	} else {
		again = val;
		dgain = 64;
	}

	cci_write(ov02b10->regmap, OV02B10_REG_PAGE_SEL, 0x01, &ret);
	cci_write(ov02b10->regmap, OV02B10_REG_ANALOG_GAIN, again, &ret);
	cci_write(ov02b10->regmap, OV02B10_REG_PAGE_SEL, 0x03, &ret);
	cci_write(ov02b10->regmap, OV02B10_REG_DIGITAL_GAIN, dgain, &ret);
	cci_write(ov02b10->regmap, OV02B10_REG_RESTART, 0x02, &ret);
	return ret;
}

static int ov02b10_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ov02b10 *ov02b10 = container_of(ctrl->handler, struct ov02b10,
					     ctrl_handler);
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 exp_max = OV02B10_HEIGHT + ctrl->val - OV02B10_EXPOSURE_MARGIN;

		ret = __v4l2_ctrl_modify_range(ov02b10->exposure,
					       OV02B10_EXPOSURE_MIN, exp_max, 1,
					       min_t(s64, ov02b10->exposure->val, exp_max));
		if (ret)
			return ret;
	}

	if (!pm_runtime_get_if_in_use(ov02b10->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		cci_write(ov02b10->regmap, OV02B10_REG_PAGE_SEL, 0x01, &ret);
		cci_write(ov02b10->regmap, OV02B10_REG_VBLANK_HI,
			  (ctrl->val >> 8) & 0xff, &ret);
		cci_write(ov02b10->regmap, OV02B10_REG_VBLANK_LO,
			  ctrl->val & 0xff, &ret);
		cci_write(ov02b10->regmap, OV02B10_REG_RESTART, 0x02, &ret);
		break;
	case V4L2_CID_EXPOSURE:
		cci_write(ov02b10->regmap, OV02B10_REG_PAGE_SEL, 0x01, &ret);
		cci_write(ov02b10->regmap, OV02B10_REG_EXPOSURE_HI,
			  (ctrl->val >> 8) & 0xff, &ret);
		cci_write(ov02b10->regmap, OV02B10_REG_EXPOSURE_LO,
			  ctrl->val & 0xff, &ret);
		cci_write(ov02b10->regmap, OV02B10_REG_RESTART, 0x02, &ret);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = ov02b10_set_gain(ov02b10, ctrl->val);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	pm_runtime_put(ov02b10->dev);
	return ret;
}

static const struct v4l2_ctrl_ops ov02b10_ctrl_ops = {
	.s_ctrl = ov02b10_set_ctrl,
};

static int ov02b10_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;
	code->code = MEDIA_BUS_FMT_SBGGR10_1X10;
	return 0;
}

static int ov02b10_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index > 0 || fse->code != MEDIA_BUS_FMT_SBGGR10_1X10)
		return -EINVAL;
	fse->min_width = OV02B10_WIDTH;
	fse->max_width = OV02B10_WIDTH;
	fse->min_height = OV02B10_HEIGHT;
	fse->max_height = OV02B10_HEIGHT;
	return 0;
}

static int ov02b10_set_fmt(struct v4l2_subdev *sd,
			  const struct v4l2_subdev_client_info *ci,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *fmt)
{
	fmt->format.width = OV02B10_WIDTH;
	fmt->format.height = OV02B10_HEIGHT;
	fmt->format.code = MEDIA_BUS_FMT_SBGGR10_1X10;
	fmt->format.field = V4L2_FIELD_NONE;
	fmt->format.colorspace = V4L2_COLORSPACE_RAW;

	*v4l2_subdev_state_get_format(state, fmt->pad) = fmt->format;
	return 0;
}

static int ov02b10_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.format = {
			.width = OV02B10_WIDTH,
			.height = OV02B10_HEIGHT,
			.code = MEDIA_BUS_FMT_SBGGR10_1X10,
			.field = V4L2_FIELD_NONE,
			.colorspace = V4L2_COLORSPACE_RAW,
		},
	};

	*v4l2_subdev_state_get_format(state, 0) = fmt.format;
	return 0;
}

static int ov02b10_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 u32 pad, u64 streams_mask)
{
	struct ov02b10 *ov02b10 = to_ov02b10(sd);
	int ret;

	ret = pm_runtime_resume_and_get(ov02b10->dev);
	if (ret < 0)
		return ret;

	ret = cci_multi_reg_write(ov02b10->regmap, ov02b10_init_regs,
				  ARRAY_SIZE(ov02b10_init_regs), NULL);
	if (ret)
		goto err_pm;

	ret = __v4l2_ctrl_handler_setup(&ov02b10->ctrl_handler);
	if (ret)
		goto err_pm;

	cci_write(ov02b10->regmap, OV02B10_REG_STREAM, OV02B10_STREAM_ON, &ret);
	if (ret)
		goto err_pm;

	return 0;

err_pm:
	pm_runtime_put(ov02b10->dev);
	return ret;
}

static int ov02b10_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  u32 pad, u64 streams_mask)
{
	struct ov02b10 *ov02b10 = to_ov02b10(sd);
	int ret = 0;

	cci_write(ov02b10->regmap, OV02B10_REG_STREAM, OV02B10_STREAM_OFF, &ret);
	pm_runtime_put(ov02b10->dev);
	return 0;
}

static const struct v4l2_subdev_video_ops ov02b10_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops ov02b10_pad_ops = {
	.enum_mbus_code = ov02b10_enum_mbus_code,
	.enum_frame_size = ov02b10_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = ov02b10_set_fmt,
	.enable_streams = ov02b10_enable_streams,
	.disable_streams = ov02b10_disable_streams,
};

static const struct v4l2_subdev_ops ov02b10_subdev_ops = {
	.video = &ov02b10_video_ops,
	.pad = &ov02b10_pad_ops,
};

static const struct v4l2_subdev_internal_ops ov02b10_internal_ops = {
	.init_state = ov02b10_init_state,
};

static int ov02b10_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov02b10 *ov02b10 = to_ov02b10(sd);
	int ret;

	gpiod_set_value_cansleep(ov02b10->reset_gpio, 1);

	ret = regulator_bulk_enable(ARRAY_SIZE(ov02b10_supply_names),
				    ov02b10->supplies);
	if (ret)
		return ret;

	ret = clk_prepare_enable(ov02b10->xclk);
	if (ret) {
		regulator_bulk_disable(ARRAY_SIZE(ov02b10_supply_names),
				       ov02b10->supplies);
		return ret;
	}

	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ov02b10->reset_gpio, 0);
	usleep_range(10000, 12000);

	return 0;
}

static int ov02b10_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov02b10 *ov02b10 = to_ov02b10(sd);

	gpiod_set_value_cansleep(ov02b10->reset_gpio, 1);
	clk_disable_unprepare(ov02b10->xclk);
	regulator_bulk_disable(ARRAY_SIZE(ov02b10_supply_names),
			       ov02b10->supplies);
	return 0;
}

static int ov02b10_identify(struct ov02b10 *ov02b10)
{
	u64 hi = 0, lo = 0;
	u16 id;
	int ret = 0;

	cci_read(ov02b10->regmap, OV02B10_REG_CHIP_ID_HI, &hi, &ret);
	cci_read(ov02b10->regmap, OV02B10_REG_CHIP_ID_LO, &lo, &ret);
	if (ret)
		return dev_err_probe(ov02b10->dev, ret, "failed to read chip id\n");

	id = ((hi & 0xff) << 8) | (lo & 0xff);
	if (id != OV02B10_CHIP_ID && id != (OV02B10_CHIP_ID & 0xff))
		return dev_err_probe(ov02b10->dev, -ENODEV,
				     "chip id mismatch: expected 0x%04x, got 0x%04x\n",
				     OV02B10_CHIP_ID, id);

	dev_info(ov02b10->dev, "detected OV02B10 (0x%04x)\n", id);
	return 0;
}

static int ov02b10_init_controls(struct ov02b10 *ov02b10)
{
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *hdl = &ov02b10->ctrl_handler;
	struct v4l2_ctrl *link_freq, *hblank;
	s64 hb = OV02B10_HTS - OV02B10_WIDTH;
	int ret;

	ret = v4l2_fwnode_device_parse(ov02b10->dev, &props);
	if (ret)
		return ret;

	v4l2_ctrl_handler_init(hdl, 8);
	v4l2_ctrl_new_fwnode_properties(hdl, &ov02b10_ctrl_ops, &props);

	link_freq = v4l2_ctrl_new_int_menu(hdl, &ov02b10_ctrl_ops,
					   V4L2_CID_LINK_FREQ,
					   ARRAY_SIZE(ov02b10_link_freqs) - 1,
					   0, ov02b10_link_freqs);
	if (link_freq)
		link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std(hdl, &ov02b10_ctrl_ops, V4L2_CID_PIXEL_RATE,
			  OV02B10_PIXEL_RATE, OV02B10_PIXEL_RATE, 1,
			  OV02B10_PIXEL_RATE);

	hblank = v4l2_ctrl_new_std(hdl, &ov02b10_ctrl_ops,
				   V4L2_CID_HBLANK, hb, hb, 1, hb);
	if (hblank)
		hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	ov02b10->vblank = v4l2_ctrl_new_std(hdl, &ov02b10_ctrl_ops,
					   V4L2_CID_VBLANK,
					   OV02B10_VBLANK_DEF,
					   OV02B10_VBLANK_MAX,
					   1, OV02B10_VBLANK_DEF);

	ov02b10->exposure = v4l2_ctrl_new_std(hdl, &ov02b10_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     OV02B10_EXPOSURE_MIN,
					     (OV02B10_HEIGHT + OV02B10_VBLANK_DEF - OV02B10_EXPOSURE_MARGIN),
					     1, OV02B10_EXPOSURE_DEFAULT);

	ov02b10->gain = v4l2_ctrl_new_std(hdl, &ov02b10_ctrl_ops,
					 V4L2_CID_ANALOGUE_GAIN,
					 OV02B10_GAIN_MIN, OV02B10_GAIN_MAX,
					 1, OV02B10_GAIN_DEFAULT);

	if (hdl->error) {
		ret = hdl->error;
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	ov02b10->sd.ctrl_handler = hdl;
	return 0;
}

static int ov02b10_probe(struct i2c_client *client)
{
	struct ov02b10 *ov02b10;
	unsigned int i;
	int ret;

	ov02b10 = devm_kzalloc(&client->dev, sizeof(*ov02b10), GFP_KERNEL);
	if (!ov02b10)
		return -ENOMEM;

	ov02b10->dev = &client->dev;

	ov02b10->xclk = devm_v4l2_sensor_clk_get(ov02b10->dev, NULL);
	if (IS_ERR(ov02b10->xclk))
		return dev_err_probe(ov02b10->dev, PTR_ERR(ov02b10->xclk),
				     "failed to get xclk\n");

	if (clk_get_rate(ov02b10->xclk) != OV02B10_XCLK_FREQ)
		return dev_err_probe(ov02b10->dev, -EINVAL,
				     "unsupported xclk rate %lu\n",
				     clk_get_rate(ov02b10->xclk));

	for (i = 0; i < ARRAY_SIZE(ov02b10_supply_names); i++)
		ov02b10->supplies[i].supply = ov02b10_supply_names[i];

	ret = devm_regulator_bulk_get(ov02b10->dev, ARRAY_SIZE(ov02b10_supply_names),
				      ov02b10->supplies);
	if (ret)
		return dev_err_probe(ov02b10->dev, ret, "failed to get regulators\n");

	ov02b10->reset_gpio = devm_gpiod_get_optional(ov02b10->dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(ov02b10->reset_gpio))
		return dev_err_probe(ov02b10->dev, PTR_ERR(ov02b10->reset_gpio),
				     "failed to get reset gpio\n");

	v4l2_i2c_subdev_init(&ov02b10->sd, client, &ov02b10_subdev_ops);

	ov02b10->regmap = devm_cci_regmap_init_i2c(client, 8);
	if (IS_ERR(ov02b10->regmap))
		return dev_err_probe(ov02b10->dev, PTR_ERR(ov02b10->regmap),
				     "failed to init cci regmap\n");

	ret = ov02b10_power_on(ov02b10->dev);
	if (ret)
		return ret;

	ret = ov02b10_identify(ov02b10);
	if (ret)
		goto err_power_off;

	ret = ov02b10_init_controls(ov02b10);
	if (ret)
		goto err_power_off;

	ov02b10->sd.internal_ops = &ov02b10_internal_ops;
	ov02b10->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	ov02b10->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	ov02b10->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&ov02b10->sd.entity, 1, &ov02b10->pad);
	if (ret)
		goto err_ctrl;

	ov02b10->sd.state_lock = ov02b10->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&ov02b10->sd);
	if (ret)
		goto err_entity;

	pm_runtime_set_active(ov02b10->dev);
	pm_runtime_enable(ov02b10->dev);

	ret = v4l2_async_register_subdev_sensor(&ov02b10->sd);
	if (ret)
		goto err_pm;

	pm_runtime_idle(ov02b10->dev);
	return 0;

err_pm:
	pm_runtime_disable(ov02b10->dev);
	pm_runtime_set_suspended(ov02b10->dev);
	v4l2_subdev_cleanup(&ov02b10->sd);
err_entity:
	media_entity_cleanup(&ov02b10->sd.entity);
err_ctrl:
	v4l2_ctrl_handler_free(&ov02b10->ctrl_handler);
err_power_off:
	ov02b10_power_off(ov02b10->dev);
	return ret;
}

static void ov02b10_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov02b10 *ov02b10 = to_ov02b10(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&ov02b10->ctrl_handler);

	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		ov02b10_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
}

static const struct of_device_id ov02b10_of_match[] = {
	{ .compatible = "ovti,ov02b10" },
	{ .compatible = "galaxycore,ov02b10" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ov02b10_of_match);

static DEFINE_RUNTIME_DEV_PM_OPS(ov02b10_pm_ops, ov02b10_power_off,
				 ov02b10_power_on, NULL);

static struct i2c_driver ov02b10_i2c_driver = {
	.driver = {
		.name = "ov02b10",
		.of_match_table = ov02b10_of_match,
		.pm = pm_sleep_ptr(&ov02b10_pm_ops),
	},
	.probe = ov02b10_probe,
	.remove = ov02b10_remove,
};
module_i2c_driver(ov02b10_i2c_driver);

MODULE_DESCRIPTION("GalaxyCore OV02B10 image sensor driver");
MODULE_LICENSE("GPL");
