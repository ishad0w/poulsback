// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2011, Intel Corporation.
 * All Rights Reserved.
 *
 **************************************************************************/

#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/sizes.h>

#include <drm/drm_edid.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#include "cdv_device.h"
#include "intel_bios.h"
#include "poulsback_chip_power.h"
#include "poulsback_errsite.h"
#include "poulsback_gpu.h"
#include "poulsback_lvds.h"
#include "poulsback_msvdx_platform.h"
#include "poulsback_sgx.h"
#include "poulsback_sleep.h"
#include "power.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"
#include "psb_reg.h"

/*
 * Cedarview (GMA 3600/3650), derived from Linux's gma500. Pipe A drives the VGA
 * DAC or one of the HDMI ports, pipe B the LVDS panel. DisplayPort and eDP have
 * no path. What has run on a board: docs/internals/kernel/display.md#cedarview.
 */

#define VGA_SR_INDEX		0x3c4
#define VGA_SR_DATA		0x3c5

/* The firmware's console plane, and its self-refresh, which no watermark here
 * enables again (cdv_update_wm). The overlay's address is not written: that
 * makes the overlay load its registers from there, and its page is in the table
 * only once a picture is shown (poulsback_overlay.c). Address 0 of the GTT is the
 * firmware's picture. */
static void cdv_firmware_off(struct drm_device *dev)
{
	u32 self = REG_READ(FW_BLC_SELF);
	u8 sr1;

	if (self & FW_BLC_SELF_EN) {
		drm_info(dev, "The firmware left self-refresh on (0x%08x): switched off\n", self);
		REG_WRITE(FW_BLC_SELF, self & ~FW_BLC_SELF_EN);
		REG_READ(FW_BLC_SELF);
		gma_wait_for_vblank(dev);
	}

	outb(1, VGA_SR_INDEX);
	sr1 = inb(VGA_SR_DATA);
	outb(sr1 | 1 << 5, VGA_SR_DATA);
	udelay(300);

	REG_WRITE(VGACNTRL, VGA_DISP_DISABLE);
	REG_READ(VGACNTRL);
}

/* The gates of both pipes, the PLLs and the ports stay open: a clock gated off
 * during a mode set can cost its lock or a flicker. The firmware's other bits
 * stay. A resume does it again before any other display write. */
static void cdv_clock_gates_open(struct drm_device *dev)
{
	REG_WRITE(DSPCLK_GATE_D,
		  REG_READ(DSPCLK_GATE_D) | DPUNIT_PIPEB_GATE_DISABLE | DPUNIT_PIPEA_GATE_DISABLE |
			  DPCUNIT_CLOCK_GATE_DISABLE | DPLSUNIT_CLOCK_GATE_DISABLE |
			  DPOUNIT_CLOCK_GATE_DISABLE | DPIOUNIT_CLOCK_GATE_DISABLE);
	REG_READ(DSPCLK_GATE_D);
	usleep_range(500, 1000);
}

/* A panel that the firmware has lit is one, whatever the VBT says. A VBT
 * without child devices names no output, so it denies no panel. */
static bool cdv_lvds_present(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int i;

	if (REG_READ(LVDS) & LVDS_PORT_EN)
		return true;
	if (!dev_priv->lvds_enabled_in_vbt)
		return false;
	for (i = 0; i < dev_priv->child_dev_num; i++) {
		const struct child_device_config *child = dev_priv->child_dev + i;

		if ((child->device_type == DEVICE_TYPE_INT_LFP ||
		     child->device_type == DEVICE_TYPE_LFP) &&
		    (child->addin_offset || dev_priv->opregion.vbt))
			return true;
	}
	return !dev_priv->child_dev_num;
}

