// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi "k16_38_0c_0a" 6.67" 1080x2400 AMOLED DSC video-mode panel, as
 * used in the Redmi Note 11 Pro+ 5G (pissarro).
 *
 * Init sequence, timings and DSC settings from Xiaomi's vendor driver
 * panel-k16-38-0c-0a-dsc-vdo.c. Driver structure after Ac1d1x's port of
 * the sibling k16_38_0e_0b panel.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/math.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>

#include <drm/display/drm_dsc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#define K16_MAX_BRIGHTNESS	2047
/*
 * Panel level for brightness 0. Level 0 is black, which leaves the user
 * without a visible slider to turn it up again. 8 is the lowest level the
 * vendor driver treats as normal, and still readable indoors.
 */
#define K16_MIN_LEVEL		8

struct k16_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct regulator *vci;
	struct gpio_desc *vddi_gpio;
	struct gpio_desc *reset_gpio;
};

static inline struct k16_panel *to_k16_panel(struct drm_panel *panel)
{
	return container_of(panel, struct k16_panel, panel);
}

static void k16_reset(struct k16_panel *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(12);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(12);
}

static int k16_on(struct k16_panel *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	/* sleep out */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11);
	mipi_dsi_msleep(&dsi_ctx, 20);

	/* Dimming Control */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF0, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB2, 0x01, 0x31);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xDF, 0x09, 0x30, 0x95, 0x46,
				     0xE9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF0, 0xA5, 0xA5);

	/* Compression Enable */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9D, 0x01);
	/* PPS Setting */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9E, 0x11, 0x00, 0x00, 0x89,
				     0x30, 0x80, 0x09, 0x60, 0x04, 0x38, 0x00,
				     0x28, 0x02, 0x1C, 0x02, 0x1C, 0x02, 0x00,
				     0x02, 0x0E, 0x00, 0x20, 0x03, 0xDD, 0x00,
				     0x07, 0x00, 0x0C, 0x02, 0x77, 0x02, 0x8B,
				     0x18, 0x00, 0x10, 0xF0, 0x03, 0x0C, 0x20,
				     0x00, 0x06, 0x0B, 0x0B, 0x33, 0x0E, 0x1C,
				     0x2A, 0x38, 0x46, 0x54, 0x62, 0x69, 0x70,
				     0x77, 0x79, 0x7B, 0x7D, 0x7E, 0x01, 0x02,
				     0x01, 0x00, 0x09, 0x40, 0x09, 0xBE, 0x19,
				     0xFC, 0x19, 0xFA, 0x19, 0xF8, 0x1A, 0x38,
				     0x1A, 0x78, 0x1A, 0xB6, 0x2A, 0xF6, 0x2B,
				     0x34, 0x2B, 0x74, 0x3B, 0x74, 0x6B, 0xF4,
				     0x00);

	/* Level2 Access Enable */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF0, 0x5A, 0x5A);

	/* 60 Hz */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0x21);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF7, 0x0B);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x15, 0xF6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF6, 0xF0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x28, 0xF6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF6, 0xF0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x3B, 0xF6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF6, 0xF0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x0A, 0xF4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF4, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x11, 0xF4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF4, 0xEE);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x18, 0xB2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB2, 0x1C);

	/* Flat Gamma Control */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x88, 0xB1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB1, 0x27, 0x0D, 0xFB, 0x0F,
				     0xA4, 0x86, 0x01, 0xFF, 0x10, 0x33, 0xFF,
				     0x10, 0xFF, 0x35, 0x34, 0x5A, 0x0A, 0x0A,
				     0x0A, 0x29, 0x29, 0x29, 0x37, 0x37, 0x37,
				     0x41, 0x41, 0x41, 0x45, 0x45, 0x45, 0x1B,
				     0x2F, 0xDA, 0x18, 0x74, 0x80, 0x00, 0x00,
				     0x22);

	/* VINT Voltage control */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xFC, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x11, 0xFE);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xFE, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xFC, 0xA5, 0xA5);

	/* Dimming Setting */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x0D, 0xB2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB2, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x0C, 0xB2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB2, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF7, 0x0B);

	/* ESD Setting */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xFC, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xE1, 0x9B);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x05, 0xE1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xE1, 0xF9, 0xFC);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xED, 0x01, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB0, 0x00, 0x06, 0xF4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF4, 0x1F);

	/* Level2 Access Disable */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xF0, 0xA5, 0xA5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xFC, 0xA5, 0xA5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00);

	mipi_dsi_msleep(&dsi_ctx, 100);

	/* Display on */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29, 0x00);

	return dsi_ctx.accum_err;
}

