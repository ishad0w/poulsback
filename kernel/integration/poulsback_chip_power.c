// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2011, Intel Corporation.
 * All Rights Reserved.
 *
 **************************************************************************/
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The chips' power steps: Oak Trail's PUnit islands, and the stop of a display
 * left lit across a power cut on either chip. */
#include "poulsback_chip_power.h"

#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/sizes.h>

#include <drm/drm_print.h>

#include "poulsback_errsite.h"
#include "poulsback_hdmi.h"
#include "poulsback_sgx.h"
#include "psb_drv.h"
#include "psb_intel_reg.h"
#include "psb_reg.h"

/* The Q550/C's PUnit island ports (docs/re/register.md, HW-GMA600-006). */
#define Q550_APM_BASE 0x1180
#define Q550_OSPM_BASE 0x1100

/* The panel power sequencer reaches the requested state within its delays;
 * 5 s bounds the stock wait loops (Q550 panel delays are below 1 s). */
int oaktrail_wait_panel(struct drm_device *dev, bool on)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 mask = PP_ON | PP_SEQUENCE_MASK | (on ? PP_CYCLE_DELAY_ACTIVE : 0);
	u32 expected = on ? PP_ON : 0;
	u32 status;
	int ret;

	ret = read_poll_timeout(PSB_RVDC32, status,
				status == U32_MAX || (status & mask) == expected, 1000, 5000000,
				false, PP_STATUS);
	if (status == U32_MAX)
		ret = -EIO;
	if (ret)
		drm_err(dev, "LVDS power %s: PP_STATUS 0x%08x\n", on ? "on" : "off", status);
	return ret ? POULSBACK_ERRSITE(ret) : 0;
}

/* Pipe A's shutdown in order: panel off, plane off and latched, pipe off,
 * then its PLL. It stops scanout before the display island goes down or the
 * firmware's GTT is replaced at resume. Pipe B is off in every sleep this
 * driver entered (save_regs refuses it lit), but a kernel booted before a
 * hibernation image's restore may leave it lit (its console on HDMI): it
 * stops as its DPMS off does. */
int oaktrail_sleep_blank(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 control = PSB_RVDC32(PP_CONTROL);
	u32 status = PSB_RVDC32(PP_STATUS);
	u32 plane = PSB_RVDC32(DSPACNTR);
	u32 pipe = PSB_RVDC32(PIPEACONF);
	u32 pll = PSB_RVDC32(MRST_DPLL_A);
	u32 pipe_b = PSB_RVDC32(PIPEBCONF);
	int ret;

	if (control == U32_MAX || status == U32_MAX || plane == U32_MAX || pipe == U32_MAX ||
	    pll == U32_MAX || pipe_b == U32_MAX)
		return POULSBACK_ERRSITE(-EIO);
	/* The EC backlight goes dark before the panel; without the method the
	 * backlight stays as it is. A board without an LVDS panel has no panel
	 * sequence to run (upstream's iLVDS_enable guard). */
	if (dev_priv->iLVDS_enable) {
		gma_acpi_backlight_power(dev, false);
		if ((control & POWER_TARGET_ON) || (status & PP_ON))
			PSB_WVDC32(control & ~POWER_TARGET_ON, PP_CONTROL);
		ret = oaktrail_wait_panel(dev, false);
		if (ret)
			return ret;
	}
	if ((plane & DISPLAY_PLANE_ENABLE) || (pipe & PIPEACONF_ENABLE) ||
	    (pll & DPLL_VCO_ENABLE)) {
		PSB_WVDC32(0x58000000, DSPACNTR);
		PSB_WVDC32(0, DSPASURF);
		msleep(4);
		PSB_WVDC32(0, PIPEACONF);
		msleep(8);
		PSB_WVDC32(0, MRST_DPLL_A);
		if ((PSB_RVDC32(DSPACNTR) & DISPLAY_PLANE_ENABLE) ||
		    (PSB_RVDC32(PIPEACONF) & PIPEACONF_ENABLE) ||
		    (PSB_RVDC32(MRST_DPLL_A) & DPLL_VCO_ENABLE))
			return POULSBACK_ERRSITE(-EIO);
	}
	if (!(pipe_b & PIPEBCONF_ENABLE))
		return 0;
	drm_info(dev, "Pipe B left lit (PIPEBCONF 0x%08x): stopped\n", pipe_b);
	poulsback_hdmi_pipe_stop(dev);
	return PSB_RVDC32(PIPEBCONF) & PIPEBCONF_ENABLE ? POULSBACK_ERRSITE(-EIO) : 0;
}

