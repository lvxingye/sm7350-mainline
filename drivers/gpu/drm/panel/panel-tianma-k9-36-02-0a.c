// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tianma K9 36 02 0a MP AMOLED panel
 *
 * 1080x2400, 4-lane DSI command mode, DSC 1.1, 10bpc / 8bpp.
 * The initialization sequence is taken from the downstream
 * dsi-panel-k9-36-02-0a-mp-dsc-cmd.dtsi.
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
#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>

#include <video/mipi_display.h>

struct k9_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[4];
};

/*
 * Debug switch: keep the bootloader-initialized panel state and never send
 * any DCS command (no reset, no init sequence, no PPS, no backlight).  Used
 * to tell a broken panel init apart from a broken DSI/DSC stream setup.
 */
static bool skip_panel_init;
module_param(skip_panel_init, bool, 0644);
MODULE_PARM_DESC(skip_panel_init, "Keep the bootloader panel state (no DCS commands)");

static inline struct k9_panel *to_k9_panel(struct drm_panel *panel)
{
	return container_of(panel, struct k9_panel, panel);
}

/*
 * The downstream command blob uses the Qualcomm packet format:
 *   type, last, vc, ack, wait, len_hi, len_lo, payload...
 * Commands which mainline sends itself (DSC PPS, sleep out, display on,
 * write_mem_start) are filtered out at runtime.
 */
static const u8 k9_init_60[] = {
	0x39, 0x01, 0x00, 0x00, 0x00, 0x00, 0x06, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00, 0x15, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x02, 0xb2, 0x58, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x6f, 0x02, 0x39,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xb2, 0x0c, 0x0c, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
	0xbe, 0x0e, 0x0b, 0x14, 0x13, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x6f, 0x05, 0x15, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x02, 0xbe, 0x8a, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xc0, 0x66,
	0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x6f, 0x08, 0x15, 0x01, 0x00, 0x00, 0x00, 0x00, 0x02,
	0xb5, 0x32, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x07, 0x39,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0xc0, 0x00, 0x02, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06,
	0xf0, 0x55, 0xaa, 0x52, 0x08, 0x01, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0xd1, 0x07, 0x00,
	0x04, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x3b, 0x00, 0x10, 0x00, 0x30, 0x15, 0x01, 0x00,
	0x00, 0x00, 0x00, 0x02, 0x90, 0x01, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x13, 0x91, 0xab, 0x28,
	0x00, 0x0c, 0xc2, 0x00, 0x03, 0x1c, 0x01, 0x7e, 0x00, 0x0f, 0x08, 0xbb, 0x04, 0x3d, 0x10, 0xf0,
	0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03, 0x01, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
	0x51, 0x00, 0x00, 0x00, 0x00, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x53, 0x20, 0x15, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x02, 0x35, 0x00, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x2a, 0x00,
	0x00, 0x04, 0x37, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x2b, 0x00, 0x00, 0x09, 0x5f, 0x15,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x02, 0x2f, 0x02, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0xff,
	0xaa, 0x55, 0xa5, 0x81, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x6f, 0x0f, 0x39, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x03, 0xfd, 0x01, 0x5a, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x6f, 0x04,
	0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xfd, 0x5f, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	0x6f, 0x1a, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xfd, 0x5f, 0x05, 0x01, 0x00, 0x00, 0x00,
	0x00, 0x01, 0x2c, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00,
	0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0xca, 0x12, 0x00, 0x92, 0x02, 0x15, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x02, 0x6f, 0x02, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xec, 0x80, 0x10, 0x39,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x01, 0x39, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x03, 0xcd, 0x05, 0x31, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x6f, 0x10, 0x15,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xd8, 0x0c, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0xf0,
	0x55, 0xaa, 0x52, 0x08, 0x05, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xb3, 0x86, 0x80, 0x39,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xb5, 0x85, 0x81, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
	0xb7, 0x85, 0x00, 0x00, 0x81, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0xb8, 0x05, 0x00, 0x00,
	0x81, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xec, 0x0d, 0x11, 0x15, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x02, 0x6f, 0x02, 0x39, 0x01, 0x00, 0x00, 0x00, 0x00, 0x13, 0xec, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x39, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x06, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x01, 0x15, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x02, 0x6f, 0x01, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0xd2, 0x01, 0x28, 0x33, 0x15,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x6f, 0x06, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xd2,
	0x00, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x6f, 0x0f, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x02, 0xd2, 0x00, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x6f, 0x09, 0x15, 0x01, 0x00, 0x00,
	0x00, 0x00, 0x02, 0xd2, 0x00, 0x05, 0x01, 0x00, 0x00, 0x32, 0x00, 0x02, 0x11, 0x00, 0x05, 0x01,
	0x00, 0x00, 0x10, 0x00, 0x02, 0x29, 0x00,
};

