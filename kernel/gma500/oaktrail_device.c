// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2011, Intel Corporation.
 * All Rights Reserved.
 *
 **************************************************************************/

#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/module.h>

#include <drm/drm.h>
#include <drm/drm_print.h>

#include "intel_bios.h"
#include "mid_bios.h"
#include "poulsback_errsite.h"
#include "poulsback_hdmi.h"
#include "poulsback_gpu.h"
#include "poulsback_msvdx_platform.h"
#include "poulsback_sleep.h"
#include "psb_drv.h"
#include "psb_intel_reg.h"
#include "psb_reg.h"

static int oaktrail_output_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	if (dev_priv->iLVDS_enable)
		oaktrail_lvds_init(dev, &dev_priv->mode_dev);
	else
		dev_err(dev->dev, "DSI is not supported\n");
	poulsback_hdmi_output_init(dev);

	psb_intel_sdvo_init(dev, SDVOB);

	return 0;
}

/*
 *	Provide the low level interfaces for the Moorestown backlight
 */

#define MRST_BLC_MAX_PWM_REG_FREQ	    0xFFFF
#define BLC_PWM_PRECISION_FACTOR 100	/* 10000000 */
#define BLC_PWM_FREQ_CALC_CONSTANT 32
#define MHz 1000000
#define BLC_ADJUSTMENT_MAX 100

static void oaktrail_set_brightness(struct drm_device *dev, int level)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 blc_pwm_ctl;
	u32 max_pwm_blc;

	if (gma_power_begin(dev, 0)) {
		/* Calculate and set the brightness value */
		max_pwm_blc = REG_READ(BLC_PWM_CTL) >> 16;
		blc_pwm_ctl = level * max_pwm_blc / 100;

		/* Adjust the backlight level with the percent in
		 * dev_priv->blc_adj1;
		 */
		blc_pwm_ctl = blc_pwm_ctl * dev_priv->blc_adj1;
		blc_pwm_ctl = blc_pwm_ctl / 100;

		/* Adjust the backlight level with the percent in
		 * dev_priv->blc_adj2;
		 */
		blc_pwm_ctl = blc_pwm_ctl * dev_priv->blc_adj2;
		blc_pwm_ctl = blc_pwm_ctl / 100;

		/* force PWM bit on */
		REG_WRITE(BLC_PWM_CTL2, (0x80000000 | REG_READ(BLC_PWM_CTL2)));
		REG_WRITE(BLC_PWM_CTL, (max_pwm_blc << 16) | blc_pwm_ctl);
		gma_power_end(dev);
	}
}

static int oaktrail_backlight_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long core_clock;
	u16 bl_max_freq;
	uint32_t value;
	uint32_t blc_pwm_precision_factor;

	dev_priv->blc_adj1 = BLC_ADJUSTMENT_MAX;
	dev_priv->blc_adj2 = BLC_ADJUSTMENT_MAX;
	bl_max_freq = 256;
	/* this needs to be set elsewhere */
	blc_pwm_precision_factor = BLC_PWM_PRECISION_FACTOR;

	core_clock = dev_priv->core_freq;

	value = (core_clock * MHz) / BLC_PWM_FREQ_CALC_CONSTANT;
	value *= blc_pwm_precision_factor;
	value /= bl_max_freq;
	value /= blc_pwm_precision_factor;

	if (value > (unsigned long long)MRST_BLC_MAX_PWM_REG_FREQ)
			return -ERANGE;

	if (gma_power_begin(dev, false)) {
		REG_WRITE(BLC_PWM_CTL2, (0x80000000 | REG_READ(BLC_PWM_CTL2)));
		REG_WRITE(BLC_PWM_CTL, value | (value << 16));
		gma_power_end(dev);
	}

	oaktrail_set_brightness(dev, PSB_MAX_BRIGHTNESS);
	return 0;
}