/* One PUnit island transition, confirmed in its status port within 100 ms
 * (~40 us on the Q550). WHOLE writes the command port without reading it
 * first (the display island's off request). An all-ones status is unknown, not
 * a state. */
static int oaktrail_set_island(struct drm_device *dev, u16 command, u16 status, u32 mask, bool on,
			       bool whole)
{
	u32 bits = on ? 0 : mask;
	u32 ctl = whole ? 0 : inl(command);
	u32 sts;
	int ret;

	if (ctl == U32_MAX)
		return POULSBACK_ERRSITE(-EIO);
	outl((ctl & ~mask) | bits, command);
	ret = read_poll_timeout(inl, sts, sts == U32_MAX || (sts & mask) == bits, 10, 100000, false,
				status);
	if (sts == U32_MAX)
		ret = -EIO;
	if (ret)
		drm_err(dev, "PUnit 0x%04x power %s: status 0x%08x\n", status, on ? "on" : "off",
			sts);
	return ret ? POULSBACK_ERRSITE(ret) : 0;
}

/* The display island alone, off or on, with no panel or pipe step: the
 * overlay's island cycle stops scanout and waits for the panel before it takes
 * the island lock for this. */
int oaktrail_display_island(struct drm_device *dev, bool on)
{
	u16 port = to_drm_psb_private(dev)->ospm_base;

	if (!port)
		return POULSBACK_ERRSITE(-ENODEV);
	return oaktrail_set_island(dev, port + PSB_PM_SSC, port + PSB_PM_SSS,
				   PSB_PWRGT_DISPLAY_MASK, on, !on);
}

/* The PUnit's island ports, read over the host bridge's message port:
 * APM (graphics and video islands) at PUnit offset 0x7a, OSPM (display) at
 * 0x78, I/O ports in the low 16 bits. Upstream never sets them on this family
 * (HW-GMA600-006). The message port is the Oak Trail (Lincroft) host bridge's,
 * 8086:4110 at any revision (the Q550/C's is rev 04): another root is unknown
 * hardware, and nothing is written to it. At load the bridge is logged for
 * tester reports. */
static int oaktrail_read_power_bases(struct drm_device *dev, bool note, u32 *apm, u32 *ospm)
{
	struct pci_dev *root = pci_get_domain_bus_and_slot(pci_domain_nr(to_pci_dev(dev->dev)->bus),
							   0, PCI_DEVFN(0, 0));
	int ret;

	if (!root)
		return -ENODEV;
	if (note)
		drm_info(dev, "Oak Trail host bridge %04x:%04x rev %02x\n", root->vendor,
			 root->device, root->revision);
	if (root->vendor != PCI_VENDOR_ID_INTEL || root->device != 0x4110) {
		pci_dev_put(root);
		return -ENODEV;
	}
	pci_cfg_access_lock(root);
	ret = pci_write_config_dword(root, 0xd0,
				     0xd0000000U | PSB_PUNIT_PORT << 16 | PSB_APMBA << 8);
	if (!ret)
		ret = pci_read_config_dword(root, 0xd4, apm);
	if (!ret)
		ret = pci_write_config_dword(root, 0xd0,
					     0xd0000000U | PSB_PUNIT_PORT << 16 | PSB_OSPMBA << 8);
	if (!ret)
		ret = pci_read_config_dword(root, 0xd4, ospm);
	pci_cfg_access_unlock(root);
	pci_dev_put(root);
	return pcibios_err_to_errno(ret);
}

static bool oaktrail_is_q550(struct drm_device *dev)
{
	struct pci_dev *pci = to_pci_dev(dev->dev);

	/* HW-GMA600-001: the Q550/C, the qualified Oak Trail board. */
	return pci->vendor == PCI_VENDOR_ID_INTEL && pci->device == 0x4102 &&
	       pci->revision == 0x04 && pci->subsystem_vendor == 0x10cf &&
	       pci->subsystem_device == 0x16b5 && to_drm_psb_private(dev)->iLVDS_enable;
}

/* Whether the islands can be switched: the PUnit ports were read and checked at
 * load (oaktrail_power_bases). The overlay's island cycle needs no more. */
bool oaktrail_sleep_supported(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	return dev_priv->apm_base && dev_priv->ospm_base;
}