static int cdv_output_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	bool panel = cdv_lvds_present(dev);

	drm_info(dev, "%s: LVDS 0x%08x, VBT's LVDS %s, %d VBT devices\n",
		 panel ? "panel" : "no panel", REG_READ(LVDS),
		 dev_priv->lvds_enabled_in_vbt ? "on" : "off or unknown", dev_priv->child_dev_num);
	if (REG_READ(LVDS) & LVDS_PORT_EN)
		cdv_lit_panel_report(dev);
	dev_priv->cdv_panel = panel;
	drm_info(dev, "System sleep off: not supported on Cedar Trail yet\n");
	cdv_clock_gates_open(dev);
	cdv_firmware_off(dev);

	cdv_intel_crt_init(dev);
	if (panel)
		psb_intel_lvds_init(dev, &dev_priv->mode_dev);

	/* These bits indicate HDMI not SDVO on CDV */
	if (REG_READ(SDVOB) & SDVO_DETECTED)
		cdv_hdmi_init(dev, SDVOB);
	if (REG_READ(SDVOC) & SDVO_DETECTED)
		cdv_hdmi_init(dev, SDVOC);
	return 0;
}

static int cdv_output_get_modes(struct drm_connector *connector)
{
	int ret;

	if (gma_display_get(connector->dev))
		return 0;
	ret = psb_intel_ddc_get_modes(connector, connector->ddc);
	gma_display_put(connector->dev);
	return ret;
}

static const struct drm_connector_helper_funcs cdv_output_connector_helper_funcs = {
	.get_modes = cdv_output_get_modes,
	.best_encoder = gma_best_encoder,
};

/* PRIV is the encoder's dev_priv. NULL, with nothing left behind, on a failure. */
struct gma_encoder *cdv_output_create(struct drm_device *dev, const struct cdv_output *output,
				      void *priv)
{
	struct gma_connector *connector = kzalloc_obj(struct gma_connector);
	struct gma_encoder *encoder = kzalloc_obj(struct gma_encoder);
	struct gma_i2c_chan *ddc = NULL;

	if (!connector || !encoder)
		goto err_free;
	ddc = gma_i2c_create(dev, output->ddc_reg, output->ddc_name);
	if (!ddc)
		goto err_free;
	if (drm_connector_init_with_ddc(dev, &connector->base, output->connector_funcs,
					output->connector_type, &ddc->base))
		goto err_free;
	if (drm_encoder_init(dev, &encoder->base, &gma_encoder_funcs, output->encoder_type, NULL)) {
		drm_connector_cleanup(&connector->base);
		goto err_free;
	}
	encoder->type = output->type;
	encoder->dev_priv = priv;
	gma_connector_attach_encoder(connector, encoder);
	drm_encoder_helper_add(&encoder->base, output->encoder_helper_funcs);
	drm_connector_helper_add(&connector->base, &cdv_output_connector_helper_funcs);
	connector->base.polled = DRM_CONNECTOR_POLL_HPD;
	return encoder;

err_free:
	drm_err(dev, "no %s output\n", output->ddc_name);
	gma_i2c_destroy(ddc);
	kfree(connector);
	kfree(encoder);
	return NULL;
}

void cdv_output_destroy(struct drm_connector *connector)
{
	gma_i2c_destroy(to_gma_i2c_chan(connector->ddc));
	drm_connector_cleanup(connector);
	kfree(to_gma_connector(connector));
}

enum drm_mode_status cdv_output_mode_valid(const struct drm_display_mode *mode, int max_clock)
{
	if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
		return MODE_NO_DBLESCAN;
	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		return MODE_NO_INTERLACE;
	if (mode->clock < 20000)
		return MODE_CLOCK_LOW;
	if (mode->clock > max_clock)
		return MODE_CLOCK_HIGH;
	return MODE_OK;
}

/* One output for each pipe: no source shows two ports on one DPLL. */
int cdv_output_atomic_check(struct drm_encoder *encoder, struct drm_crtc_state *crtc_state,
			    struct drm_connector_state *conn_state)
{
	return crtc_state->encoder_mask == drm_encoder_mask(encoder) ? 0 : -EINVAL;
}

