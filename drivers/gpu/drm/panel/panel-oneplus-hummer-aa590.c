// SPDX-License-Identifier: GPL-2.0-only
/*
 * BOE AA590-P-3-A0020 AMOLED panel of the OnePlus Ace 5 Pro (hummer).
 * The panel and its vendor init are the same as the AA577 of the OnePlus
 * 13R / Ace 5 (giulia); this driver follows that port's structure.
 *
 * Copyright (c) 2026, DianKuang
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/hdmi.h>
#include <linux/kstrtox.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/fp_illumination.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_edid.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct panel_hummer_aa590_fp;

struct panel_hummer_aa590 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct regulator_bulk_data supplies[3];
	struct gpio_desc *reset_gpio;
	struct drm_connector *connector;
	struct panel_hummer_aa590_fp *fp;
	int hbm_mode;
	u16 lhbm_alpha;
	u8 lhbm_code;
	bool hdr_enabled;
	bool panel_on;
	u32 hdr_peak_brightness;
	/* Front camera cutout rectangle in panel pixels: x1, y1, x2, y2. */
	u32 front_camera_cutout[4];
};

static inline
struct panel_hummer_aa590 *to_panel_hummer_aa590(struct drm_panel *panel)
{
	return container_of_const(panel, struct panel_hummer_aa590, panel);
}

static void panel_hummer_aa590_reset(struct panel_hummer_aa590 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(25);
}

/*
 * The vendor keeps the DSI link (qcom,mdss-dsi-panel-clockrate and
 * qcom,mdss-dsi-panel-phy-timings, 1094.4 Mbps) fixed for every refresh
 * rate and only changes the panel's internal frame rate. Mainline msm
 * instead derives the DSI byte clock from the mode's pixel clock:
 *
 *	dsi_pclk = mode->clock * (htotal - hdisplay + new_hdisplay) / htotal
 *
 * where new_hdisplay is the DSC-compressed width. A plain lower pixel
 * clock at 90/60 Hz therefore also lowers the link rate, which the panel
 * does not tolerate at 60 Hz. Instead, grow the horizontal blanking and
 * pick a pixel clock so that the expression above (and hence the DSI
 * byte clock) stays at the 120 Hz value, while the refresh rate drops.
 *
 * The vertical total is kept at the vendor value: msm programs the
 * command-mode tear check with height = vtotal * 2, which overflows the
 * hardware field for the very large vtotals a constant pixel clock would
 * otherwise need.
 */
#define PANEL_AA590_MODE(_clock, _htotal, _vtotal, _type)		\
	{									\
		.clock = (_clock),						\
		.hdisplay = 1264,						\
		.hsync_start = (_htotal) - 28,					\
		.hsync_end = (_htotal) - 26,					\
		.htotal = (_htotal),						\
		.vdisplay = 2780,						\
		.vsync_start = (_vtotal) - 42 - 2,				\
		.vsync_end = (_vtotal) - 42,					\
		.vtotal = (_vtotal),						\
		.width_mm = 71,							\
		.height_mm = 157,						\
		.type = DRM_MODE_TYPE_DRIVER | (_type),				\
	}

enum panel_aa590_refresh {
	PANEL_AA590_REFRESH_120,
	PANEL_AA590_REFRESH_90,
	PANEL_AA590_REFRESH_60,
};

static const struct drm_display_mode panel_hummer_aa590_modes[] = {
	[PANEL_AA590_REFRESH_120] =
		PANEL_AA590_MODE(455817, 1318, 2882,
					   DRM_MODE_TYPE_PREFERRED),
	[PANEL_AA590_REFRESH_90] =
		PANEL_AA590_MODE(456687, 1318, 3850, 0),
	[PANEL_AA590_REFRESH_60] =
		PANEL_AA590_MODE(455886, 1900, 3999, 0),
};

/*
 * The panel runs at 120 Hz after the init sequence; 90 Hz and 60 Hz are
 * selected by writing the vendor timing-switch sequence for the mode the
 * display controller is currently programmed with.
 */
static void
panel_hummer_aa590_timing_switch(struct mipi_dsi_multi_context *dsi_ctx,
					enum panel_aa590_refresh refresh)
{
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	switch (refresh) {
	case PANEL_AA590_REFRESH_90:
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x60, 0x02);
		break;
	default:
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x60, 0x00);
		break;
	}

	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x5a, 0xa5, 0x02);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb0,
				     0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0x00,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x5a, 0xa5, 0x2d);

	switch (refresh) {
	case PANEL_AA590_REFRESH_90:
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x85, 0x00, 0x00);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf2, 0x00);
		break;
	case PANEL_AA590_REFRESH_60:
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x83, 0x01, 0x00);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf2, 0x01);
		break;
	default:
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x83, 0x00, 0x00);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf2, 0x00);
		break;
	}
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
}

static enum panel_aa590_refresh
panel_hummer_aa590_get_refresh(struct panel_hummer_aa590 *ctx)
{
	struct drm_connector *connector = ctx->connector;
	struct drm_crtc_state *crtc_state;
	int i;

	if (!connector || !connector->state || !connector->state->crtc)
		return PANEL_AA590_REFRESH_120;

	crtc_state = connector->state->crtc->state;
	if (!crtc_state)
		return PANEL_AA590_REFRESH_120;

	for (i = 0; i < ARRAY_SIZE(panel_hummer_aa590_modes); i++) {
		if (drm_mode_match(&crtc_state->mode,
				   &panel_hummer_aa590_modes[i],
				   DRM_MODE_MATCH_TIMINGS | DRM_MODE_MATCH_CLOCK))
			return i;
	}

	return PANEL_AA590_REFRESH_120;
}

/*
 * Vendor page 0x07, register 0x81 (DSC/CTB configuration). The 120 Hz and
 * 90/60 Hz init tables only differ in the byte right before the five
 * trailing zero bytes: 120 Hz uses 0x74, 90/60 Hz use 0x00.
 */
static const u8 panel_hummer_aa590_cfg[] = {
	0x81,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x00,
	0x00, 0xab, 0x30, 0x80, 0x0a, 0xdc, 0x04,
	0xf0, 0x00, 0x14, 0x02, 0x78, 0x02, 0x78,
	0x02, 0x00, 0x02, 0x57, 0x00, 0x20, 0x01,
	0xf8, 0x00, 0x08, 0x00, 0x0d, 0x05, 0x7a,
	0x04, 0x4f, 0x18, 0x00, 0x10, 0xe0, 0x07,
	0x10, 0x20, 0x00, 0x06, 0x0f, 0x0f, 0x33,
	0x0e, 0x1c, 0x2a, 0x38, 0x46, 0x54, 0x62,
	0x69, 0x70, 0x77, 0x79, 0x7b, 0x7d, 0x7e,
	0x02, 0x02, 0x22, 0x00, 0x2a, 0x40, 0x2a,
	0xbe, 0x3a, 0xfc, 0x3a, 0xfa, 0x3a, 0xf8,
	0x3b, 0x38, 0x3b, 0x78, 0x3b, 0xb6, 0x4b,
	0xb6, 0x4b, 0xf4, 0x4b, 0xf4, 0x6c, 0x34,
	0x84, 0x74, 0x74, 0x00, 0x00, 0x00, 0x00,
	0x00,
};