/* Whether system sleep is admitted: the ports, and the BAR sizes and stolen
 * memory that poulsback_sleep_validate_pci (poulsback_sleep.c) requires, so that a board
 * it would refuse at every suspend is refused as a board. Final once the load
 * mapped stolen memory (psb_gem_mm_init). */
bool oaktrail_sleep_admitted(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pci = to_pci_dev(dev->dev);

	return oaktrail_sleep_supported(dev) && pci_resource_len(pci, PSB_MMIO_RESOURCE) == SZ_1M &&
	       pci_resource_len(pci, PSB_GATT_RESOURCE) == SZ_256M &&
	       pci_resource_len(pci, PSB_GTT_RESOURCE) == SZ_256K &&
	       dev_priv->vram_stolen_size == SZ_8M - SZ_256K - PAGE_SIZE &&
	       !(dev_priv->stolen_base & (SZ_1M - 1));
}

/* The load's word on system sleep; without the ports, their warning gave it.
 * The Q550/C alone is qualified. */
void oaktrail_sleep_note(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pci = to_pci_dev(dev->dev);

	if (!oaktrail_sleep_supported(dev))
		return;
	if (oaktrail_sleep_admitted(dev))
		drm_info(dev, "System sleep %s\n",
			 oaktrail_is_q550(dev) ? "qualified (Q550/C)"
					       : "enabled, unqualified on this board");
	else
		drm_warn(
			dev,
			"System sleep off: memory layout not supported (registers %llu KiB, aperture %llu KiB, GTT %llu KiB, stolen memory %lu KiB at 0x%08x)\n",
			(u64)pci_resource_len(pci, PSB_MMIO_RESOURCE) >> 10,
			(u64)pci_resource_len(pci, PSB_GATT_RESOURCE) >> 10,
			(u64)pci_resource_len(pci, PSB_GTT_RESOURCE) >> 10,
			dev_priv->vram_stolen_size >> 10, dev_priv->stolen_base);
}

/* A port pair as the PUnit reports it: nonzero, room for its status register
 * in the I/O space, and two ports, not one. */
static bool oaktrail_power_bases_sane(u32 apm, u32 ospm)
{
	return (u16)apm && (u16)apm <= U16_MAX - PSB_APM_STS && (u16)ospm &&
	       (u16)ospm <= U16_MAX - PSB_PM_SSS && (u16)apm != (u16)ospm;
}

/* The ports or nothing: without them the islands stay as the firmware left
 * them and system sleep is refused. The Q550/C must report its own ports. */
static void oaktrail_power_bases(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	bool q550 = oaktrail_is_q550(dev);
	const char *why = NULL;
	u32 apm = 0, ospm = 0;

	if (oaktrail_read_power_bases(dev, true, &apm, &ospm))
		why = "no Oak Trail message port";
	else if (!oaktrail_power_bases_sane(apm, ospm))
		why = "ports out of range";
	else if (q550 && ((u16)apm != Q550_APM_BASE || (u16)ospm != Q550_OSPM_BASE))
		why = "not the Q550/C's ports";
	else if (inl((u16)apm + PSB_APM_STS) == U32_MAX || inl((u16)ospm + PSB_PM_SSS) == U32_MAX)
		why = "island status unreadable";
	if (why) {
		drm_warn(dev, "Oak Trail ports APM 0x%04x OSPM 0x%04x: %s; islands and sleep off\n",
			 (u16)apm, (u16)ospm, why);
		return;
	}
	dev_priv->apm_base = (u16)apm;
	dev_priv->ospm_base = (u16)ospm;
	drm_info(dev, "Oak Trail ports APM 0x%04x OSPM 0x%04x\n", dev_priv->apm_base,
		 dev_priv->ospm_base);
}

/* Both video islands: off from load, until oaktrail_msvdx_power needs the
 * decoder's; nothing here drives the encoder. Off is APM_CMD bits 3 per
 * island, on is 0; the PUnit reports it in APM_STS within ~40 us (Q550). The
 * display island is on while they switch. */
int oaktrail_video_islands(struct drm_device *dev, u32 off)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u16 port = dev_priv->apm_base;

	if (!port)
		return 0;
	return oaktrail_set_island(dev, port + PSB_APM_CMD, port + PSB_APM_STS,
				   PSB_PWRGT_VID_DEC_MASK | PSB_PWRGT_VID_ENC_MASK, !off, false);
}