/*
 * Cedartrail Backlight Interfaces: the PWM is active high whatever the VBT
 * says. In the combination mode a PCI configuration byte scales the duty.
 */
#define CDV_LBPC	0xF4

static bool cdv_backlight_combination_mode(struct drm_device *dev)
{
	return REG_READ(BLC_PWM_CTL2) & PWM_LEGACY_MODE;
}

static int cdv_get_brightness(struct drm_device *dev)
{
	u32 ctl = REG_READ(BLC_PWM_CTL);
	u32 max = ctl >> 16, duty = ctl & BACKLIGHT_DUTY_CYCLE_MASK;
	u8 lbpc;

	if (cdv_backlight_combination_mode(dev)) {
		pci_read_config_byte(to_pci_dev(dev->dev), CDV_LBPC, &lbpc);
		duty = (duty & ~1) * lbpc;
		max *= 0xff;
	}
	return min(duty * 100 / max, 100U);
}

static void cdv_set_brightness(struct drm_device *dev, int level)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 ctl = REG_READ(BLC_PWM_CTL), max = ctl >> 16, duty = level * max / 100;
	u8 lbpc;

	if (cdv_backlight_combination_mode(dev)) {
		lbpc = level * 0xfe / 100 + 1;
		duty = min(level * max * 0xff / 100 / lbpc, max);
		pci_write_config_byte(to_pci_dev(dev->dev), CDV_LBPC, lbpc);
	}

	/* With the panel off, power on sets this duty (psb_intel_lvds_set_power). */
	mutex_lock(&dev_priv->mode_dev.backlight_lock);
	if (REG_READ(PP_CONTROL) & POWER_TARGET_ON)
		REG_WRITE(BLC_PWM_CTL, (ctl & ~BACKLIGHT_DUTY_CYCLE_MASK) | duty);
	else
		dev_priv->mode_dev.backlight_duty_cycle = duty;
	mutex_unlock(&dev_priv->mode_dev.backlight_lock);
}

static int cdv_backlight_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	/* No PWM period: the firmware keeps the backlight for itself. */
	if (!(REG_READ(BLC_PWM_CTL) >> 16))
		return -ENODEV;
	dev_priv->backlight_level = cdv_get_brightness(dev) ?: PSB_MAX_BRIGHTNESS;
	cdv_set_brightness(dev, dev_priv->backlight_level);
	return 0;
}

/*
 *	Provide the Cedarview specific chip logic and low level methods
 *	for power management
 */

static u32 cdv_msg_read(struct drm_device *dev, u32 port, u32 offset)
{
	struct pci_dev *root =
		pci_get_domain_bus_and_slot(pci_domain_nr(to_pci_dev(dev->dev)->bus), 0, 0);
	u32 value = 0;

	pci_write_config_dword(root, 0xD0, 0x10 << 24 | port << 16 | offset << 8);
	pci_read_config_dword(root, 0xD4, &value);
	pci_dev_put(root);
	return value;
}

static void cdv_msg_write(struct drm_device *dev, u32 port, u32 offset, u32 value)
{
	struct pci_dev *root =
		pci_get_domain_bus_and_slot(pci_domain_nr(to_pci_dev(dev->dev)->bus), 0, 0);

	pci_write_config_dword(root, 0xD4, value);
	pci_write_config_dword(root, 0xD0, 0x11 << 24 | port << 16 | offset << 8 | 0xF0);
	pci_dev_put(root);
}

#define PSB_PWRGT_GFX_ON	0x02

/* The graphics island, on before any SGX register is read. Its port stays out
 * of apm_base: nothing cuts this island (psb_sgx_has_island). Without the
 * port's enable bit no request can reach the islands, so they are on, as at
 * reset. */