/*
 *	Provide the Moorestown specific chip logic and low level methods
 *	for power management
 */

/**
 *	oaktrail_save_display_registers	-	save registers lost on suspend
 *	@dev: our DRM device
 *
 *	Save the state we need in order to be able to restore the interface
 *	upon resume from suspend
 */
static int oaktrail_save_display_registers(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct psb_save_area *regs = &dev_priv->regs;
	struct psb_pipe *p = &regs->pipe[0];
	u32 pipe_b = PSB_RVDC32(PIPEBCONF);
	int i;

	/* Capture only: the shutdown follows in power_down, after IRQ quiesce.
	 * This path restores pipe A with its LVDS panel; pipe B is off. */
	if (pipe_b == U32_MAX)
		return POULSBACK_ERRSITE(-EIO);
	/* A hotplug may light it again after gma_quiesce_display turned it off. */
	if ((pipe_b & PIPEBCONF_ENABLE) && gma_loading_image()) {
		poulsback_hdmi_pipe_stop(dev);
		pipe_b = PSB_RVDC32(PIPEBCONF);
	}
	if (pipe_b & PIPEBCONF_ENABLE)
		return -EOPNOTSUPP;

	/* Display arbitration control + watermarks */
	regs->psb.saveDSPARB = PSB_RVDC32(DSPARB);
	regs->psb.saveDSPFW1 = PSB_RVDC32(DSPFW1);
	regs->psb.saveDSPFW2 = PSB_RVDC32(DSPFW2);
	regs->psb.saveDSPFW3 = PSB_RVDC32(DSPFW3);
	regs->psb.saveDSPFW4 = PSB_RVDC32(DSPFW4);
	regs->psb.saveDSPFW5 = PSB_RVDC32(DSPFW5);
	regs->psb.saveDSPFW6 = PSB_RVDC32(DSPFW6);
	regs->psb.saveCHICKENBIT = PSB_RVDC32(DSPCHICKENBIT);

	/* Pipe & plane A info */
	p->conf = PSB_RVDC32(PIPEACONF);
	p->src = PSB_RVDC32(PIPEASRC);
	p->fp0 = PSB_RVDC32(MRST_FPA0);
	p->fp1 = PSB_RVDC32(MRST_FPA1);
	p->dpll = PSB_RVDC32(MRST_DPLL_A);
	p->htotal = PSB_RVDC32(HTOTAL_A);
	p->hblank = PSB_RVDC32(HBLANK_A);
	p->hsync = PSB_RVDC32(HSYNC_A);
	p->vtotal = PSB_RVDC32(VTOTAL_A);
	p->vblank = PSB_RVDC32(VBLANK_A);
	p->vsync = PSB_RVDC32(VSYNC_A);
	regs->psb.saveBCLRPAT_A = PSB_RVDC32(BCLRPAT_A);
	p->cntr = PSB_RVDC32(DSPACNTR);
	p->stride = PSB_RVDC32(DSPASTRIDE);
	p->surf = PSB_RVDC32(DSPASURF);
	p->linoff = PSB_RVDC32(DSPALINOFF);
	p->tileoff = PSB_RVDC32(DSPATILEOFF);

	/* Save cursor regs */
	regs->psb.saveDSPACURSOR_CTRL = PSB_RVDC32(CURACNTR);
	regs->psb.saveDSPACURSOR_BASE = PSB_RVDC32(CURABASE);
	regs->psb.saveDSPACURSOR_POS = PSB_RVDC32(CURAPOS);

	/* Save palette (gamma) */
	for (i = 0; i < 256; i++)
		p->palette[i] = PSB_RVDC32(PALETTE_A + (i << 2));

	/* Save performance state */
	regs->psb.savePERF_MODE = PSB_RVDC32(MRST_PERF_MODE);

	/* LVDS state */
	regs->psb.savePP_CONTROL = PSB_RVDC32(PP_CONTROL);
	regs->psb.savePFIT_PGM_RATIOS = PSB_RVDC32(PFIT_PGM_RATIOS);
	regs->psb.savePFIT_AUTO_RATIOS = PSB_RVDC32(PFIT_AUTO_RATIOS);
	regs->saveBLC_PWM_CTL = PSB_RVDC32(BLC_PWM_CTL);
	regs->saveBLC_PWM_CTL2 = PSB_RVDC32(BLC_PWM_CTL2);
	regs->psb.saveLVDS = PSB_RVDC32(LVDS);
	regs->psb.savePFIT_CONTROL = PSB_RVDC32(PFIT_CONTROL);
	regs->psb.savePP_ON_DELAYS = PSB_RVDC32(LVDSPP_ON);
	regs->psb.savePP_OFF_DELAYS = PSB_RVDC32(LVDSPP_OFF);
	regs->psb.savePP_DIVISOR = PSB_RVDC32(PP_CYCLE);

	if (p->conf == U32_MAX || p->cntr == U32_MAX || p->dpll == U32_MAX ||
	    p->surf == U32_MAX || regs->psb.savePP_CONTROL == U32_MAX)
		return POULSBACK_ERRSITE(-EIO);
	return 0;
}