/* Before S3: the bases still read as validated at load and the display island
 * is on; a video island on is a refusal, an unreadable port is unknown. After
 * S3: the bases only, then the video islands go off again if the PUnit came
 * back with them on. */
int oaktrail_sleep_ports(struct drm_device *dev, bool resume, bool *unknown)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	const u32 video = PSB_PWRGT_VID_DEC_MASK | PSB_PWRGT_VID_ENC_MASK;
	u32 apm, ospm, sts, sss;
	int ret;

	if (!oaktrail_sleep_supported(dev))
		return POULSBACK_ERRSITE(-ENODEV);
	ret = oaktrail_read_power_bases(dev, false, &apm, &ospm);
	if (!ret && ((u16)apm != dev_priv->apm_base || (u16)ospm != dev_priv->ospm_base))
		ret = -ENODEV;
	if (ret) {
		*unknown = true;
		return POULSBACK_ERRSITE(ret);
	}
	sts = inl(dev_priv->apm_base + PSB_APM_STS);
	sss = inl(dev_priv->ospm_base + PSB_PM_SSS);
	if (sts == U32_MAX || sss == U32_MAX) {
		*unknown = true;
		return POULSBACK_ERRSITE(-EIO);
	}
	if (resume) {
		drm_info(dev, "System resume: Oak Trail islands APM_STS 0x%08x PM_SSS 0x%08x\n",
			 sts, sss);
		if ((sts & video) == video)
			return 0;
		ret = oaktrail_video_islands(dev, video);
		if (ret) {
			*unknown = true;
			return ret;
		}
		drm_info(dev, "System resume: video islands off again\n");
		return 0;
	}
	if (sss & PSB_PWRGT_DISPLAY_MASK) {
		*unknown = true;
		return POULSBACK_ERRSITE(-EIO);
	}
	if ((sts & video) != video)
		return POULSBACK_ERRSITE(-EBUSY);
	return 0;
}

/* What a wake may lose of the PCI configuration that the PCI core does not restore. A suspend saves
 * the graphics control word, for that suspend only: a cancel and a finished resume clear it
 * (gmch_sleep_gtt_wake writes it back). The stolen base may come back as 0; it is written back. */
int gmch_sleep_config(struct drm_device *dev, bool resume, bool *unknown)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct pci_dev *pci = to_pci_dev(dev->dev);
	u32 stolen;
	u16 gc;
	int ret;

	if (resume) {
		ret = pci_read_config_dword(pci, PSB_BSM, &stolen);
		if (!ret && !stolen && p->stolen_base)
			ret = pci_write_config_dword(pci, PSB_BSM, p->stolen_base);
	} else {
		ret = pci_read_config_word(pci, PSB_GMCH_CTRL, &gc);
		if (!ret && gc == U16_MAX)
			ret = -EIO;
		if (!ret)
			p->poulsback_sleep_gmch = gc;
	}
	if (ret) {
		*unknown = true;
		return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
	}
	return 0;
}

/* The Q550/C's fixed BARs and 8 MiB stolen window (HW-GMA600-001, -008), the only
 * layout oaktrail_sleep_admitted lets through. */
int oaktrail_sleep_window(struct drm_device *dev, bool resume, u32 *aperture, u32 *window,
			  bool *unknown)
{
	*aperture = SZ_256M;
	*window = SZ_8M;
	return gmch_sleep_config(dev, resume, unknown);
}

/* Graphics control as suspend saved it, apart from the enable; anything else (a
 * stolen-size field) is unknown. */
static int gmch_sleep_check(struct drm_device *dev, bool *unknown)
{
	u16 saved = to_drm_psb_private(dev)->poulsback_sleep_gmch, gc;
	int ret = pci_read_config_word(to_pci_dev(dev->dev), PSB_GMCH_CTRL, &gc);

	if (ret)
		return pcibios_err_to_errno(ret);
	if (gc == U16_MAX || ((gc ^ saved) & ~_PSB_GMCH_ENABLED)) {
		*unknown = true;
		return -EIO;
	}
	return 0;
}

/* The table enable, then the saved graphics control word with its enable, before
 * any display register restore. */
