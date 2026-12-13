// SPDX-License-Identifier: GPL-2.0-only
/*
 * BOE AA590 (vendor name AA590-P-3-A0020) 1264x2780 AMOLED panel of the
 * OnePlus Ace 5 Pro (hummer), driven in command mode with DSC 1.2.
 *
 * The panel is taken over as the bootloader runs it: the splash is already
 * on the panel when this driver probes, with its supplies on, its register
 * state loaded and its decoder fed the picture parameters that match this
 * driver's DSC configuration. The driver therefore never resets the panel
 * and never re-sends the vendor initialization sequence; it only keeps the
 * supplies on, puts the standard picture parameters on the link and drives
 * display on/off and brightness. A full cold-start sequence (translated
 * from the vendor dtsi) is what makes suspend-to-poweroff possible later;
 * until then the panel stays powered while the system blanks it.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#include <video/mipi_display.h>

/* Vendor: qcom,mdss-dsi-bl-max-level, oplus,dsi-brightness-default-level */
#define AA590_BRIGHTNESS_MAX		4094
#define AA590_BRIGHTNESS_DEFAULT	1638
#define AA590_BRIGHTNESS_MIN		1

struct aa590 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator *vddio;
	struct regulator *vddr;
	struct regulator *vci;
	struct gpio_desc *reset;
	struct drm_dsc_config dsc;
	bool prepared;
};

static inline struct aa590 *to_aa590(struct drm_panel *panel)
{
	return container_of(panel, struct aa590, panel);
}

/*
 * One horizontal timing for every rate: 26/2/26 with the same vertical back
 * porch and pulse, as the vendor tree gives all four timings. 120 Hz is the
 * panel's fastest; the slower rates keep that pixel clock and stretch the
 * vertical front porch, which is also what the vendor ADFR does.
 */
static const struct drm_display_mode aa590_modes[] = {
	{
		.clock = (1264 + 26 + 2 + 26) * (2780 + 58 + 2 + 42) * 120 / 1000,
		.hdisplay = 1264,
		.hsync_start = 1264 + 26,
		.hsync_end = 1264 + 26 + 2,
		.htotal = 1264 + 26 + 2 + 26,
		.vdisplay = 2780,
		.vsync_start = 2780 + 58,
		.vsync_end = 2780 + 58 + 2,
		.vtotal = 2780 + 58 + 2 + 42,
		.width_mm = 71,
		.height_mm = 157,
		.type = DRM_MODE_TYPE_PREFERRED,
	}, {
		.clock = (1264 + 26 + 2 + 26) * (2780 + 1018 + 2 + 42) * 90 / 1000,
		.hdisplay = 1264,
		.hsync_start = 1264 + 26,
		.hsync_end = 1264 + 26 + 2,
		.htotal = 1264 + 26 + 2 + 26,
		.vdisplay = 2780,
		.vsync_start = 2780 + 1018,
		.vsync_end = 2780 + 1018 + 2,
		.vtotal = 2780 + 1018 + 2 + 42,
		.width_mm = 71,
		.height_mm = 157,
	}, {
		.clock = (1264 + 26 + 2 + 26) * (2780 + 2940 + 2 + 42) * 60 / 1000,
		.hdisplay = 1264,
		.hsync_start = 1264 + 26,
		.hsync_end = 1264 + 26 + 2,
		.htotal = 1264 + 26 + 2 + 26,
		.vdisplay = 2780,
		.vsync_start = 2780 + 2940,
		.vsync_end = 2780 + 2940 + 2,
		.vtotal = 2780 + 2940 + 2 + 42,
		.width_mm = 71,
		.height_mm = 157,
	}, {
		.clock = (1264 + 26 + 2 + 26) * (2780 + 8704 + 2 + 42) * 30 / 1000,
		.hdisplay = 1264,
		.hsync_start = 1264 + 26,
		.hsync_end = 1264 + 26 + 2,
		.htotal = 1264 + 26 + 2 + 26,
		.vdisplay = 2780,
		.vsync_start = 2780 + 8704,
		.vsync_end = 2780 + 8704 + 2,
		.vtotal = 2780 + 8704 + 2 + 42,
		.width_mm = 71,
		.height_mm = 157,
	},
};