/**
 *	oaktrail_restore_display_registers	-	restore lost register state
 *	@dev: our DRM device
 *
 *	Restore register state that was lost during suspend and resume.
 */
static int oaktrail_restore_display_registers(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct psb_save_area *regs = &dev_priv->regs;
	struct psb_pipe *p = &regs->pipe[0];
	bool panel_on = regs->psb.savePP_CONTROL & POWER_TARGET_ON;
	int i, ret;

	/* Display arbitration + watermarks */
	PSB_WVDC32(regs->psb.saveDSPARB, DSPARB);
	PSB_WVDC32(regs->psb.saveDSPFW1, DSPFW1);
	PSB_WVDC32(regs->psb.saveDSPFW2, DSPFW2);
	PSB_WVDC32(regs->psb.saveDSPFW3, DSPFW3);
	PSB_WVDC32(regs->psb.saveDSPFW4, DSPFW4);
	PSB_WVDC32(regs->psb.saveDSPFW5, DSPFW5);
	PSB_WVDC32(regs->psb.saveDSPFW6, DSPFW6);
	PSB_WVDC32(regs->psb.saveCHICKENBIT, DSPCHICKENBIT);

	/* Make sure VGA plane is off. it initializes to on after reset!*/
	PSB_WVDC32(0x80000000, VGACNTRL);

	/* Pipe A drives only the LVDS panel here: without one it stays off, as
	 * oaktrail_sleep_blank left it, and pipe B takes its full mode set. */
	if (!dev_priv->iLVDS_enable) {
		PSB_WVDC32(regs->psb.savePERF_MODE, MRST_PERF_MODE);
		return 0;
	}

	/* set the plls */
	PSB_WVDC32(p->fp0, MRST_FPA0);
	PSB_WVDC32(p->fp1, MRST_FPA1);

	/* Actually enable it */
	PSB_WVDC32(p->dpll, MRST_DPLL_A);
	udelay(150);

	/* Restore mode */
	PSB_WVDC32(p->htotal, HTOTAL_A);
	PSB_WVDC32(p->hblank, HBLANK_A);
	PSB_WVDC32(p->hsync, HSYNC_A);
	PSB_WVDC32(p->vtotal, VTOTAL_A);
	PSB_WVDC32(p->vblank, VBLANK_A);
	PSB_WVDC32(p->vsync, VSYNC_A);
	PSB_WVDC32(p->src, PIPEASRC);
	PSB_WVDC32(regs->psb.saveBCLRPAT_A, BCLRPAT_A);

	/* Restore performance mode*/
	PSB_WVDC32(regs->psb.savePERF_MODE, MRST_PERF_MODE);

	/* Enable the pipe*/
	PSB_WVDC32(p->conf, PIPEACONF);

	/* Set up the plane*/
	PSB_WVDC32(p->linoff, DSPALINOFF);
	PSB_WVDC32(p->stride, DSPASTRIDE);
	PSB_WVDC32(p->tileoff, DSPATILEOFF);

	/* Enable the plane */
	PSB_WVDC32(p->cntr, DSPACNTR);
	PSB_WVDC32(p->surf, DSPASURF);

	/* Enable Cursor A */
	PSB_WVDC32(regs->psb.saveDSPACURSOR_CTRL, CURACNTR);
	PSB_WVDC32(regs->psb.saveDSPACURSOR_POS, CURAPOS);
	PSB_WVDC32(regs->psb.saveDSPACURSOR_BASE, CURABASE);

	/* Restore palette (gamma) */
	for (i = 0; i < 256; i++)
		PSB_WVDC32(p->palette[i], PALETTE_A + (i << 2));

	PSB_WVDC32(regs->saveBLC_PWM_CTL2, BLC_PWM_CTL2);
	PSB_WVDC32(regs->psb.saveLVDS, LVDS);
	PSB_WVDC32(regs->psb.savePFIT_CONTROL, PFIT_CONTROL);
	PSB_WVDC32(regs->psb.savePFIT_PGM_RATIOS, PFIT_PGM_RATIOS);
	PSB_WVDC32(regs->psb.savePFIT_AUTO_RATIOS, PFIT_AUTO_RATIOS);
	PSB_WVDC32(regs->saveBLC_PWM_CTL, BLC_PWM_CTL);
	PSB_WVDC32(regs->psb.savePP_ON_DELAYS, LVDSPP_ON);
	PSB_WVDC32(regs->psb.savePP_OFF_DELAYS, LVDSPP_OFF);
	PSB_WVDC32(regs->psb.savePP_DIVISOR, PP_CYCLE);
	PSB_WVDC32(regs->psb.savePP_CONTROL, PP_CONTROL);

	ret = oaktrail_wait_panel(dev, panel_on);
	if (ret)
		return ret;
	dev_priv->is_lvds_on = panel_on;
	if (panel_on)
		gma_acpi_backlight_power(dev, true);
	return 0;
}