int gmch_sleep_gtt_wake(struct drm_device *dev, u32 root, bool *unknown)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int ret = gmch_sleep_check(dev, unknown);

	if (ret)
		return POULSBACK_ERRSITE(ret);
	PSB_WVDC32(root, PSB_PGETBL_CTL);
	ret = pci_write_config_word(to_pci_dev(dev->dev), PSB_GMCH_CTRL,
				    dev_priv->poulsback_sleep_gmch | _PSB_GMCH_ENABLED);
	if (ret)
		return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
	ret = gmch_sleep_check(dev, unknown);
	return ret ? POULSBACK_ERRSITE(ret) : 0;
}

/* The islands before the function enters D3hot (ports only). */
void oaktrail_sleep_islands_note(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	drm_info(dev, "System sleep: Oak Trail islands APM_STS 0x%08x PM_SSS 0x%08x\n",
		 inl(dev_priv->apm_base + PSB_APM_STS), inl(dev_priv->ospm_base + PSB_PM_SSS));
}

/* The graphics island: off is APM_CMD bits 1:0 = 3, on is 0, each confirmed in
 * APM_STS. Power-up leaves the SGX at its reset values, so the clock gating
 * follows; psb_sgx_power restores the rest. An island the engine's idle
 * power-down already cut is not cut again. Only CLKGATECTL is written:
 * CLKGATECTLOVR keeps the value the firmware left. */
static int oaktrail_sgx_island(struct drm_device *dev, bool on)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u16 port = dev_priv->apm_base;
	int ret = 0;

	/* Without the PUnit's port: clocks only, as Poulsbo. */
	if (port && !on) {
		u32 sts = inl(port + PSB_APM_STS);

		if (sts == U32_MAX)
			return POULSBACK_ERRSITE(-EIO);
		if ((sts & PSB_PWRGT_GFX_MASK) == PSB_PWRGT_GFX_MASK)
			return 0;
	}
	if (port)
		ret = oaktrail_set_island(dev, port + PSB_APM_CMD, port + PSB_APM_STS,
					  PSB_PWRGT_GFX_MASK, on, false);
	if (!ret && on)
		poulsback_sgx_clocks(dev, false);
	return ret;
}

/* Never while an overlay display island cycle runs (poulsback_island_lock):
 * the display island is on across these. */
int oaktrail_sgx_power(struct drm_device *dev, bool on)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int ret;

	mutex_lock(&dev_priv->poulsback_island_lock);
	ret = oaktrail_sgx_island(dev, on);
	mutex_unlock(&dev_priv->poulsback_island_lock);
	return ret;
}

int oaktrail_msvdx_power(struct drm_device *dev, bool on)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u16 port = dev_priv->apm_base;
	int ret;

	if (!port)
		return 0;
	mutex_lock(&dev_priv->poulsback_island_lock);
	ret = oaktrail_set_island(dev, port + PSB_APM_CMD, port + PSB_APM_STS,
				  PSB_PWRGT_VID_DEC_MASK, on, false);
	mutex_unlock(&dev_priv->poulsback_island_lock);
	return ret;
}

void oaktrail_init_pm(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	poulsback_sgx_clocks(dev, false);
	oaktrail_power_bases(dev);
	/* The islands as the firmware handed them over, for teardown. */
	dev_priv->apm_sts_load =
		dev_priv->apm_base ? inl(dev_priv->apm_base + PSB_APM_STS) : U32_MAX;
	if (oaktrail_video_islands(dev, PSB_PWRGT_VID_DEC_MASK | PSB_PWRGT_VID_ENC_MASK))
		dev_warn(dev->dev, "video islands stay as the firmware left them\n");
}

/* Clears ENABLE in the register at REG if it is set; whether it was. */
static bool psb_clear_enable(struct drm_device *dev, u32 reg, u32 enable)
{
	u32 value = REG_READ(reg);

	if (!(value & enable))
		return false;
	REG_WRITE(reg, value & ~enable);
	return true;
}

/*
 * A pipe lit across a power cut (the firmware's console after a cold boot, a
 * kernel booted before a hibernation image's restore) stops before the GTT it
 * fetches through is replaced, in the DPMS off's order (gma_crtc_dpms after
 * the encoders' prepare): the panel, the SDVO ports, the VGA plane, each lit
 * pipe's plane, the pipes, their PLLs. Only PIPECONF is read on a pipe that is off
 * (HW-DISP-001). The panel's duty stays as found: the restore writes the saved
 * one.
 */