static int panel_hummer_aa590_on(struct panel_hummer_aa590 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	enum panel_aa590_refresh refresh =
		panel_hummer_aa590_get_refresh(ctx);
	u8 dsc_cfg[ARRAY_SIZE(panel_hummer_aa590_cfg)];

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc8, 0x62);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8a, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8b, 0x21, 0xe0);
	memcpy(dsc_cfg, panel_hummer_aa590_cfg, sizeof(dsc_cfg));
	if (refresh != PANEL_AA590_REFRESH_120)
		dsc_cfg[sizeof(dsc_cfg) - 6] = 0x00;
	mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, dsc_cfg, sizeof(dsc_cfg));
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x49);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd9, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xda, 0xf7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdb, 0x9c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x85, 0x02, 0x07, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x86, 0x12, 0x2b, 0x1a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x87, 0x0a, 0x0a, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x88, 0x08, 0x0f, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x89, 0x03, 0x08, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8a, 0x16, 0x4a, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8b, 0x1d, 0x1a, 0x18);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8c, 0x1b, 0x36, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8d, 0x16, 0x0f, 0x15);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8e, 0x11, 0x0f, 0x15);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8f, 0x1e, 0x2c, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90, 0x0f, 0x11, 0x1a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91, 0x0d, 0x13, 0x19);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x92, 0x0b, 0x10, 0x1c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93, 0x03, 0x06, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x94, 0x02, 0x04, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x96, 0x21, 0x26, 0x1b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x97, 0x1d, 0x23, 0x18);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98, 0x18, 0x22, 0x1b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99, 0x0f, 0x21, 0x0d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x02, 0x05, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8, 0x02, 0x04, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdb, 0x04, 0x06, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdc, 0x02, 0x05, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdd, 0x21, 0x2a, 0x26);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xde, 0x21, 0x24, 0x1d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf, 0x1f, 0x22, 0x1c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0, 0x1e, 0x1e, 0x1b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x15, 0x13, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x5b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93, 0x04, 0x07, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x94, 0x03, 0x06, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x03, 0x05, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8, 0x02, 0x04, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x2a, 0x28, 0x1d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x1d, 0x16, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbb, 0x1a, 0x16, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbc, 0x15, 0x13, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdb, 0x02, 0x04, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdc, 0x01, 0x03, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x5c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x08, 0x06, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbe, 0x03, 0x04, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbf, 0x03, 0x04, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x31);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd0, 0x81);
	mipi_dsi_usleep_range(&dsi_ctx, 1000, 2000);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x80,
				     0xf0, 0x99, 0x62, 0x25, 0x02, 0xfe, 0xdb,
				     0x9e, 0x67, 0xe0, 0x0a, 0x07, 0x10, 0x00,
				     0x00, 0xe0, 0xc8, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x81,
				     0xf0, 0x9c, 0x65, 0x25, 0x02, 0xfe, 0xdb,
				     0x9b, 0x64, 0xe0, 0x09, 0x08, 0x05, 0x00,
				     0x00, 0xfd, 0xf4, 0xec);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x82,
				     0xf0, 0x81, 0x53, 0x1f, 0x02, 0xfe, 0xe1,
				     0xad, 0x7f, 0xe0, 0x07, 0x06, 0x05, 0x00,
				     0x00, 0xfd, 0xfc, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x83,
				     0xf0, 0x70, 0x48, 0x1b, 0x02, 0xfe, 0xe5,
				     0xb8, 0x90, 0xe0, 0x07, 0x06, 0x05, 0x00,
				     0x00, 0xfd, 0xfc, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x84,
				     0xf0, 0x94, 0x60, 0x23, 0x02, 0xfe, 0xdd,
				     0xa0, 0x6c, 0xe0, 0x06, 0x05, 0x04, 0x00,
				     0x00, 0xfb, 0xfa, 0xf9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x85,
				     0xf0, 0x7c, 0x50, 0x1e, 0x02, 0xfe, 0xe2,
				     0xb0, 0x84, 0xe0, 0x06, 0x05, 0x04, 0x00,
				     0x00, 0xfb, 0xfa, 0xf9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x86,
				     0xf0, 0x99, 0x62, 0x25, 0x02, 0xfe, 0xdb,
				     0x9e, 0x67, 0xe0, 0x0a, 0x07, 0x10, 0x00,
				     0x00, 0xe0, 0xc8, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x87,
				     0xf0, 0x9c, 0x65, 0x25, 0x02, 0xfe, 0xdb,
				     0x9b, 0x64, 0xe0, 0x09, 0x08, 0x05, 0x00,
				     0x00, 0xfd, 0xf4, 0xec);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x88,
				     0xf0, 0x81, 0x53, 0x1f, 0x02, 0xfe, 0xe1,
				     0xad, 0x7f, 0xe0, 0x07, 0x06, 0x05, 0x00,
				     0x00, 0xfd, 0xfc, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x89,
				     0xf0, 0x70, 0x48, 0x1b, 0x02, 0xfe, 0xe5,
				     0xb8, 0x90, 0xe0, 0x07, 0x06, 0x05, 0x00,
				     0x00, 0xfd, 0xfc, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8a,
				     0xf0, 0x94, 0x60, 0x23, 0x02, 0xfe, 0xdd,
				     0xa0, 0x6c, 0xe0, 0x06, 0x05, 0x04, 0x00,
				     0x00, 0xfb, 0xfa, 0xf9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8b,
				     0xf0, 0x7c, 0x50, 0x1e, 0x02, 0xfe, 0xe2,
				     0xb0, 0x84, 0xe0, 0x06, 0x05, 0x04, 0x00,
				     0x00, 0xfb, 0xfa, 0xf9);
	mipi_dsi_usleep_range(&dsi_ctx, 1000, 2000);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd0, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x31);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9f, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa3, 0x18);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8c,
				     0x14, 0x12, 0x0e, 0x0c, 0x06, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8d,
				     0x06, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90,
				     0x01, 0x02, 0x04, 0x05, 0x09, 0x01, 0x02,
				     0x04, 0x05, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91,
				     0x04, 0x44, 0x55, 0x01, 0x01, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x92,
				     0x04, 0x44, 0x55, 0x01, 0x01, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93,
				     0x04, 0x44, 0x55, 0x01, 0x01, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8f,
				     0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
				     0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa6, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa7, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_CONTINUE,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_CONTINUE,
				     0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaa, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xab, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa0, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe5, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0,
				     0x00, 0xf0, 0x06, 0xdd, 0x07, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x2b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaa, 0x30, 0xf7, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xad, 0x30, 0xf9, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x30, 0xfa, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x30, 0xfc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4, 0x0f, 0x04, 0xfb, 0xf1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x3f, 0xde, 0xe4, 0xe4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc7, 0x3f, 0xf8, 0xfd, 0xf5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc8, 0x3f, 0xe2, 0xe9, 0xe9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x0f, 0x02, 0xfa, 0xf3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x3f, 0xed, 0xef, 0xed);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x03, 0x02, 0x00, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf, 0x0f, 0x04, 0xf1, 0xf6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0, 0x3f, 0xd2, 0xeb, 0xee);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2, 0x3f, 0xf5, 0xf0, 0xf8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe3, 0x3f, 0xe2, 0xee, 0xe2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe6, 0x3f, 0xfe, 0xf3, 0xf4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f, 0xfd, 0xf7, 0xf5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0x3f, 0xfd, 0xfa, 0xf7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x21);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4, 0x18);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_CABC_MIN_BRIGHTNESS,
				     0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x61, 0x07);
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x17);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa0, 0x8c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x80, 0xe3, 0x00, 0xc6, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x81, 0x31, 0x00, 0xdb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x82, 0x97, 0x00, 0x54, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x83, 0x21, 0x00, 0x10, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x84, 0xef, 0x00, 0xdd, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x85, 0xcc, 0x00, 0xcb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x86, 0xaa, 0x00, 0xaa, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x87, 0x98, 0x00, 0x98, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x88, 0x88, 0x00, 0x87, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x89, 0x77, 0x00, 0x67, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8a, 0x66, 0xb6, 0x66, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90, 0x43, 0x32, 0x33, 0x22);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91, 0x33, 0x10, 0x33, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x92, 0x33, 0x00, 0x23, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93, 0x23, 0x00, 0x23, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x94, 0x22, 0x11, 0x22, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x95, 0x22, 0x13, 0x22, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x97, 0x22, 0x45, 0x12, 0x55);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98, 0x12, 0x66, 0x12, 0x77);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99, 0x11, 0x79, 0x21, 0x99);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9c, 0x11, 0x00, 0x11, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9d, 0x10, 0x00, 0x11, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9e, 0x01, 0x00, 0x10, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9f, 0x10, 0x00, 0x10, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa0, 0x10, 0x00, 0x10, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_START,
				     0x01, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_START,
				     0x10, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa3, 0x01, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x17);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8b, 0x00, 0x00, 0x00, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8e, 0x00, 0x10, 0x01, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8f, 0x10, 0x10, 0x01, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90, 0x10, 0x11, 0x01, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91, 0x01, 0x11, 0x11, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x92, 0x11, 0x12, 0x11, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93, 0x12, 0x12, 0x12, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x95, 0x22, 0x32, 0x23, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x96, 0x23, 0x23, 0x33, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x97, 0x33, 0x43, 0x43, 0x44);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98, 0x34, 0x44, 0x54, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99, 0x55, 0x46, 0x55, 0x65);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9a, 0x66, 0x66, 0x77, 0x68);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9b, 0x77, 0x88, 0x89, 0x99);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9c, 0x9a, 0xab, 0xbb, 0xcd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9d, 0xdd, 0xef, 0x00, 0x22);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9e, 0x45, 0x79, 0xbe, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9f, 0x6c, 0x4d, 0xbe, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_START, 0x8a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_START, 0x9c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa3, 0x9e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0xf7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa6,
				     0x05, 0x04, 0x04, 0x03, 0x03, 0x04, 0x03,
				     0x03, 0x03, 0x03, 0x03, 0x02, 0x02, 0x02,
				     0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x03,
				     0x03, 0x04, 0x04, 0x04, 0x02, 0x02, 0x03,
				     0x03, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaa, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xab, 0x6f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xac, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xad, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xae, 0x70);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb6, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x2c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8, 0x28);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x4e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x6d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbb, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbc, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbe, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbf, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc8, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc9, 0x4e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x7b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd3, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd4, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd5, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd7, 0x0d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd9, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xda, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdc, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdd, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xde, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe3, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe4, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe5, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe6, 0x1b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe7, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe8, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xef,
				     0x00, 0x00, 0x00, 0x00, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf4, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x22);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8,
				     0x00, 0xc7, 0x11, 0x10, 0x32, 0x12, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd9,
				     0x00, 0xc7, 0x11, 0x10, 0x32, 0x12, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xda,
				     0x00, 0xc7, 0x11, 0x10, 0x32, 0x12, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdb,
				     0x00, 0xc7, 0x11, 0x10, 0x32, 0x12, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdc,
				     0x84, 0x94, 0xbb, 0x00, 0x20, 0xc4, 0xa1,
				     0xcc, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdd, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xde, 0xf1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0,
				     0x02, 0x00, 0x5f, 0x21, 0x00, 0x28, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x2d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x97, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98, 0x03, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99, 0x05, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9a, 0x0b, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9b, 0x17, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa0, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_START,
				     0x01, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbb, 0x01, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0,
				     0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0x00,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x2d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x83, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4d, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x4f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x92, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x94, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x95, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x96, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x97, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9a, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa0, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_START, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_START, 0x0a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa3, 0x81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4, 0x0f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xac, 0x0c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x70);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x70);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x80,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x81,
				     0x00, 0x00, 0x00, 0x00, 0x08, 0xcd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x82,
				     0x00, 0x00, 0x00, 0x00, 0x11, 0x99);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x83,
				     0x00, 0x00, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x84,
				     0x00, 0x00, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x85,
				     0x00, 0x00, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x86,
				     0x00, 0x00, 0x08, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x87,
				     0x00, 0x00, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x88,
				     0x00, 0x00, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x89,
				     0x00, 0x00, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8a,
				     0x00, 0x00, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8b,
				     0x00, 0x00, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8c,
				     0x00, 0x00, 0x10, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8d,
				     0x00, 0x00, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8e,
				     0x00, 0x00, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8f,
				     0x00, 0x00, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90,
				     0x00, 0x00, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91,
				     0x00, 0x00, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x92,
				     0x00, 0x00, 0x20, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93,
				     0x00, 0x00, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x94,
				     0x00, 0x00, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x95,
				     0x00, 0x00, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x96,
				     0x00, 0x00, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x97,
				     0x00, 0x00, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98,
				     0x00, 0x00, 0x3f, 0xbc, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99,
				     0x06, 0x66, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9a,
				     0x08, 0x04, 0x00, 0x00, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9b,
				     0x08, 0x04, 0x00, 0x00, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9c,
				     0x08, 0x04, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9d,
				     0x08, 0x04, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9e,
				     0x08, 0x04, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9f,
				     0x06, 0x66, 0x08, 0x00, 0x08, 0xcd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa0,
				     0x08, 0x04, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_START,
				     0x08, 0x04, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_START,
				     0x08, 0x04, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa3,
				     0x08, 0x04, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4,
				     0x08, 0x04, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5,
				     0x08, 0x04, 0x10, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa6,
				     0x08, 0x04, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa7,
				     0x08, 0x04, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_CONTINUE,
				     0x08, 0x04, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_CONTINUE,
				     0x08, 0x04, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaa,
				     0x08, 0x04, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xab,
				     0x08, 0x04, 0x20, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xac,
				     0x08, 0x04, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xad,
				     0x08, 0x04, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xae,
				     0x08, 0x04, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaf,
				     0x08, 0x04, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0,
				     0x08, 0x04, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1,
				     0x08, 0x04, 0x3f, 0xbc, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2,
				     0x0c, 0xcc, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3,
				     0x10, 0x04, 0x00, 0x00, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4,
				     0x10, 0x04, 0x00, 0x00, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5,
				     0x10, 0x04, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb6,
				     0x10, 0x04, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7,
				     0x10, 0x04, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8,
				     0x10, 0x04, 0x08, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9,
				     0x10, 0x04, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba,
				     0x10, 0x04, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbb,
				     0x10, 0x04, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbc,
				     0x10, 0x04, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd,
				     0x10, 0x04, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbe,
				     0x0c, 0xcc, 0x10, 0x04, 0x11, 0x99);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbf,
				     0x10, 0x04, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0,
				     0x10, 0x04, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1,
				     0x10, 0x04, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2,
				     0x10, 0x04, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3,
				     0x10, 0x04, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4,
				     0x10, 0x04, 0x20, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5,
				     0x10, 0x04, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc6,
				     0x10, 0x04, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc7,
				     0x10, 0x04, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc8,
				     0x10, 0x04, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc9,
				     0x10, 0x04, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca,
				     0x10, 0x04, 0x3f, 0xbc, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb,
				     0x20, 0x04, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc,
				     0x20, 0x04, 0x00, 0x00, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd,
				     0x20, 0x04, 0x00, 0x00, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce,
				     0x20, 0x04, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf,
				     0x20, 0x04, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd0,
				     0x20, 0x04, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1,
				     0x20, 0x04, 0x08, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2,
				     0x20, 0x04, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd3,
				     0x20, 0x04, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd4,
				     0x20, 0x04, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd5,
				     0x20, 0x04, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd6,
				     0x20, 0x04, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd7,
				     0x20, 0x04, 0x10, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8,
				     0x20, 0x04, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd9,
				     0x20, 0x04, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xda,
				     0x20, 0x04, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdb,
				     0x20, 0x04, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdc,
				     0x20, 0x04, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdd,
				     0x20, 0x00, 0x20, 0x00, 0x20, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xde,
				     0x20, 0x04, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf,
				     0x20, 0x04, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0,
				     0x20, 0x04, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1,
				     0x20, 0x04, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2,
				     0x20, 0x04, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe3,
				     0x20, 0x04, 0x3f, 0xbc, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe4,
				     0x3f, 0xbc, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe5,
				     0x3f, 0xbc, 0x00, 0x00, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe6,
				     0x3f, 0xbc, 0x00, 0x00, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe7,
				     0x3f, 0xbc, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe8,
				     0x3f, 0xbc, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9,
				     0x3f, 0xbc, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea,
				     0x3f, 0xbc, 0x08, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xeb,
				     0x3f, 0xbc, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec,
				     0x3f, 0xbc, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xed,
				     0x3f, 0xbc, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xee,
				     0x3f, 0xbc, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xef,
				     0x3f, 0xbc, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0,
				     0x3f, 0xbc, 0x10, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf1,
				     0x3f, 0xbc, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2,
				     0x3f, 0xbc, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3,
				     0x3f, 0xbc, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf4,
				     0x3f, 0xbc, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5,
				     0x3f, 0xbc, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf6,
				     0x3f, 0xbc, 0x20, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7,
				     0x3f, 0xbc, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf8,
				     0x3f, 0xbc, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf9,
				     0x3f, 0xbc, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa,
				     0x3f, 0xbc, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb,
				     0x3f, 0xbc, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc,
				     0x3f, 0xc0, 0x3f, 0xc0, 0x3f, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x71);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x80,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x81,
				     0x00, 0x00, 0x00, 0x00, 0x08, 0xcd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x82,
				     0x00, 0x00, 0x00, 0x00, 0x11, 0x99);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x83,
				     0x00, 0x00, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x84,
				     0x00, 0x00, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x85,
				     0x00, 0x00, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x86,
				     0x00, 0x00, 0x08, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x87,
				     0x00, 0x00, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x88,
				     0x00, 0x00, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x89,
				     0x00, 0x00, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8a,
				     0x00, 0x00, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8b,
				     0x00, 0x00, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8c,
				     0x00, 0x00, 0x10, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8d,
				     0x00, 0x00, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8e,
				     0x00, 0x00, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8f,
				     0x00, 0x00, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90,
				     0x00, 0x00, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91,
				     0x00, 0x00, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x92,
				     0x00, 0x00, 0x20, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93,
				     0x00, 0x00, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x94,
				     0x00, 0x00, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x95,
				     0x00, 0x00, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x96,
				     0x00, 0x00, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x97,
				     0x00, 0x00, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98,
				     0x00, 0x00, 0x3f, 0xbc, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99,
				     0x06, 0x66, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9a,
				     0x08, 0x04, 0x00, 0x00, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9b,
				     0x08, 0x04, 0x00, 0x00, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9c,
				     0x08, 0x04, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9d,
				     0x08, 0x04, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9e,
				     0x08, 0x04, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9f,
				     0x06, 0x66, 0x08, 0x00, 0x08, 0xcd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa0,
				     0x08, 0x04, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_START,
				     0x08, 0x04, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_START,
				     0x08, 0x04, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa3,
				     0x08, 0x04, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4,
				     0x08, 0x04, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5,
				     0x08, 0x04, 0x10, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa6,
				     0x08, 0x04, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa7,
				     0x08, 0x04, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_CONTINUE,
				     0x08, 0x04, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_CONTINUE,
				     0x08, 0x04, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaa,
				     0x08, 0x04, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xab,
				     0x08, 0x04, 0x20, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xac,
				     0x08, 0x04, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xad,
				     0x08, 0x04, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xae,
				     0x08, 0x04, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaf,
				     0x08, 0x04, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0,
				     0x08, 0x04, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1,
				     0x08, 0x04, 0x3f, 0xbc, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2,
				     0x0c, 0xcc, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3,
				     0x10, 0x04, 0x00, 0x00, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4,
				     0x10, 0x04, 0x00, 0x00, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5,
				     0x10, 0x04, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb6,
				     0x10, 0x04, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7,
				     0x10, 0x04, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8,
				     0x10, 0x04, 0x08, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9,
				     0x10, 0x04, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba,
				     0x10, 0x04, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbb,
				     0x10, 0x04, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbc,
				     0x10, 0x04, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd,
				     0x10, 0x04, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbe,
				     0x0c, 0xcc, 0x10, 0x04, 0x11, 0x99);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbf,
				     0x10, 0x04, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0,
				     0x10, 0x04, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1,
				     0x10, 0x04, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2,
				     0x10, 0x04, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3,
				     0x10, 0x04, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4,
				     0x10, 0x04, 0x20, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5,
				     0x10, 0x04, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc6,
				     0x10, 0x04, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc7,
				     0x10, 0x04, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc8,
				     0x10, 0x04, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc9,
				     0x10, 0x04, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca,
				     0x10, 0x04, 0x3f, 0xbc, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb,
				     0x20, 0x04, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc,
				     0x20, 0x04, 0x00, 0x00, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd,
				     0x20, 0x04, 0x00, 0x00, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce,
				     0x20, 0x04, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf,
				     0x20, 0x04, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd0,
				     0x20, 0x04, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1,
				     0x20, 0x04, 0x08, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2,
				     0x20, 0x04, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd3,
				     0x20, 0x04, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd4,
				     0x20, 0x04, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd5,
				     0x20, 0x04, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd6,
				     0x20, 0x04, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd7,
				     0x20, 0x04, 0x10, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8,
				     0x20, 0x04, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd9,
				     0x20, 0x04, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xda,
				     0x20, 0x04, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdb,
				     0x20, 0x04, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdc,
				     0x20, 0x04, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdd,
				     0x20, 0x00, 0x20, 0x00, 0x20, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xde,
				     0x20, 0x04, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf,
				     0x20, 0x04, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0,
				     0x20, 0x04, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1,
				     0x20, 0x04, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2,
				     0x20, 0x04, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe3,
				     0x20, 0x04, 0x3f, 0xbc, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe4,
				     0x3f, 0xbc, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe5,
				     0x3f, 0xbc, 0x00, 0x00, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe6,
				     0x3f, 0xbc, 0x00, 0x00, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe7,
				     0x3f, 0xbc, 0x00, 0x00, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe8,
				     0x3f, 0xbc, 0x00, 0x00, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9,
				     0x3f, 0xbc, 0x08, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea,
				     0x3f, 0xbc, 0x08, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xeb,
				     0x3f, 0xbc, 0x08, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec,
				     0x3f, 0xbc, 0x08, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xed,
				     0x3f, 0xbc, 0x08, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xee,
				     0x3f, 0xbc, 0x10, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xef,
				     0x3f, 0xbc, 0x10, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0,
				     0x3f, 0xbc, 0x10, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf1,
				     0x3f, 0xbc, 0x10, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2,
				     0x3f, 0xbc, 0x10, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3,
				     0x3f, 0xbc, 0x20, 0x04, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf4,
				     0x3f, 0xbc, 0x20, 0x04, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5,
				     0x3f, 0xbc, 0x20, 0x04, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf6,
				     0x3f, 0xbc, 0x20, 0x04, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7,
				     0x3f, 0xbc, 0x20, 0x04, 0x3f, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf8,
				     0x3f, 0xbc, 0x3f, 0xbc, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf9,
				     0x3f, 0xbc, 0x3f, 0xbc, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa,
				     0x3f, 0xbc, 0x3f, 0xbc, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb,
				     0x3f, 0xbc, 0x3f, 0xbc, 0x20, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc,
				     0x3f, 0xc0, 0x3f, 0xc0, 0x3f, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 120);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x65);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98,
				     0x00, 0x00, 0x41, 0x05, 0x00, 0x00, 0x41,
				     0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99,
				     0x00, 0x00, 0x41, 0x05, 0x00, 0x00, 0x41,
				     0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9a,
				     0x00, 0x00, 0x41, 0x05, 0x00, 0x00, 0x41,
				     0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9b,
				     0x00, 0x00, 0x01, 0x1e, 0x00, 0x00, 0x64,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9c,
				     0x00, 0x00, 0x76, 0x1e, 0x00, 0x00, 0xd8,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9d,
				     0x00, 0x00, 0xea, 0x1e, 0x00, 0x01, 0x32,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9e,
				     0x00, 0x01, 0x32, 0x1e, 0x00, 0x01, 0x32,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9f,
				     0x00, 0x01, 0x40, 0x1e, 0x00, 0x01, 0xc0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa0,
				     0x00, 0x01, 0xd0, 0x1e, 0x00, 0x02, 0xce,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_START,
				     0x00, 0x02, 0xce, 0x1e, 0x00, 0x03, 0x98,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_START,
				     0x00, 0x03, 0x98, 0x1e, 0x00, 0x04, 0x2e,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa3,
				     0x00, 0x04, 0x2e, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa6,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa7,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_CONTINUE,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_CONTINUE,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaa,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xab,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xac,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xad,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xae,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaf,
				     0x00, 0x04, 0xb0, 0x1e, 0x00, 0x04, 0xb0,
				     0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x75);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9a,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9b,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9c,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9d,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9e,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9f,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa0,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_START,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_START,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa3,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa6,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa7,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_DDB_CONTINUE,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_READ_PPS_CONTINUE,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaa,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xab,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xac,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xad,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xae,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaf,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xae,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xaf,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4, 0x04, 0x8a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x24);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x80, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x81, 0x8a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 20);

	panel_hummer_aa590_timing_switch(&dsi_ctx, refresh);

	return dsi_ctx.accum_err;
}