/* System sleep only (gma500 has no runtime PM): stop scanout, then the display
 * island. */
static int oaktrail_power_down(struct drm_device *dev)
{
	int ret;

	if (!to_drm_psb_private(dev)->ospm_base)
		return POULSBACK_ERRSITE(-ENODEV);
	ret = oaktrail_sleep_blank(dev);
	if (ret)
		return ret;
	ret = oaktrail_display_island(dev, false);
	if (!ret)
		oaktrail_sleep_islands_note(dev);
	return ret;
}

static int oaktrail_power_up(struct drm_device *dev)
{
	return oaktrail_display_island(dev, true);
}

/* Oaktrail */
const struct psb_offset oaktrail_regmap[2] = {
	{
		.fp0 = MRST_FPA0,
		.fp1 = MRST_FPA1,
		.cntr = DSPACNTR,
		.conf = PIPEACONF,
		.src = PIPEASRC,
		.dpll = MRST_DPLL_A,
		.htotal = HTOTAL_A,
		.hblank = HBLANK_A,
		.hsync = HSYNC_A,
		.vtotal = VTOTAL_A,
		.vblank = VBLANK_A,
		.vsync = VSYNC_A,
		.stride = DSPASTRIDE,
		.size = DSPASIZE,
		.pos = DSPAPOS,
		.surf = DSPASURF,
		.base = MRST_DSPABASE,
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
		.htotal = HTOTAL_B,
		.hblank = HBLANK_B,
		.hsync = HSYNC_B,
		.vtotal = VTOTAL_B,
		.vblank = VBLANK_B,
		.vsync = VSYNC_B,
		.stride = DSPBSTRIDE,
		.size = DSPBSIZE,
		.pos = DSPBPOS,
		.surf = DSPBSURF,
		.base = MRST_DSPBBASE,
		.status = PIPEBSTAT,
		.linoff = DSPBLINOFF,
		.palette = PALETTE_B,
	},
};