int psb_sleep_blank(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 conf[2], sdvob, sdvoc, temp;
	int pipe, i, ret;

	for (pipe = 0; pipe < 2; pipe++) {
		conf[pipe] = REG_READ(dev_priv->regmap[pipe].conf);
		if (conf[pipe] == U32_MAX)
			return POULSBACK_ERRSITE(-EIO);
	}
	if (!((conf[0] | conf[1]) & PIPEACONF_ENABLE))
		return 0;
	drm_info(dev, "Pipes left lit (PIPEACONF 0x%08x, PIPEBCONF 0x%08x): stopped\n", conf[0],
		 conf[1]);
	temp = REG_READ(PP_CONTROL);
	if (temp == U32_MAX)
		return POULSBACK_ERRSITE(-EIO);
	if (temp & POWER_TARGET_ON) {
		REG_WRITE(PP_CONTROL, temp & ~POWER_TARGET_ON);
		ret = psb_intel_lvds_wait_power(dev, false);
		if (ret)
			return ret;
	}
	sdvob = REG_READ(SDVOB);
	sdvoc = REG_READ(SDVOC);
	if (sdvob == U32_MAX || sdvoc == U32_MAX)
		return POULSBACK_ERRSITE(-EIO);
	/* Both ports, twice: as psb_intel_sdvo_write_sdvox. */
	for (i = 0; i < 2 && ((sdvob | sdvoc) & SDVO_ENABLE); i++) {
		REG_WRITE(SDVOB, sdvob & ~SDVO_ENABLE);
		REG_READ(SDVOB);
		REG_WRITE(SDVOC, sdvoc & ~SDVO_ENABLE);
		REG_READ(SDVOC);
	}
	REG_WRITE(VGACNTRL, VGA_DISP_DISABLE);
	for (pipe = 0; pipe < 2; pipe++) {
		const struct psb_offset *map = &dev_priv->regmap[pipe];

		if (!(conf[pipe] & PIPEACONF_ENABLE))
			continue;
		if (psb_clear_enable(dev, map->cntr, DISPLAY_PLANE_ENABLE))
			REG_WRITE(map->base, REG_READ(map->base));
	}
	gma_wait_for_vblank(dev);
	for (pipe = 0; pipe < 2; pipe++)
		if (conf[pipe] & PIPEACONF_ENABLE)
			REG_WRITE(dev_priv->regmap[pipe].conf, conf[pipe] & ~PIPEACONF_ENABLE);
	gma_wait_for_vblank(dev);
	udelay(150);
	for (pipe = 0; pipe < 2; pipe++) {
		const struct psb_offset *map = &dev_priv->regmap[pipe];

		if (!(conf[pipe] & PIPEACONF_ENABLE))
			continue;
		psb_clear_enable(dev, map->dpll, DPLL_VCO_ENABLE);
	}
	udelay(150);
	for (pipe = 0; pipe < 2; pipe++)
		if ((conf[pipe] & PIPEACONF_ENABLE) &&
		    (REG_READ(dev_priv->regmap[pipe].conf) & PIPEACONF_ENABLE))
			return POULSBACK_ERRSITE(-EIO);
	return 0;
}

/* SCH datasheet sections 9.4.8–11, 9.4.16 and 9.4.18–19. */
#define SCH_MSAC 0x62
#define SCH_MSAC_APERTURE 0x3
#define SCH_GC_GMS_SHIFT 4
#define SCH_GC_GMS_MASK 0x7

/* The aperture and the stolen window that the SCH's configuration names. */
int psb_sleep_window(struct drm_device *dev, bool resume, u32 *aperture, u32 *window, bool *unknown)
{
	static const u32 allocations[] = {0, SZ_1M, SZ_4M, SZ_8M};
	struct pci_dev *pci = to_pci_dev(dev->dev);
	u32 gms;
	u16 gc;
	u8 msac;
	int ret;

	ret = pci_read_config_byte(pci, SCH_MSAC, &msac);
	if (!ret)
		ret = pci_read_config_word(pci, PSB_GMCH_CTRL, &gc);
	if (ret)
		return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
	switch (msac & SCH_MSAC_APERTURE) {
	case 2:
		*aperture = SZ_256M;
		break;
	case 3:
		*aperture = SZ_128M;
		break;
	default:
		return POULSBACK_ERRSITE(-ENODEV);
	}
	gms = (gc >> SCH_GC_GMS_SHIFT) & SCH_GC_GMS_MASK;
	if (gms >= ARRAY_SIZE(allocations))
		return POULSBACK_ERRSITE(-ENODEV);
	*window = allocations[gms];
	return 0;
}