static int panel_hummer_aa590_off(struct panel_hummer_aa590 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

/*
 * The stock kernel computes the DSC rate-control parameters with
 * Qualcomm's sde_dsc_helper, which uses the DSC 1.2 RC table for
 * 10bpc/8bpp (DSC_V12_444_10BPC_8BPP) plus a few qcom-specific derived
 * values. Upstream drm_dsc_setup_rc_params()/dsi_populate_dsc_params()
 * pick the DSC 1.1 pre-SCR table and derive slightly different values
 * instead. The panel was factory-validated against the qcom parameter
 * set; the mismatch shows up as content-dependent horizontal stripe
 * artifacts on detailed content (flat fills are unaffected).
 *
 * Force the qcom values into the shared drm_dsc_config: both the PPS
 * sent to the DDIC and the DPU DSC hardware blocks are programmed from
 * this struct, and prepare() runs before the encoder is enabled thanks
 * to prepare_prev_first, so encoder and panel stay consistent.
 */
static void panel_hummer_aa590_fixup_dsc(struct drm_dsc_config *dsc)
{
	/*
	 * DSC_V12_444_10BPC_8BPP row from sde_dsc_helper.c.
	 * range_bpg_offset is 6-bit two's complement.
	 */
	static const struct drm_dsc_rc_range_parameters rc_params[DSC_NUM_BUF_RANGES] = {
		{ .range_min_qp = 0,  .range_max_qp = 8,  .range_bpg_offset = 2 },
		{ .range_min_qp = 4,  .range_max_qp = 8,  .range_bpg_offset = 0 },
		{ .range_min_qp = 5,  .range_max_qp = 9,  .range_bpg_offset = 0 },
		{ .range_min_qp = 5,  .range_max_qp = 10, .range_bpg_offset = 62 }, /* -2 */
		{ .range_min_qp = 7,  .range_max_qp = 11, .range_bpg_offset = 60 }, /* -4 */
		{ .range_min_qp = 7,  .range_max_qp = 11, .range_bpg_offset = 58 }, /* -6 */
		{ .range_min_qp = 7,  .range_max_qp = 11, .range_bpg_offset = 56 }, /* -8 */
		{ .range_min_qp = 7,  .range_max_qp = 12, .range_bpg_offset = 56 }, /* -8 */
		{ .range_min_qp = 7,  .range_max_qp = 13, .range_bpg_offset = 56 }, /* -8 */
		{ .range_min_qp = 7,  .range_max_qp = 14, .range_bpg_offset = 54 }, /* -10 */
		{ .range_min_qp = 9,  .range_max_qp = 14, .range_bpg_offset = 54 }, /* -10 */
		{ .range_min_qp = 9,  .range_max_qp = 15, .range_bpg_offset = 52 }, /* -12 */
		{ .range_min_qp = 9,  .range_max_qp = 15, .range_bpg_offset = 52 }, /* -12 */
		{ .range_min_qp = 13, .range_max_qp = 16, .range_bpg_offset = 52 }, /* -12 */
		{ .range_min_qp = 16, .range_max_qp = 17, .range_bpg_offset = 52 }, /* -12 */
	};

	memcpy(dsc->rc_range_params, rc_params, sizeof(rc_params));

	/* qcom: slice_height 20 <= 30 lines uses 13 instead of 12 */
	dsc->first_line_bpg_offset = 13;
	/* DIV_ROUND_UP(2048 * 13, 20 - 1); follows first_line_bpg_offset */
	dsc->nfl_bpg_offset = 1402;
	/* qcom's initial_dec_delay computation (drm derives 573) */
	dsc->initial_dec_delay = 599;
	/* qcom rounds differently here (drm derives 527) */
	dsc->scale_increment_interval = 504;
}

static int panel_hummer_aa590_bl_update_status(struct backlight_device *bl);

static int panel_hummer_aa590_prepare(struct drm_panel *panel)
{
	struct panel_hummer_aa590 *ctx = to_panel_hummer_aa590(panel);
	struct device *dev = &ctx->dsi->dev;
	struct drm_dsc_picture_parameter_set pps;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		return ret;
	}

	panel_hummer_aa590_reset(ctx);

	ret = panel_hummer_aa590_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		return ret;
	}

	panel_hummer_aa590_fixup_dsc(&ctx->dsc);

	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);

	ret = mipi_dsi_picture_parameter_set(ctx->dsi, &pps);
	if (ret < 0) {
		dev_err(panel->dev, "failed to transmit PPS: %d\n", ret);
		return ret;
	}

	ret = mipi_dsi_compression_mode(ctx->dsi, true);
	if (ret < 0) {
		dev_err(dev, "failed to enable compression mode: %d\n", ret);
		return ret;
	}

	msleep(28); /* TODO: Is this panel-dependent? */

	ctx->panel_on = true;
	if (ctx->panel.backlight)
		panel_hummer_aa590_bl_update_status(ctx->panel.backlight);

	return 0;
}