/* The second display function AUX, whose reference this takes over (NULL: the
 * display's own registers serve). GMBUS and the SDVO writes take its registers.
 * And the LPC's GPIO ports. psb_driver_unload releases both. */
int oaktrail_aux_setup(struct drm_device *dev, struct pci_dev *aux)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int domain = pci_domain_nr(to_pci_dev(dev->dev)->bus);

	dev_priv->aux_pdev = aux;
	if (aux) {
		dev_priv->aux_reg = ioremap(pci_resource_start(aux, PSB_AUX_RESOURCE),
					    pci_resource_len(aux, PSB_AUX_RESOURCE));
		if (!dev_priv->aux_reg)
			return POULSBACK_ERRSITE(-ENOMEM);
		DRM_DEBUG_KMS("Found aux vdc");
	} else {
		dev_priv->aux_reg = dev_priv->vdc_reg;
		DRM_DEBUG_KMS("Couldn't find aux pci device");
	}
	dev_priv->gmbus_reg = dev_priv->aux_reg;

	dev_priv->lpc_pdev = pci_get_domain_bus_and_slot(domain, 0, PCI_DEVFN(31, 0));
	if (!dev_priv->lpc_pdev)
		return 0;
	pci_read_config_word(dev_priv->lpc_pdev, PSB_LPC_GBA, &dev_priv->lpc_gpio_base);
	pci_write_config_dword(dev_priv->lpc_pdev, PSB_LPC_GBA,
			       (u32)dev_priv->lpc_gpio_base | (1L << 31));
	pci_read_config_word(dev_priv->lpc_pdev, PSB_LPC_GBA, &dev_priv->lpc_gpio_base);
	dev_priv->lpc_gpio_base &= 0xffc0;
	if (dev_priv->lpc_gpio_base) {
		DRM_DEBUG_KMS("Found LPC GPIO at 0x%04x\n", dev_priv->lpc_gpio_base);
	} else {
		pci_dev_put(dev_priv->lpc_pdev);
		dev_priv->lpc_pdev = NULL;
	}
	return 0;
}

static int oaktrail_chip_setup(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int ret;

	dev_priv->use_msi = true;
	dev_priv->regmap = oaktrail_regmap;

	ret = oaktrail_aux_setup(dev, pci_get_domain_bus_and_slot(
					      pci_domain_nr(to_pci_dev(dev->dev)->bus), 0,
					      PCI_DEVFN(3, 0)));
	if (ret)
		return ret;

	ret = mid_chip_setup(dev);
	if (ret < 0)
		return ret;
	if (!dev_priv->has_gct) {
		/* Now pull the BIOS data */
		psb_intel_opregion_init(dev);
		psb_intel_init_bios(dev);
	}
	gma_intel_setup_gmbus(dev);
	/* The HDMI function (8086:080d, HW-GMA600-012); the panel runs without it. */
	ret = poulsback_hdmi_setup(dev);
	if (ret)
		drm_warn(dev, "HDMI function unavailable (%d)\n", ret);
	return 0;
}

/* psb_driver_unload (rmmod, unbind and the PCI shutdown at reboot or power-off)
 * destroys the VBT data, once. The video islands go back on unless the firmware
 * reported both off at load (an unreadable state counts as on); the unload has
 * already woken the graphics island, which is powered up here only if it is off
 * now and was on at load. The firmware's S3 resume hands all islands over on
 * (docs/re/register.md, HW-GMA600-011). */