static int cdv_gfx_island_on(struct drm_device *dev)
{
	u32 base = cdv_msg_read(dev, PSB_PUNIT_PORT, PSB_APMBA), sts = U32_MAX;
	u16 port = base;

	if (!(base & PSB_IO_BASE_EN))
		return 0;
	if (port && port != U16_MAX) {
		outl((inl(port + PSB_APM_CMD) & ~PSB_PWRGT_GFX_MASK) | PSB_PWRGT_GFX_ON,
		     port + PSB_APM_CMD);
		if (!read_poll_timeout(inl, sts, !(sts & PSB_PWRGT_GFX_MASK), 10, 100000, false,
				       port + PSB_APM_STS))
			return 0;
	}
	drm_err(dev, "graphics island did not power on (port 0x%04x, status 0x%08x)\n", port, sts);
	return POULSBACK_ERRSITE(-EIO);
}

/* The decoder's island is not switched here. Without the port's enable bit no request can
 * reach it, so it is on, as at reset. Behind an open port it may be off, where an access
 * can hang the bus: the decoder is refused before its first one. */
static int cdv_msvdx_power(struct drm_device *dev, bool on)
{
	u32 base = on ? cdv_msg_read(dev, PSB_PUNIT_PORT, PSB_APMBA) : 0;

	if (!(base & PSB_IO_BASE_EN))
		return 0;
	drm_info_once(dev, "MSVDX refused: its power port is open (0x%08x)\n", base);
	return POULSBACK_REFUSE(-ENODEV);
}

static void cdv_errata(struct drm_device *dev)
{
	/* Disable bonus launch.
	 *	CPU and GPU competes for memory and display misses updates and
	 *	flickers. Worst with dual core, dual displays.
	 *
	 *	Fixes were done to Win 7 gfx driver to disable a feature called
	 *	Bonus Launch to work around the issue, by degrading
	 *	performance.
	 */
	cdv_msg_write(dev, 3, 0x30, 0x08027108);
}

static void cdv_hotplug_work_func(struct work_struct *work)
{
	struct drm_psb_private *dev_priv =
		container_of(work, struct drm_psb_private, hotplug_work);

	drm_helper_hpd_irq_event(&dev_priv->dev);
}

/* In the interrupt handler: the outputs are read in the work. */
static int cdv_hotplug_event(struct drm_device *dev)
{
	schedule_work(&to_drm_psb_private(dev)->hotplug_work);
	REG_WRITE(PORT_HOTPLUG_STAT, REG_READ(PORT_HOTPLUG_STAT));
	return 1;
}

/* A monitor that came or went during a sleep raised no interrupt. */
static void cdv_sleep_probe(struct drm_device *dev)
{
	schedule_work(&to_drm_psb_private(dev)->hotplug_work);
}

static void cdv_hotplug_enable(struct drm_device *dev, bool on)
{
	if (on) {
		REG_WRITE(PORT_HOTPLUG_EN, REG_READ(PORT_HOTPLUG_EN) | HDMIB_HOTPLUG_INT_EN |
			  HDMIC_HOTPLUG_INT_EN | HDMID_HOTPLUG_INT_EN | CRT_HOTPLUG_INT_EN);
	} else {
		REG_WRITE(PORT_HOTPLUG_EN, 0);
		REG_WRITE(PORT_HOTPLUG_STAT, REG_READ(PORT_HOTPLUG_STAT));
	}
}

static void cdv_hotplug_flush(struct drm_device *dev)
{
	flush_work(&to_drm_psb_private(dev)->hotplug_work);
}