static int panel_hummer_aa590_disable(struct drm_panel *panel)
{
	struct panel_hummer_aa590 *ctx = to_panel_hummer_aa590(panel);
	int ret;

	/* Stop brightness writes before the panel leaves the active state. */
	ctx->panel_on = false;
	ret = panel_hummer_aa590_off(ctx);
	if (ret < 0)
		dev_err(&ctx->dsi->dev, "Failed to un-initialize panel: %d\n", ret);

	return ret;
}

static int panel_hummer_aa590_unprepare(struct drm_panel *panel)
{
	struct panel_hummer_aa590 *ctx = to_panel_hummer_aa590(panel);

	ctx->panel_on = false;
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);

	return 0;
}

/*
 * Synthesized EDID for this panel.  A DSI panel has no EDID of its own, but
 * userspace compositors (e.g. KWin) only discover HDR support from the
 * connector EDID, so expose one describing the actual panel:
 *
 *  - DCI-P3 primaries with a D65 white point (taken from the vendor DT
 *    "qcom,mdss-dsi-panel-hdr-color-primaries")
 *  - CTA-861 HDR Static Metadata: SDR + SMPTE ST2084 (HDR10), 2000 nits
 *    peak, 200 nits max frame-average
 *  - BT.2020 RGB/YCC colorimetry
 *  - preferred mode 1264x2780@120
 *
 * Only the EDID blob is exposed to userspace; the panel mode list still
 * comes from ->get_modes().
 */