static int k16_prepare(struct drm_panel *panel)
{
	struct k16_panel *ctx = to_k16_panel(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	gpiod_set_value_cansleep(ctx->vddi_gpio, 1);

	ret = regulator_enable(ctx->vci);
	if (ret) {
		dev_err(dev, "failed to enable vci: %d\n", ret);
		gpiod_set_value_cansleep(ctx->vddi_gpio, 0);
		return ret;
	}

	k16_reset(ctx);

	ret = k16_on(ctx);
	if (ret < 0) {
		dev_err(dev, "failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_disable(ctx->vci);
		gpiod_set_value_cansleep(ctx->vddi_gpio, 0);
		return ret;
	}

	return 0;
}

static int k16_unprepare(struct drm_panel *panel)
{
	struct k16_panel *ctx = to_k16_panel(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 10);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 150);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_disable(ctx->vci);
	gpiod_set_value_cansleep(ctx->vddi_gpio, 0);

	return 0;
}

/* 60 Hz: the 120 Hz timings with a long vertical front porch */
static const struct drm_display_mode k16_mode = {
	.clock = 365384,
	.hdisplay = 1080,
	.hsync_start = 1080 + 98,
	.hsync_end = 1080 + 98 + 16,
	.htotal = 1080 + 98 + 16 + 58,
	.vdisplay = 2400,
	.vsync_start = 2400 + 2452,
	.vsync_end = 2400 + 2452 + 2,
	.vtotal = 2400 + 2452 + 2 + 10,
	.width_mm = 70,
	.height_mm = 155,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int k16_get_modes(struct drm_panel *panel,
			 struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &k16_mode);
}

static const struct drm_panel_funcs k16_panel_funcs = {
	.prepare = k16_prepare,
	.unprepare = k16_unprepare,
	.get_modes = k16_get_modes,
};

static int k16_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 level = 0;
	int ret;

	/* 0..max is spread over the visible levels; black only when blanked */
	if (!backlight_is_blank(bl))
		level = K16_MIN_LEVEL +
			DIV_ROUND_CLOSEST(backlight_get_brightness(bl) *
					  (K16_MAX_BRIGHTNESS - K16_MIN_LEVEL),
					  K16_MAX_BRIGHTNESS);

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, level);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return ret;
}

static const struct backlight_ops k16_bl_ops = {
	.update_status = k16_bl_update_status,
};

static struct backlight_device *k16_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 1023,
		.max_brightness = K16_MAX_BRIGHTNESS,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &k16_bl_ops, &props);
}

static int k16_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct k16_panel *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct k16_panel, panel,
				   &k16_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->vci = devm_regulator_get(dev, "vci");
	if (IS_ERR(ctx->vci))
		return dev_err_probe(dev, PTR_ERR(ctx->vci), "failed to get vci\n");

	ctx->vddi_gpio = devm_gpiod_get(dev, "vddi-enable", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->vddi_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->vddi_gpio),
				     "failed to get vddi-enable gpio\n");

	/* left deasserted: LK has the panel running */
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "failed to get reset gpio\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_SYNC_PULSE |
			  MIPI_DSI_MODE_LPM;
	/* the vendor driver runs the link at 1.1 Gbps per lane */
	dsi->hs_rate = 1100000000;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = k16_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	/* DSC 1.1, 8 bpc, 8 bpp, two 540x40 slices per line */
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.slice_height = 40;
	ctx->dsc.slice_width = 540;
	ctx->dsc.slice_count = 1080 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 8;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = true;
	dsi->dsc = &ctx->dsc;

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		dev_err_probe(dev, ret, "failed to attach to DSI host\n");
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	return 0;
}

static void k16_remove(struct mipi_dsi_device *dsi)
{
	struct k16_panel *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id k16_of_match[] = {
	{ .compatible = "xiaomi,k16-38-0c-0a" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, k16_of_match);

static struct mipi_dsi_driver k16_driver = {
	.probe = k16_probe,
	.remove = k16_remove,
	.driver = {
		.name = "panel-xiaomi-k16-38-0c-0a",
		.of_match_table = k16_of_match,
	},
};
module_mipi_dsi_driver(k16_driver);

MODULE_DESCRIPTION("DRM driver for the Xiaomi k16_38_0c_0a DSC AMOLED panel");
MODULE_LICENSE("GPL");