/* Cedarview */
static const struct psb_offset cdv_regmap[2] = {
	{
		.fp0 = FPA0,
		.fp1 = FPA1,
		.cntr = DSPACNTR,
		.conf = PIPEACONF,
		.src = PIPEASRC,
		.dpll = DPLL_A,
		.dpll_md = DPLL_A_MD,
		.htotal = HTOTAL_A,
		.hblank = HBLANK_A,
		.hsync = HSYNC_A,
		.vtotal = VTOTAL_A,
		.vblank = VBLANK_A,
		.vsync = VSYNC_A,
		.stride = DSPASTRIDE,
		.size = DSPASIZE,
		.pos = DSPAPOS,
		.base = DSPASURF,
		.surf = DSPASURF,
		.status = PIPEASTAT,
		.linoff = DSPALINOFF,
		.palette = PALETTE_A,
	},
	{
		.fp0 = FPB0,
		.fp1 = FPB1,
		.cntr = DSPBCNTR,
		.conf = PIPEBCONF,
		.src = PIPEBSRC,
		.dpll = DPLL_B,
		.dpll_md = DPLL_B_MD,
		.htotal = HTOTAL_B,
		.hblank = HBLANK_B,
		.hsync = HSYNC_B,
		.vtotal = VTOTAL_B,
		.vblank = VBLANK_B,
		.vsync = VSYNC_B,
		.stride = DSPBSTRIDE,
		.size = DSPBSIZE,
		.pos = DSPBPOS,
		.base = DSPBSURF,
		.surf = DSPBSURF,
		.status = PIPEBSTAT,
		.linoff = DSPBLINOFF,
		.palette = PALETTE_B,
	}
};

/* The firmware lights a DisplayPort or eDP port and no output with a path here:
 * a takeover would leave the machine dark. */
static bool cdv_only_dp_lit(struct drm_device *dev)
{
	return (REG_READ(DP_B) | REG_READ(DP_C)) & DP_PORT_EN &&
	       !(REG_READ(ADPA) & ADPA_DAC_ENABLE) && !(REG_READ(LVDS) & LVDS_PORT_EN) &&
	       !((REG_READ(SDVOB) | REG_READ(SDVOC)) & HDMIB_PORT_EN);
}

static int cdv_chip_setup(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int ret;

	if (cdv_only_dp_lit(dev)) {
		drm_err(dev, "only DisplayPort or eDP is lit, which this driver cannot drive: the firmware's console stays\n");
		return POULSBACK_ERRSITE(-ENODEV);
	}
	ret = cdv_gfx_island_on(dev);
	if (ret)
		return ret;
	INIT_WORK(&dev_priv->hotplug_work, cdv_hotplug_work_func);
	dev_priv->use_msi = true;
	dev_priv->regmap = cdv_regmap;
	psb_intel_opregion_init(dev);
	psb_intel_init_bios(dev);
	if (dev_priv->lvds_bl)
		dev_priv->lvds_bl->pol = 0; /* active high, for psb_intel_lvds_set_power */
	cdv_hotplug_enable(dev, false);
	return 0;
}

/* The graphics island is on since the chip's setup. */
static void cdv_init_pm(struct drm_device *dev)
{
	poulsback_sgx_clocks(dev, false);
}

/* No island is cut. On writes the core's clock words before its reset: the engine's
 * power-down set them to 0. A recovery of the engine takes this step too. */
static int cdv_sgx_power(struct drm_device *dev, bool on)
{
	if (on)
		cdv_init_pm(dev);
	return 0;
}

/* What follows saves and restores the chip, but no board has slept with it: only its freeze and
 * resume with the machine awake have run. */
static bool cdv_sleep_supported(struct drm_device *dev)
{
	return false;
}

static int cdv_sleep_window(struct drm_device *dev, bool resume, u32 *aperture, u32 *window,
			    bool *unknown)
{
	*aperture = *window = 0;
	return gmch_sleep_config(dev, resume, unknown);
}

/* What the display loses in a sleep and no mode set writes whole, in the order of
 * the way back: the clock gates, the FIFO, the VGA port, the panel with its light
 * and, last, its delays. The panel's power control follows them. */