static int aa590_get_modes(struct drm_panel *panel,
			   struct drm_connector *connector)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(aa590_modes); i++) {
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev, &aa590_modes[i]);
		if (!mode)
			return -ENOMEM;

		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
	}

	connector->display_info.width_mm = aa590_modes[0].width_mm;
	connector->display_info.height_mm = aa590_modes[0].height_mm;

	return ARRAY_SIZE(aa590_modes);
}

static int aa590_prepare(struct drm_panel *panel)
{
	struct aa590 *ctx = to_aa590(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	struct drm_dsc_picture_parameter_set pps;
	unsigned long flags = ctx->dsi->mode_flags;

	/*
	 * The supplies are on since probe: the bootloader powered the panel
	 * for the splash and this driver keeps it that way across blanks.
	 *
	 * The DSI host has already computed the rate control parameters into
	 * our dsc from the mode (prepare_prev_first), so the PPS packed here
	 * is the one the host's compressor will produce. Sending it again
	 * costs one command and keeps the panel and the host in step.
	 */
	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);
	mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);
	mipi_dsi_compression_mode_multi(&dsi_ctx, true);
	ctx->dsi->mode_flags = flags;

	if (dsi_ctx.accum_err) {
		dev_err(&ctx->dsi->dev, "failed to set up DSC: %d\n",
			dsi_ctx.accum_err);
		return dsi_ctx.accum_err;
	}

	ctx->prepared = true;

	return 0;
}

static int aa590_enable(struct drm_panel *panel)
{
	struct aa590 *ctx = to_aa590(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	unsigned long flags = ctx->dsi->mode_flags;

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	ctx->dsi->mode_flags = flags;

	if (dsi_ctx.accum_err)
		dev_err(&ctx->dsi->dev, "failed to enable panel: %d\n",
			dsi_ctx.accum_err);

	return dsi_ctx.accum_err;
}

static int aa590_disable(struct drm_panel *panel)
{
	struct aa590 *ctx = to_aa590(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	unsigned long flags = ctx->dsi->mode_flags;

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	ctx->dsi->mode_flags = flags;

	return dsi_ctx.accum_err;
}

static int aa590_unprepare(struct drm_panel *panel)
{
	struct aa590 *ctx = to_aa590(panel);

	/*
	 * The panel stays powered: without the vendor cold-start sequence a
	 * power cycle would leave it blank until the next boot. Only the
	 * driver's own state is dropped.
	 */
	ctx->prepared = false;

	return 0;
}

static const struct drm_panel_funcs aa590_panel_funcs = {
	.prepare = aa590_prepare,
	.enable = aa590_enable,
	.disable = aa590_disable,
	.unprepare = aa590_unprepare,
	.get_modes = aa590_get_modes,
};

static int aa590_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct aa590 *ctx = mipi_dsi_get_drvdata(dsi);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	u16 brightness = backlight_get_brightness(bl);

	if (!ctx->panel.prepared)
		return 0;

	brightness = max_t(u16, brightness, AA590_BRIGHTNESS_MIN);

	/*
	 * The vendor sets qcom,mdss-dsi-bl-inverted-dbv, which in the
	 * downstream panel code swaps the two 0x51 bytes: this panel takes
	 * the level low byte first, the opposite of the DCS order that
	 * mipi_dsi_dcs_set_display_brightness_large() writes.
	 */
	mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
					 brightness & 0xff, brightness >> 8);

	return dsi_ctx.accum_err;
}

static const struct backlight_ops aa590_bl_ops = {
	.update_status = aa590_bl_update_status,
};