static void k9_reset(struct k9_panel *ctx)
{
	gpiod_set_value_cansleep(ctx->reset, 1);
	msleep(11);
	gpiod_set_value_cansleep(ctx->reset, 0);
	msleep(1);
	gpiod_set_value_cansleep(ctx->reset, 1);
	msleep(11);
}

static int k9_send_init(struct mipi_dsi_device *dsi,
			const u8 *blob, size_t len)
{
	size_t i = 0;

	while (i + 7 <= len) {
		u8 wait = blob[i + 4];
		u16 plen = (blob[i + 5] << 8) | blob[i + 6];
		const u8 *payload = blob + i + 7;
		ssize_t ret;

		if (i + 7 + plen > len)
			return -EINVAL;

		/*
		 * Sleep out / display on / write_mem_start are sent by the
		 * driver itself in k9_enable().  The vendor's short 0x91
		 * ("DSC setting") command must be forwarded: the panel uses
		 * it to configure its DSC decoder before the generated PPS
		 * arrives.
		 */
		if (plen && payload[0] != 0x11 && payload[0] != 0x29 &&
		    payload[0] != 0x2c) {
			int tries;

			/*
			 * The first transfer after the panel reset frequently
			 * times out (-110) while the DSI link settles.  A
			 * failed vendor unlock (F0 55 AA ...) makes the panel
			 * ignore the rest of the init sequence, so retry.
			 */
			for (tries = 0; tries < 3; tries++) {
				ret = mipi_dsi_dcs_write_buffer(dsi, payload, plen);
				if (ret >= 0)
					break;
				pr_err("k9_init: cmd %02x failed (%zd), retry %d\n",
				       payload[0], ret, tries + 1);
				msleep(5);
			}
			if (ret < 0)
				return ret;
		}

		if (wait)
			msleep(wait);

		i += 7 + plen;
	}

	return 0;
}

static int k9_prepare(struct drm_panel *panel)
{
	struct k9_panel *ctx = to_k9_panel(panel);
	struct mipi_dsi_device *dsi = ctx->dsi;
	int ret;

	if (skip_panel_init) {
		pr_err("k9_prepare: skip_panel_init, keeping bootloader state\n");
		return 0;
	}

	pr_err("k9_prepare: start\n");
	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0)
		return ret;

	k9_reset(ctx);
	pr_err("k9_prepare: reset done\n");

	/* Let the DSI link/PHY settle after the panel reset before the
	 * first DCS transfer; the first command otherwise times out. */
	msleep(20);

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	ret = k9_send_init(dsi, k9_init_60, sizeof(k9_init_60));
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	pr_err("k9_prepare: send_init ret=%d\n", ret);
	if (ret < 0) {
		gpiod_set_value_cansleep(ctx->reset, 0);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		return ret;
	}

	mipi_dsi_compression_mode(dsi, true);
	pr_err("k9_prepare: done\n");

	return 0;
}

static int k9_unprepare(struct drm_panel *panel)
{
	struct k9_panel *ctx = to_k9_panel(panel);

	if (skip_panel_init)
		return 0;

	gpiod_set_value_cansleep(ctx->reset, 0);
	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);

	return 0;
}