static const u32 cdv_sleep_regs[] = {
	DSPCLK_GATE_D, RAMCLK_GATE_D, DSPFW1, DSPFW2, DSPFW3, CDV_DSPFW4, CDV_DSPFW5, CDV_DSPFW6,
	DSPARB, ADPA, BLC_PWM_CTL2, LVDS, PFIT_CONTROL, PFIT_PGM_RATIOS, BLC_PWM_CTL, LVDSPP_ON,
	LVDSPP_OFF, PP_DIVISOR,
};

static int cdv_save_regs(struct drm_device *dev)
{
	struct cdv_state *save = &to_drm_psb_private(dev)->regs.cdv;
	unsigned int i;

	BUILD_BUG_ON(ARRAY_SIZE(cdv_sleep_regs) != ARRAY_SIZE(save->regs));
	for (i = 0; i < ARRAY_SIZE(cdv_sleep_regs); i++)
		save->regs[i] = REG_READ(cdv_sleep_regs[i]);
	save->pp_control = REG_READ(PP_CONTROL) & ~POWER_TARGET_ON;
	pci_read_config_byte(to_pci_dev(dev->dev), CDV_LBPC, &save->lbpc);
	return REG_READ(PP_STATUS) == U32_MAX ? POULSBACK_ERRSITE(-EIO) : 0;
}

/* Both PLLs keep their sync lock, also that of a pipe that no mode set starts. */
static void cdv_pll_sync(struct drm_device *dev)
{
	static const u32 plls[] = { DPLL_A, DPLL_B };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(plls); i++) {
		u32 val = REG_READ(plls[i]);

		if (!(val & DPLL_SYNCLOCK_ENABLE))
			REG_WRITE(plls[i], val | DPLL_SYNCLOCK_ENABLE);
	}
	REG_READ(DPLL_B);
	usleep_range(500, 1000);
}

/* Whether a panel's delays are back: power that comes or goes at a wrong time can harm
 * it. They are the last words of cdv_sleep_regs. */
static int cdv_delays_back(struct drm_device *dev)
{
	static const u32 fields[] = {
		PANEL_POWER_UP_DELAY_MASK | PANEL_LIGHT_ON_DELAY_MASK,
		PANEL_POWER_DOWN_DELAY_MASK | PANEL_LIGHT_OFF_DELAY_MASK,
		PP_REFERENCE_DIVIDER_MASK | PANEL_POWER_CYCLE_DELAY_MASK,
	};
	const unsigned int first = ARRAY_SIZE(cdv_sleep_regs) - ARRAY_SIZE(fields);
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned int i;

	for (i = 0; dev_priv->cdv_panel && i < ARRAY_SIZE(fields); i++) {
		u32 saved = dev_priv->regs.cdv.regs[first + i];
		u32 val = REG_READ(cdv_sleep_regs[first + i]);

		if ((val ^ saved) & fields[i]) {
			drm_err(dev, "Panel delay 0x%05x reads 0x%08x after the sleep, not 0x%08x\n",
				cdv_sleep_regs[first + i], val, saved);
			return POULSBACK_ERRSITE(-EIO);
		}
	}
	return 0;
}

/* A panel that is on, or still on its way off, ignores a write of its delays. The stop
 * of the pipes leaves it alone when none was lit. With the power gone the delay between
 * two power cycles may still run: the log tells (PP_CYCLE_DELAY_ACTIVE). */
static int cdv_panel_off(struct drm_device *dev)
{
	u32 control = REG_READ(PP_CONTROL);
	int ret;

	if (control & POWER_TARGET_ON)
		REG_WRITE(PP_CONTROL, control & ~POWER_TARGET_ON);
	ret = psb_intel_lvds_wait_power(dev, false);
	if (!ret)
		drm_info(dev, "Panel power status 0x%08x before its delays return\n",
			 REG_READ(PP_STATUS));
	return ret;
}

/* The pipes are off, and their mode sets follow (sleep_pipes_off). The panel goes off
 * here first. */
