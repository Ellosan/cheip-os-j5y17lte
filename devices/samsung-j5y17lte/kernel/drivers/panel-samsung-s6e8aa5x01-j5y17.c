// SPDX-License-Identifier: GPL-2.0-only
/*
 * AMOLED panel of the Samsung Galaxy J5 (2017), S6E8AA5X01 controller.
 *
 * Start-up commands and timings from Samsung's GPL kernel for the SM-J530F
 * (decon_7870/panels/s6e8aa5x01_j5y17*). Structure after
 * panel-samsung-s6e8aa5x01-ams561ra01.c by Kaustabh Chakraborty.
 *
 * Samsung computes a gamma table for each brightness from the panel's
 * calibration data. Here the gamma stays at its reference value, to which the
 * controller applies that calibration by itself, and the brightness is set
 * with the light emission time only (AID). No voltage ever leaves the values
 * Samsung uses at 360 nit.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

/* Lines without light in each frame: Samsung's values for 360 and 5 nit */
#define J5Y17_AID_BRIGHT	0x00f
#define J5Y17_AID_DARK		0x4ee

#define J5Y17_MAX_BRIGHTNESS	255
#define J5Y17_DEF_BRIGHTNESS	128

static const struct regulator_bulk_data j5y17_supplies[] = {
	{ .supply = "vdd" },	/* 3.0 V */
	{ .supply = "vci" },	/* 1.8 V */
};

struct j5y17_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct backlight_device *bl;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data *supplies;
	/* The panel takes commands; changed with the backlight's lock held */
	bool enabled;
};

static inline struct j5y17_panel *to_j5y17(struct drm_panel *panel)
{
	return container_of(panel, struct j5y17_panel, panel);
}

static void j5y17_write_brightness(struct mipi_dsi_multi_context *dsi, int level)
{
	unsigned int aid;

	level = clamp(level, 1, J5Y17_MAX_BRIGHTNESS);
	aid = J5Y17_AID_DARK - (J5Y17_AID_DARK - J5Y17_AID_BRIGHT) *
	      (level - 1) / (J5Y17_MAX_BRIGHTNESS - 1);

	mipi_dsi_dcs_write_seq_multi(dsi, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_var_seq_multi(dsi, 0xb2, aid >> 8, aid & 0xff);
	mipi_dsi_dcs_write_seq_multi(dsi, 0xf7, 0x03);
	mipi_dsi_dcs_write_seq_multi(dsi, 0xf0, 0xa5, 0xa5);
}

/* Level 0 (also blanked) turns the pixels off: on AMOLED that is truly dark */
static int j5y17_bl_update_status(struct backlight_device *bl)
{
	struct j5y17_panel *ctx = bl_get_data(bl);
	struct mipi_dsi_multi_context dsi = { .dsi = ctx->dsi };
	int level = backlight_get_brightness(bl);

	if (!ctx->enabled)
		return 0;

	if (level) {
		j5y17_write_brightness(&dsi, level);
		mipi_dsi_dcs_set_display_on_multi(&dsi);
	} else {
		mipi_dsi_dcs_set_display_off_multi(&dsi);
	}

	return dsi.accum_err;
}

static const struct backlight_ops j5y17_bl_ops = {
	.update_status = j5y17_bl_update_status,
};

static int j5y17_prepare(struct drm_panel *panel)
{
	struct j5y17_panel *ctx = to_j5y17(panel);
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(j5y17_supplies), ctx->supplies);
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);

	return 0;
}

static int j5y17_unprepare(struct drm_panel *panel)
{
	struct j5y17_panel *ctx = to_j5y17(panel);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(10000, 11000);

	return regulator_bulk_disable(ARRAY_SIZE(j5y17_supplies), ctx->supplies);
}