static const u8 panel_aa590_edid[] = {
	0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x09, 0xe5, 0x77, 0xa5,
	0x01, 0x00, 0x00, 0x00, 0x01, 0x24, 0x01, 0x04, 0xb0, 0x07, 0x0f, 0x78,
	0x02, 0x0f, 0x91, 0xae, 0x52, 0x43, 0xb0, 0x26, 0x0f, 0x50, 0x54, 0x00,
	0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
	0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x0e, 0xb2, 0xf0, 0x36, 0x40, 0xdc,
	0x66, 0xa0, 0x1a, 0x02, 0xa2, 0x0c, 0x47, 0x9d, 0x00, 0x00, 0x00, 0x1e,
	0x00, 0x00, 0x00, 0xfc, 0x00, 0x41, 0x41, 0x35, 0x37, 0x37, 0x2d, 0x50,
	0x2d, 0x33, 0x0a, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xff, 0x00, 0x41,
	0x30, 0x30, 0x32, 0x30, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
	0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xdc, 0x02, 0x03, 0x0f, 0x00,
	0xe3, 0x05, 0xc0, 0x00, 0xe6, 0x06, 0x05, 0x01, 0xaa, 0x40, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x68,
};

static int panel_hummer_aa590_get_modes(struct drm_panel *panel,
					       struct drm_connector *connector)
{
	struct panel_hummer_aa590 *ctx = to_panel_hummer_aa590(panel);
	struct drm_display_mode *mode;
	int i;