static void oaktrail_teardown(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	const u32 video = PSB_PWRGT_VID_DEC_MASK | PSB_PWRGT_VID_ENC_MASK;
	u32 load = dev_priv->apm_sts_load == U32_MAX ? 0 : dev_priv->apm_sts_load;
	u16 port = dev_priv->apm_base;

	if (port) {
		u32 before = inl(port + PSB_APM_STS);

		if (before != U32_MAX && (before & PSB_PWRGT_GFX_MASK) && !(load & PSB_PWRGT_GFX_MASK) &&
		    oaktrail_sgx_power(dev, true))
			dev_warn(dev->dev, "graphics island stays off\n");
		if ((load & video) != video && oaktrail_video_islands(dev, 0))
			dev_warn(dev->dev, "video islands stay off\n");
		drm_info(dev, "Oak Trail islands: APM_STS 0x%08x at load, 0x%08x -> 0x%08x at teardown\n",
			 dev_priv->apm_sts_load, before, inl(port + PSB_APM_STS));
	}
	poulsback_hdmi_teardown(dev);
	gma_intel_teardown_gmbus(dev);
}

static void oaktrail_lvds_bl_power(struct drm_device *dev, bool on)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	if (gma_acpi_backlight_power(dev, on))
		return;
	if (!dev_priv->backlight_device)
		return;
	if (on)
		gma_backlight_enable(dev);
	else
		gma_backlight_disable(dev);
}

const struct psb_ops oaktrail_chip_ops = {
	.name = "Oaktrail",
	.pipes = 2,
	.hdmi_mask = (1 << 1),
	.lvds_mask = (1 << 0),
	.sdvo_mask = (1 << 1),
	.cursor_needs_phys = 0,
	/* Pipe B's PIPEBSTAT comes through the pipe event bit 4; the VSYNC bit 5
	 * does not rise with its output on (HW-GMA600-013). */
	.vblank_irq = { _PSB_VSYNC_PIPEA_FLAG, _MDFLD_PIPEB_EVENT_FLAG },
	.max_vblank_count = 0xffffff,
	.plane_surf = true,
	.rotate_mask = (1 << 0),	/* pipe A (HW-GMA600-009) */
	.lvds_center = true,
	.pfit_mode = true,
	.pgetbl_mask = (u32)PAGE_MASK,	/* the enable bit may read 0 (HW-GMA600-008) */
	.overlay = POULSBACK_OVERLAY_OAKTRAIL,
	.sgx_offset = MRST_SGX_OFFSET,
	.mmio_size = SZ_1M,
	.gpu = &poulsback_sgx535,
	.msvdx = &poulsback_msvdx_oaktrail,

	.chip_setup = oaktrail_chip_setup,
	.chip_teardown = oaktrail_teardown,
	.init_pm = oaktrail_init_pm,
	.sgx_power = oaktrail_sgx_power,
	.msvdx_power = oaktrail_msvdx_power,
	.crtc_helper = &oaktrail_helper_funcs,

	.output_init = oaktrail_output_init,
	.hotplug = poulsback_hdmi_hotplug,
	.hotplug_enable = poulsback_hdmi_hotplug_enable,
	.hotplug_flush = poulsback_hdmi_hotplug_flush,

	.backlight_init = oaktrail_backlight_init,
	.backlight_set = oaktrail_set_brightness,
	.backlight_name = "oaktrail-bl",
	.lvds_bl_power = oaktrail_lvds_bl_power,

	.sleep_supported = oaktrail_sleep_admitted,
	.sleep_window = oaktrail_sleep_window,
	.sleep_ports = oaktrail_sleep_ports,
	.sleep_blank = oaktrail_sleep_blank,
	.sleep_gtt_wake = gmch_sleep_gtt_wake,

	.save_regs = oaktrail_save_display_registers,
	.restore_regs = oaktrail_restore_display_registers,
	.save_crtc = gma_crtc_save,
	.restore_crtc = gma_crtc_restore,
	.power_down = oaktrail_power_down,
	.power_up = oaktrail_power_up,
};