static const struct drm_display_mode k9_mode = {
	.clock = 241793,
	.hdisplay = 1080,
	.hsync_start = 1096,
	.hsync_end = 1104,
	.htotal = 1112,
	.vdisplay = 2400,
	.vsync_start = 3612,
	.vsync_end = 3616,
	.vtotal = 3624,
	.width_mm = 68,
	.height_mm = 152,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int k9_enable(struct drm_panel *panel)
{
	struct k9_panel *ctx = to_k9_panel(panel);
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct drm_dsc_picture_parameter_set pps;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };

	if (!dsi->dsc) {
		dev_err(&dsi->dev, "DSC not attached to DSI\n");
		return -ENODEV;
	}

	if (skip_panel_init) {
		pr_err("k9_enable: skip_panel_init, no DCS/PPS\n");
		return 0;
	}

	pr_err("k9_enable: start\n");
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);
	pr_err("k9_enable: sleep out sent\n");
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	/*
	 * Match the downstream order: the PPS is sent after the panel is
	 * awake and the display is on.  Sending it while the panel is still
	 * in sleep mode leaves the DSC decoder unconfigured.
	 */
	drm_dsc_pps_payload_pack(&pps, dsi->dsc);
	mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);
	mipi_dsi_msleep(&dsi_ctx, 20);
	pr_err("k9_enable: pps sent\n");
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x07, 0xff, 0x00, 0x00);
	pr_err("k9_enable: done err=%d\n", dsi_ctx.accum_err);

	{
		u8 pm = 0xaa;
		int r = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_POWER_MODE,
					  &pm, 1);
		pr_err("k9_enable: read powermode r=%d pm=0x%02x\n", r, pm);
	}

	return dsi_ctx.accum_err;
}

static int k9_disable(struct drm_panel *panel)
{
	struct k9_panel *ctx = to_k9_panel(panel);
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };

	if (skip_panel_init)
		return 0;

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static int k9_get_modes(struct drm_panel *panel,
			struct drm_connector *connector)
{
	int ret;

	ret = drm_connector_helper_get_modes_fixed(connector, &k9_mode);
	dev_info(panel->dev, "k9_get_modes: ret=%d modes_empty=%d\n",
		 ret, list_empty(&connector->modes));
	return ret;
}

static const struct drm_panel_funcs k9_funcs = {
	.prepare = k9_prepare,
	.unprepare = k9_unprepare,
	.enable = k9_enable,
	.disable = k9_disable,
	.get_modes = k9_get_modes,
};

static int k9_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	u8 data[5] = { 0x51, brightness >> 8, brightness & 0xff, 0, 0 };

	if (skip_panel_init)
		return 0;

	return mipi_dsi_dcs_write_buffer(dsi, data, sizeof(data));
}

static const struct backlight_ops k9_bl_ops = {
	.update_status = k9_bl_update_status,
};

static struct backlight_device *k9_create_backlight(struct mipi_dsi_device *dsi)
{
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 0x7ff,
		.max_brightness = 0x7ff,
	};

	return devm_backlight_device_register(&dsi->dev, dev_name(&dsi->dev),
					     &dsi->dev, dsi, &k9_bl_ops, &props);
}

static int k9_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct k9_panel *ctx;
	struct drm_dsc_config *dsc;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct k9_panel, panel, &k9_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	dsc = devm_kzalloc(dev, sizeof(*dsc), GFP_KERNEL);
	if (!dsc)
		return -ENOMEM;

	dsc->dsc_version_major = 0x1;
	dsc->dsc_version_minor = 0x1;
	dsc->slice_height = 12;
	dsc->slice_width = 1080;
	dsc->slice_count = 1;
	dsc->bits_per_component = 10;
	dsc->bits_per_pixel = 8 << 4;
	dsc->block_pred_enable = true;
	dsi->dsc = dsc;

	ctx->supplies[0].supply = "vddio";
	ctx->supplies[1].supply = "dvdd";
	ctx->supplies[2].supply = "vdd";
	ctx->supplies[3].supply = "ibb";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret < 0)
		return ret;

	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	/* RGB888: RGB101010+DSC without widebus breaks the command path */
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_LPM | MIPI_DSI_CLOCK_NON_CONTINUOUS;
	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = k9_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to attach to DSI host: %d\n", ret);
		drm_panel_remove(&ctx->panel);
	}

	return ret;
}

static void k9_remove(struct mipi_dsi_device *dsi)
{
	struct k9_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id k9_of_match[] = {
	{ .compatible = "tianma,k9-36-02-0a" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, k9_of_match);

static struct mipi_dsi_driver k9_driver = {
	.probe = k9_probe,
	.remove = k9_remove,
	.driver = {
		.name = "panel-tianma-k9-36-02-0a",
		.of_match_table = k9_of_match,
	},
};

module_mipi_dsi_driver(k9_driver);

MODULE_DESCRIPTION("Tianma K9 36 02 0a AMOLED panel driver");
MODULE_LICENSE("GPL");