	for (i = 0; i < ARRAY_SIZE(panel_hummer_aa590_modes); i++) {
		mode = drm_mode_duplicate(connector->dev,
					  &panel_hummer_aa590_modes[i]);
		if (!mode)
			return -ENOMEM;

		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
	}

	/*
	 * Expose the synthesized EDID so that userspace can discover the HDR
	 * capabilities of the panel.  This must happen before the display_info
	 * fields below, as it resets and repopulates them from the EDID.
	 */
	if (ctx->hdr_enabled)
		drm_connector_update_edid_property(connector,
				(const struct edid *)panel_aa590_edid);

	connector->display_info.width_mm =
		panel_hummer_aa590_modes[0].width_mm;
	connector->display_info.height_mm =
		panel_hummer_aa590_modes[0].height_mm;

	/* The panel is driven over 4 lanes with 10 bits per component. */
	connector->display_info.bpc = 10;

	if (ctx->hdr_enabled) {
		struct hdr_sink_metadata *hdr =
			&connector->display_info.hdr_sink_metadata;

		/*
		 * Advertise HDR10 (ST 2084) plus traditional gamma SDR support.
		 * There is no EDID for this panel, so fill the sink metadata in
		 * directly from the panel capabilities.
		 */
		hdr->hdmi_type1.metadata_type = BIT(HDMI_STATIC_METADATA_TYPE1);
		hdr->hdmi_type1.eotf = BIT(HDMI_EOTF_TRADITIONAL_GAMMA_SDR) |
				       BIT(HDMI_EOTF_SMPTE_ST2084);

		/*
		 * Peak luminance in nits. The minimum luminance of the panel
		 * (0.4 nits) rounds down to 0 with the u32 nits units used by
		 * DRM, so leave it at 0.
		 */
		connector->display_info.luminance_range.min_luminance = 0;
		connector->display_info.luminance_range.max_luminance =
			ctx->hdr_peak_brightness;
	}

	ctx->connector = connector;

	return ARRAY_SIZE(panel_hummer_aa590_modes);
}

static const struct drm_panel_funcs panel_hummer_aa590_panel_funcs = {
	.prepare = panel_hummer_aa590_prepare,
	.disable = panel_hummer_aa590_disable,
	.unprepare = panel_hummer_aa590_unprepare,
	.get_modes = panel_hummer_aa590_get_modes,
};

static int panel_hummer_aa590_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(&dsi->dev);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	u16 brightness = backlight_get_brightness(bl);

	/* A brightness write racing with disable/unprepare must not touch DSI. */
	if (!ctx || !ctx->panel_on)
		return 0;

	/*
	 * The panel takes the DBV big-endian, as its own vendor commands do
	 * (0x51 0D BB for 3515): high byte first, then low byte. The old
	 * low-byte-first order turned a minimum level of 1 into 0x0100 (256)
	 * and made the bottom of the slider far too bright.
	 */
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
					 brightness >> 8, brightness & 0xff);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return dsi_ctx.accum_err;
}

static const struct backlight_ops panel_hummer_aa590_bl_ops = {
	.update_status = panel_hummer_aa590_bl_update_status,
};

static struct backlight_device *
panel_hummer_aa590_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		/* Stock oplus,dsi-brightness-default-level. */
		.brightness = 1638,
		/*
		 * Stock normal slider maximum is 3515 (0x0dbb); the panel's raw
		 * 4094 (0x0ffe) top range is only used by HBM commands, which
		 * are driven separately through the hbm sysfs attribute.
		 */
		.max_brightness = 3515,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &panel_hummer_aa590_bl_ops, &props);
}

/*
 * The panel's HBM sequence is used for under-display fingerprint capture.
 * It is taken from the vendor DT:
 *
 *   39 00 00 40 00 00 04 ff 5a a5 1e
 *   39 00 00 40 00 00 02 80 89
 *   39 00 00 40 00 00 04 ff 5a a5 00
 *   39 00 00 00 00 00 03 51 0f 4a
 *
 * mode 0: normal (vendor hbm-off, 0x51 0x0dbb)
 * mode 1: HBM on (0x51 0x0f4a)
 * mode 2: HBM max (0x51 0x10ed)
 */
static int panel_hummer_aa590_hbm_set(
	struct panel_hummer_aa590 *ctx, int mode)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	u32 mode_flags;
	int ret;

	if (mode < 0 || mode > 2)
		return -EINVAL;
	if (ctx->hbm_mode == mode)
		return 0;

	mode_flags = ctx->dsi->mode_flags;
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	if (!mode) {
		if (ctx->hbm_mode == 2)
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx,
						     0x51, 0x0f, 0xfe);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x0d, 0xbb);
	} else {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx,
					     0xff, 0x5a, 0xa5, 0x1e);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x80, 0x89);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx,
					     0xff, 0x5a, 0xa5, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x0f, 0x4a);
		if (mode == 2)
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx,
						     0x51, 0x10, 0xed);
	}

	ret = dsi_ctx.accum_err;
	ctx->dsi->mode_flags = mode_flags;
	if (!ret)
		ctx->hbm_mode = mode;
	return ret;
}