static int j5y17_enable(struct drm_panel *panel)
{
	struct j5y17_panel *ctx = to_j5y17(panel);
	struct mipi_dsi_multi_context dsi = { .dsi = ctx->dsi };

	mipi_dsi_msleep(&dsi, 5);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi);
	mipi_dsi_msleep(&dsi, 20);

	/* reference gamma, emission time, ELVSS */
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xca,
				     0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
				     0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
				     0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
				     0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
				     0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
				     0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xb2, 0x04, 0xee);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xb6, 0xbc, 0x0f);
	/* automatic current limit off */
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xb5, 0x40, 0x7f, 0x14, 0x14);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0x55, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xf7, 0x03);
	/* panel temperature: 25 degrees */
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xb0, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xb8, 0x19);
	/* pixel layout, dimming, error flag */
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xc0, 0xd8, 0xd8, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xb0, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xb8, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xcc, 0x4c);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xe7, 0xed, 0xc7, 0x23, 0x67);
	mipi_dsi_msleep(&dsi, 120);
	mipi_dsi_dcs_write_seq_multi(&dsi, 0xf0, 0xa5, 0xa5);
	if (dsi.accum_err)
		return dsi.accum_err;

	/* The brightness command also turns the pixels on */
	mutex_lock(&ctx->bl->update_lock);
	ctx->enabled = true;
	mutex_unlock(&ctx->bl->update_lock);

	return 0;
}

static int j5y17_disable(struct drm_panel *panel)
{
	struct j5y17_panel *ctx = to_j5y17(panel);
	struct mipi_dsi_multi_context dsi = { .dsi = ctx->dsi };

	mutex_lock(&ctx->bl->update_lock);
	ctx->enabled = false;
	mutex_unlock(&ctx->bl->update_lock);

	mipi_dsi_dcs_set_display_off_multi(&dsi);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi);
	mipi_dsi_msleep(&dsi, 120);

	/* The power goes off next, whatever the panel answered */
	return 0;
}

/*
 * The clock is the display PLL's 73 MHz, 60.2 Hz with these timings, and not
 * the 72.763 MHz of exactly 60 Hz: DECON rounds its divider up, so a mode
 * slower than the PLL by any amount is shown at half the rate, 30 Hz, which
 * on this panel flickers.
 */
static const struct drm_display_mode j5y17_mode = {
	.clock = 73000,
	.hdisplay = 720,
	.hsync_start = 720 + 130,
	.hsync_end = 720 + 130 + 20,
	.htotal = 720 + 130 + 20 + 60,
	.vdisplay = 1280,
	.vsync_start = 1280 + 14,
	.vsync_end = 1280 + 14 + 2,
	.vtotal = 1280 + 14 + 2 + 8,
	.width_mm = 65,
	.height_mm = 115,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int j5y17_get_modes(struct drm_panel *panel,
			   struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &j5y17_mode);
}

static const struct drm_panel_funcs j5y17_panel_funcs = {
	.prepare = j5y17_prepare,
	.unprepare = j5y17_unprepare,
	.enable = j5y17_enable,
	.disable = j5y17_disable,
	.get_modes = j5y17_get_modes,
};

static int j5y17_probe(struct mipi_dsi_device *dsi)
{
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.scale = BACKLIGHT_SCALE_LINEAR,
		.max_brightness = J5Y17_MAX_BRIGHTNESS,
		.brightness = J5Y17_DEF_BRIGHTNESS,
	};
	struct device *dev = &dsi->dev;
	struct j5y17_panel *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct j5y17_panel, panel,
				   &j5y17_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(j5y17_supplies),
					    j5y17_supplies, &ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	/* As is: the bootloader's picture stays until the display starts */
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "failed to get reset gpio\n");

	ctx->bl = devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
						 &j5y17_bl_ops, &props);
	if (IS_ERR(ctx->bl))
		return dev_err_probe(dev, PTR_ERR(ctx->bl),
				     "failed to register backlight\n");
	/* drm_panel_enable() and _disable() switch it with the panel */
	ctx->panel.backlight = ctx->bl;
	ctx->panel.prepare_prev_first = true;

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_MODE_VIDEO_NO_HFP;

	drm_panel_add(&ctx->panel);

	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "failed to attach to DSI host\n");
	}

	return 0;
}

static void j5y17_remove(struct mipi_dsi_device *dsi)
{
	struct j5y17_panel *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id j5y17_of_match[] = {
	{ .compatible = "samsung,s6e8aa5x01-j5y17" },
	{ }
};
MODULE_DEVICE_TABLE(of, j5y17_of_match);

static struct mipi_dsi_driver j5y17_driver = {
	.probe = j5y17_probe,
	.remove = j5y17_remove,
	.driver = {
		.name = "panel-samsung-s6e8aa5x01-j5y17",
		.of_match_table = j5y17_of_match,
	},
};
module_mipi_dsi_driver(j5y17_driver);

MODULE_DESCRIPTION("Samsung Galaxy J5 (2017) AMOLED panel");
MODULE_LICENSE("GPL");