static struct backlight_device *aa590_create_backlight(struct aa590 *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = AA590_BRIGHTNESS_DEFAULT,
		.max_brightness = AA590_BRIGHTNESS_MAX,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, ctx->dsi,
					     &aa590_bl_ops, &props);
}

static void aa590_disable_regulators(void *data)
{
	struct aa590 *ctx = data;

	if (ctx->vddr)
		regulator_disable(ctx->vddr);
	regulator_disable(ctx->vci);
	regulator_disable(ctx->vddio);
}

static int aa590_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct aa590 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct aa590, panel, &aa590_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->vddio = devm_regulator_get(dev, "vddio");
	if (IS_ERR(ctx->vddio))
		return dev_err_probe(dev, PTR_ERR(ctx->vddio),
				     "failed to get vddio regulator\n");

	ctx->vci = devm_regulator_get(dev, "vci");
	if (IS_ERR(ctx->vci))
		return dev_err_probe(dev, PTR_ERR(ctx->vci),
				     "failed to get vci regulator\n");

	/* The panel's DRAM rail, switched on by the bootloader. */
	ctx->vddr = devm_regulator_get_optional(dev, "vddr");
	if (IS_ERR(ctx->vddr))
		return dev_err_probe(dev, PTR_ERR(ctx->vddr),
				     "failed to get vddr regulator\n");

	/* Claimed, never driven: the bootloader's panel state is kept. */
	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset),
				     "failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	/*
	 * The bootloader has the panel lit for the splash. Enabling the
	 * rails it already enabled keeps them on and takes the references
	 * this driver drops when it is removed.
	 */
	ret = regulator_enable(ctx->vddio);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable vddio\n");

	if (ctx->vddr) {
		ret = regulator_enable(ctx->vddr);
		if (ret)
			return dev_err_probe(dev, ret, "failed to enable vddr\n");
	}

	ret = regulator_enable(ctx->vci);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable vci\n");

	ret = devm_add_action_or_reset(dev, aa590_disable_regulators, ctx);
	if (ret)
		return ret;

	/*
	 * Without MIPI_DSI_MODE_VIDEO the host runs the link in command mode,
	 * which is the panel's mode; the burst flag only matters in video mode.
	 * The vendor tree writes both DSC slices of a line in one packet
	 * (qcom,mdss-dsc-slice-per-pkt = 2), so say so.
	 */
	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB101010;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO_BURST | MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS |
			  MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = aa590_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "failed to create backlight\n");

	/* The panel only takes DSC: two 632x20 slices per line. */
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 2;
	ctx->dsc.slice_height = 20;
	ctx->dsc.slice_width = 632;
	ctx->dsc.slice_count = 1264 / ctx->dsc.slice_width;
	ctx->dsc.convert_rgb = true;
	ctx->dsc.bits_per_component = 10;
	ctx->dsc.bits_per_pixel = 8 << 4; /* 4 fractional bits */
	ctx->dsc.block_pred_enable = true;
	dsi->dsc = &ctx->dsc;

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret)
		return ret;

	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret)
		return dev_err_probe(dev, ret, "failed to attach to DSI host\n");

	return 0;
}

static void aa590_remove(struct mipi_dsi_device *dsi)
{
	mipi_dsi_detach(dsi);
}

static const struct of_device_id aa590_of_match[] = {
	{ .compatible = "oneplus,hummer-aa590" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, aa590_of_match);

static struct mipi_dsi_driver aa590_driver = {
	.probe = aa590_probe,
	.remove = aa590_remove,
	.driver = {
		.name = "panel-oneplus-hummer-aa590",
		.of_match_table = aa590_of_match,
	},
};
module_mipi_dsi_driver(aa590_driver);

MODULE_DESCRIPTION("BOE AA590 panel of the OnePlus Ace 5 Pro (hummer)");
MODULE_LICENSE("GPL");