/*
 * Local HBM (LHBM) for the under-display fingerprint sensor, from the vendor
 * DT's lhbm-pressed-icon-on/off-command. 0x96/0x97 select the centre row
 * (0x09d9 = 2521) and 0x98/0x99 the centre column (0x0278 = 632); 0x6e 03
 * turns the local high-brightness window on. Unlike the global HBM bands
 * above this leaves the rest of the panel at the user's brightness.
 *
 * The factory init also writes the "dbv-alpha" pair (page 0x1e C4 and page
 * 0x24 80/81) with 0x048a. The vendor OFP driver can lower this alpha with
 * backlight, so use the same registers to dim the local-HBM window on its own
 * and keep the stock value whenever local HBM is off.
 */
#define AA590_LHBM_ALPHA_DEFAULT	0x048a
/*
 * Factory local-HBM alpha. Fingerprint enrollment needs this full local
 * brightness: at 37% (0x01ae) the JIIOV TA keeps returning acquisition kind
 * 5101 and fprintd reports "finger not centered", even though verification
 * can still work. Keep the stock value for both verify and enroll.
 */
#define AA590_LHBM_ALPHA		0x048a

static int panel_hummer_aa590_lhbm_alpha(struct panel_hummer_aa590 *ctx,
					 u16 alpha)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	u32 mode_flags = ctx->dsi->mode_flags;

	/* Factory alpha registers use HS; the pressed-icon commands use LP. */
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x1e);
	mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, 0xc4,
					 alpha >> 8, alpha & 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x24);
	mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, 0x80, alpha >> 8);
	mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, 0x81, alpha & 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	ctx->dsi->mode_flags = mode_flags;
	return dsi_ctx.accum_err;
}

static int panel_hummer_aa590_lhbm_set(struct panel_hummer_aa590 *ctx,
				       bool on)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	u32 mode_flags;
	int ret;

	if (on) {
		ret = panel_hummer_aa590_lhbm_alpha(ctx, ctx->lhbm_alpha);
		if (ret)
			return ret;
	}

	mode_flags = ctx->dsi->mode_flags;
	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0xa5, 0x00);
	if (on) {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x96, 0x09);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x97, 0xd9);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x98, 0x02);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99, 0x78);
		mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, 0x6e, ctx->lhbm_code);
	} else {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6e, 0x00);
	}

	ret = dsi_ctx.accum_err;
	ctx->dsi->mode_flags = mode_flags;
	if (!on && !ret)
		ret = panel_hummer_aa590_lhbm_alpha(ctx,
						    AA590_LHBM_ALPHA_DEFAULT);
	return ret;
}

/*
 * /dev/fp_illumination: the JIIOV JV0307 sensor under the panel needs light
 * while a finger is down. Use the panel's local-HBM window so only the
 * fingerprint area is lit and the rest of the screen keeps its brightness.
 */
#define AA590_FP_TIMEOUT_MS	10000

struct panel_hummer_aa590_fp {
	struct kref refs;
	struct mutex lock;
	struct miscdevice misc;
	struct delayed_work timeout;
	struct panel_hummer_aa590 *ctx;
	bool opened;
	bool active;
	bool registered;
};

static int aa590_fp_on_locked(struct panel_hummer_aa590_fp *fp)
{
	int ret;

	if (fp->active)
		return 0;

	ret = panel_hummer_aa590_lhbm_set(fp->ctx, true);
	if (ret)
		return ret;

	fp->active = true;
	schedule_delayed_work(&fp->timeout,
			      msecs_to_jiffies(AA590_FP_TIMEOUT_MS));
	return 0;
}

static int aa590_fp_off_locked(struct panel_hummer_aa590_fp *fp)
{
	if (!fp->active)
		return 0;

	cancel_delayed_work(&fp->timeout);
	fp->active = false;

	return panel_hummer_aa590_lhbm_set(fp->ctx, false);
}

static void aa590_fp_timeout(struct work_struct *work)
{
	struct panel_hummer_aa590_fp *fp =
		container_of(to_delayed_work(work),
			     struct panel_hummer_aa590_fp, timeout);

	mutex_lock(&fp->lock);
	aa590_fp_off_locked(fp);
	mutex_unlock(&fp->lock);
}

static void aa590_fp_free(struct kref *refs)
{
	struct panel_hummer_aa590_fp *fp =
		container_of(refs, struct panel_hummer_aa590_fp, refs);

	mutex_destroy(&fp->lock);
	kfree(fp);
}

static int aa590_fp_open(struct inode *inode, struct file *file)
{
	struct panel_hummer_aa590_fp *fp =
		container_of(file->private_data, struct panel_hummer_aa590_fp,
			     misc);
	int ret = 0;

	mutex_lock(&fp->lock);
	if (!fp->ctx)
		ret = -ENODEV;
	else if (fp->opened || fp->active)
		ret = -EBUSY;
	else {
		fp->opened = true;
		kref_get(&fp->refs);
		file->private_data = fp;
	}
	mutex_unlock(&fp->lock);

	return ret ?: nonseekable_open(inode, file);
}

static int aa590_fp_release(struct inode *inode, struct file *file)
{
	struct panel_hummer_aa590_fp *fp = file->private_data;

	mutex_lock(&fp->lock);
	aa590_fp_off_locked(fp);
	fp->opened = false;
	mutex_unlock(&fp->lock);
	kref_put(&fp->refs, aa590_fp_free);

	return 0;
}

static long aa590_fp_ioctl(struct file *file, unsigned int cmd,
			   unsigned long arg)
{
	struct panel_hummer_aa590_fp *fp = file->private_data;
	struct fp_illumination_info info = {
		.version = 1,
		.panel_width = 1264,
		.panel_height = 2780,
		.max_duration_ms = AA590_FP_TIMEOUT_MS,
		.compatible = "oneplus,hummer-aa590",
	};
	u32 on;
	int ret = 0;

	mutex_lock(&fp->lock);
	if (!fp->ctx) {
		ret = -ENODEV;
		goto out;
	}

	switch (cmd) {
	case FP_ILLUMINATION_GET_INFO:
		info.enabled = fp->active;
		info.panel_on = fp->ctx->panel_on;
		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			ret = -EFAULT;
		break;
	case FP_ILLUMINATION_SET:
		if (copy_from_user(&on, (void __user *)arg, sizeof(on)))
			ret = -EFAULT;
		else if (on > 1)
			ret = -EINVAL;
		else
			ret = on ? aa590_fp_on_locked(fp) :
				   aa590_fp_off_locked(fp);
		break;
	default:
		ret = -ENOTTY;
		break;
	}

out:
	mutex_unlock(&fp->lock);
	return ret;
}