static int cdv_restore_regs(struct drm_device *dev)
{
	const struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	const struct cdv_state *save = &dev_priv->regs.cdv;
	unsigned int i;
	int ret = dev_priv->cdv_panel ? cdv_panel_off(dev) : 0;

	if (ret)
		return ret;
	cdv_pll_sync(dev);
	pci_write_config_byte(to_pci_dev(dev->dev), CDV_LBPC, save->lbpc);
	for (i = 0; i < ARRAY_SIZE(cdv_sleep_regs); i++)
		REG_WRITE(cdv_sleep_regs[i], save->regs[i]);
	REG_WRITE(PP_CONTROL, save->pp_control);
	cdv_errata(dev);
	return cdv_delays_back(dev);
}

/* A pipe that a hotplug lit again after the sleep turned it off stops here. The
 * loader of a hibernation image goes on without: the image's kernel tries again. */
static int cdv_power_down(struct drm_device *dev)
{
	int ret = psb_sleep_blank(dev);

	return gma_loading_image() ? 0 : ret;
}

/* The firmware's self-refresh and VGA plane go off while its pipe still runs and its
 * page table is in place. */
static int cdv_power_up(struct drm_device *dev)
{
	int ret = cdv_gfx_island_on(dev);

	if (ret)
		return ret;
	cdv_clock_gates_open(dev);
	cdv_firmware_off(dev);
	return 0;
}

/* After the interrupt's end: an event that came past cdv_hotplug_flush. */
static void cdv_chip_teardown(struct drm_device *dev)
{
	cancel_work_sync(&to_drm_psb_private(dev)->hotplug_work);
}

/* No rotate_mask: nothing shows how Cedarview turns a plane. */
const struct psb_ops cdv_chip_ops = {
	.name = "GMA3600/3650",
	.pipes = 2,
	.hdmi_mask = (1 << 0),
	.lvds_mask = (1 << 1),
	.sdvo_mask = (1 << 0),
	.vblank_irq = { _PSB_VSYNC_PIPEA_FLAG, _PSB_VSYNC_PIPEB_FLAG },
	.max_vblank_count = 0xffff,
	.scan_lines = true,
	.plane_surf = true,
	.pfit_mode = true,
	.center_timings = true,
	/* The enable bit reads 0. */
	.pgetbl_mask = (u32)PAGE_MASK,
	.dspfw4 = CDV_DSPFW4,
	.overlay = POULSBACK_OVERLAY_CEDARVIEW,
	.sgx_offset = MRST_SGX_OFFSET,
	.mmio_size = SZ_1M,
	.gpu = &poulsback_sgx545,
	.msvdx = &poulsback_msvdx_cedarview,
	.chip_setup = cdv_chip_setup,
	.chip_teardown = cdv_chip_teardown,
	.errata = cdv_errata,
	.init_pm = cdv_init_pm,
	.sgx_power = cdv_sgx_power,
	.msvdx_power = cdv_msvdx_power,
	.sleep_supported = cdv_sleep_supported,
	.sleep_window = cdv_sleep_window,
	.sleep_no_gtt_bars = true,
	.sleep_blank = psb_sleep_blank,
	.sleep_pipes_off = true,
	.sleep_gtt_wake = gmch_sleep_gtt_wake,
	.sleep_probe = cdv_sleep_probe,
	.save_regs = cdv_save_regs,
	.restore_regs = cdv_restore_regs,
	.power_down = cdv_power_down,
	.power_up = cdv_power_up,

	.crtc_helper = &cdv_intel_helper_funcs,
	.clock_funcs = &cdv_clock_funcs,

	.output_init = cdv_output_init,
	.hotplug = cdv_hotplug_event,
	.hotplug_enable = cdv_hotplug_enable,
	.hotplug_flush = cdv_hotplug_flush,

	.backlight_init = cdv_backlight_init,
	.backlight_set = cdv_set_brightness,
	.backlight_name = "psb-bl",

	.update_wm = cdv_update_wm,
	.lit_panel_mode = cdv_lit_panel_mode,
};