static const struct file_operations aa590_fp_fops = {
	.owner = THIS_MODULE,
	.open = aa590_fp_open,
	.release = aa590_fp_release,
	.unlocked_ioctl = aa590_fp_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static void aa590_fp_stop(struct panel_hummer_aa590_fp *fp)
{
	mutex_lock(&fp->lock);
	aa590_fp_off_locked(fp);
	fp->ctx = NULL;
	mutex_unlock(&fp->lock);

	if (fp->registered) {
		misc_deregister(&fp->misc);
		fp->registered = false;
	}
	cancel_delayed_work_sync(&fp->timeout);
}

static void aa590_fp_destroy(void *data)
{
	struct panel_hummer_aa590_fp *fp = data;

	aa590_fp_stop(fp);
	kref_put(&fp->refs, aa590_fp_free);
}

static int aa590_fp_init(struct panel_hummer_aa590 *ctx)
{
	struct panel_hummer_aa590_fp *fp;
	int ret;

	fp = kzalloc_obj(*fp);
	if (!fp)
		return -ENOMEM;

	kref_init(&fp->refs);
	mutex_init(&fp->lock);
	INIT_DELAYED_WORK(&fp->timeout, aa590_fp_timeout);
	fp->ctx = ctx;
	fp->misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR,
		.name = "fp_illumination",
		.fops = &aa590_fp_fops,
		.parent = &ctx->dsi->dev,
		.mode = 0600,
	};

	ret = misc_register(&fp->misc);
	if (ret) {
		kref_put(&fp->refs, aa590_fp_free);
		return ret;
	}
	fp->registered = true;
	ctx->fp = fp;

	return devm_add_action_or_reset(&ctx->dsi->dev, aa590_fp_destroy, fp);
}

static ssize_t hbm_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);

	if (!ctx)
		return -ENODEV;
	return sysfs_emit(buf, "%d\n", ctx->hbm_mode);
}

static ssize_t hbm_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);
	int mode, ret;

	if (!ctx)
		return -ENODEV;
	if (kstrtoint(buf, 0, &mode))
		return -EINVAL;
	ret = panel_hummer_aa590_hbm_set(ctx, mode);
	return ret ? ret : count;
}

static DEVICE_ATTR_RW(hbm);

static ssize_t lhbm_alpha_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);

	if (!ctx)
		return -ENODEV;
	return sysfs_emit(buf, "0x%04x\n", ctx->lhbm_alpha);
}

static ssize_t lhbm_alpha_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);
	unsigned int alpha;

	if (!ctx)
		return -ENODEV;
	if (kstrtouint(buf, 0, &alpha) || alpha > 0x0fff)
		return -EINVAL;
	ctx->lhbm_alpha = alpha;
	return count;
}

static DEVICE_ATTR_RW(lhbm_alpha);

static ssize_t lhbm_code_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);

	if (!ctx)
		return -ENODEV;
	return sysfs_emit(buf, "%u\n", ctx->lhbm_code);
}

static ssize_t lhbm_code_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);
	unsigned int code;

	if (!ctx)
		return -ENODEV;
	if (kstrtouint(buf, 0, &code) || code < 1 || code > 3)
		return -EINVAL;
	ctx->lhbm_code = code;
	return count;
}

static DEVICE_ATTR_RW(lhbm_code);

static ssize_t front_camera_cutout_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);

	if (!ctx)
		return -ENODEV;
	return sysfs_emit(buf, "%u,%u:%u,%u\n",
			  ctx->front_camera_cutout[0], ctx->front_camera_cutout[1],
			  ctx->front_camera_cutout[2], ctx->front_camera_cutout[3]);
}

static DEVICE_ATTR_RO(front_camera_cutout);

static ssize_t front_camera_x_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);

	if (!ctx)
		return -ENODEV;
	return sysfs_emit(buf, "%u\n",
			  (ctx->front_camera_cutout[0] +
			   ctx->front_camera_cutout[2]) / 2);
}

static DEVICE_ATTR_RO(front_camera_x);

static ssize_t front_camera_y_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);

	if (!ctx)
		return -ENODEV;
	return sysfs_emit(buf, "%u\n",
			  (ctx->front_camera_cutout[1] +
			   ctx->front_camera_cutout[3]) / 2);
}

static DEVICE_ATTR_RO(front_camera_y);

static ssize_t front_camera_radius_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct panel_hummer_aa590 *ctx = dev_get_drvdata(dev);
	u32 width, height;

	if (!ctx)
		return -ENODEV;
	width = ctx->front_camera_cutout[2] - ctx->front_camera_cutout[0];
	height = ctx->front_camera_cutout[3] - ctx->front_camera_cutout[1];
	return sysfs_emit(buf, "%u\n", max(width, height) / 2);
}

static DEVICE_ATTR_RO(front_camera_radius);

static struct attribute *panel_aa577_hbm_attrs[] = {
	&dev_attr_hbm.attr,
	&dev_attr_lhbm_alpha.attr,
	&dev_attr_lhbm_code.attr,
	&dev_attr_front_camera_cutout.attr,
	&dev_attr_front_camera_x.attr,
	&dev_attr_front_camera_y.attr,
	&dev_attr_front_camera_radius.attr,
	NULL,
};

static const struct attribute_group panel_aa577_hbm_group = {
	.attrs = panel_aa577_hbm_attrs,
};

static int panel_hummer_aa590_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct panel_hummer_aa590 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct panel_hummer_aa590, panel,
				   &panel_hummer_aa590_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	/*
	 * Vendor power-on order: VDDIO, then the VDDDR switch (PM8550VE-F
	 * GPIO 7, a fixed regulator in the device tree), then VCI.
	 */
	ctx->supplies[0].supply = "vddio";
	ctx->supplies[1].supply = "vddr";
	ctx->supplies[2].supply = "vci";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	ctx->lhbm_alpha = AA590_LHBM_ALPHA;
	ctx->lhbm_code = 0x03;

	ctx->hdr_enabled = device_property_read_bool(dev, "hdr-enabled");
	if (ctx->hdr_enabled)
		device_property_read_u32(dev, "hdr-peak-brightness",
					 &ctx->hdr_peak_brightness);

	/* Stock ro.oplus.display.screenhole.positon=596,40:668,112. */
	ctx->front_camera_cutout[0] = 596;
	ctx->front_camera_cutout[1] = 40;
	ctx->front_camera_cutout[2] = 668;
	ctx->front_camera_cutout[3] = 112;
	if (device_property_read_u32_array(dev, "front-camera-cutout",
					   ctx->front_camera_cutout, 4))
		dev_dbg(dev, "no front-camera-cutout property; using stock AA590 geometry\n");

	ret = devm_device_add_group(dev, &panel_aa577_hbm_group);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add HBM attribute\n");

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB101010;
	dsi->mode_flags = MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS |
			  MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = panel_hummer_aa590_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	ret = aa590_fp_init(ctx);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to register fingerprint illumination\n");

	drm_panel_add(&ctx->panel);

	/* This panel only supports DSC; unconditionally enable it */
	dsi->dsc = &ctx->dsc;

	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 2;

	/* MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT packs both slices per line. */
	ctx->dsc.slice_height = 20;
	ctx->dsc.slice_width = 632;

	WARN_ON(1264 % ctx->dsc.slice_width);
	ctx->dsc.slice_count = 1264 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 10;
	ctx->dsc.bits_per_pixel = 8 << 4; /* 4 fractional bits */
	ctx->dsc.block_pred_enable = true;

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	return 0;
}

static void panel_hummer_aa590_remove(struct mipi_dsi_device *dsi)
{
	struct panel_hummer_aa590 *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id panel_hummer_aa590_of_match[] = {
	{ .compatible = "oneplus,hummer-aa590" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, panel_hummer_aa590_of_match);

static struct mipi_dsi_driver panel_hummer_aa590_driver = {
	.probe = panel_hummer_aa590_probe,
	.remove = panel_hummer_aa590_remove,
	.driver = {
		.name = "panel-oneplus-hummer-aa590",
		.of_match_table = panel_hummer_aa590_of_match,
	},
};
module_mipi_dsi_driver(panel_hummer_aa590_driver);

MODULE_AUTHOR("Dry-Earth <276507388+Dry-Earth@users.noreply.github.com>");
MODULE_DESCRIPTION("BOE AA590 panel of the OnePlus Ace 5 Pro (hummer)");
MODULE_LICENSE("GPL");
