// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2007-2011, Intel Corporation.
 * All Rights Reserved.
 */
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* Tunnel Creek (Atom E6xx, 8086:4108): what differs from Oak Trail's display block and Poulsbo's
 * power code (docs/hardware/platforms.md, HW-TNC-001 to HW-TNC-016). */
#include "poulsback_tunnel_creek.h"

#include <linux/delay.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/pci.h>

#include <asm/set_memory.h>

#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_vblank.h>

#include "gma_display.h"
#include "gtt.h"
#include "intel_bios.h"
#include "power.h"
#include "poulsback_atomic.h"
#include "poulsback_errsite.h"
#include "poulsback_gpu.h"
#include "poulsback_msvdx_platform.h"
#include "poulsback_vm_layout.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"

/* The display priority register (HW-TNC-007) */
#define TNC_DISPLAY_PRIORITY 0x020f8
/* Tunnel Creek's second display function only (HW-TNC-009) */
#define TNC_DPLL_B_LOCK (1 << 16) /* in DPLL_TEST */
#define TNC_CDVO_CONTROL 0x07000
#define TNC_CDVO_OFF 0x40
#define TNC_CDVO_READY 0x50
#define TNC_CDVO_UNSET 0x60 /* as a firmware leaves it that has not set up the link */
#define TNC_CDVO_RESET 0x51
/* The rest of the link's analog part (HW-TNC-014) */
#define TNC_CDVO_STROBE 0x0700c
#define TNC_CDVO_LEVELS 0x07010
#define TNC_CDVO_TERMINATION 0x07014
#define TNC_CDVO_STALL 0x6102c
#define TNC_CDVO_LINK 0x61170
#define TNC_CDVO_LINK_ON 0x20022160
#define TNC_CHICKEN_PIPEB_PALETTE (1 << 6) /* in DSPCHICKENBIT */

static void tnc_gtt_free(struct page *table, unsigned int order)
{
	set_pages_wb(table, 1 << order);
	__free_pages(table, order);
}

/* Whether the GTT root is a table of the firmware's: set, and not in system RAM, where only a
 * driver's own table lies. */
bool tnc_gtt_firmware_root(struct drm_psb_private *dev_priv)
{
	u32 root = PSB_RVDC32(PSB_PGETBL_CTL) & (u32)PAGE_MASK;

	return root && !page_is_ram(root >> PAGE_SHIFT);
}

/* HW-TNC-005: at most 128 table pages, the table of a 512 MiB aperture. */
#define TNC_GTT_MAX_PAGES 128

/* HW-TNC-001/005: Tunnel Creek firmware can leave the table root 0 (never a
 * table at physical 0). The driver then owns the table: zeroed contiguous RAM
 * below 4 GiB, uncached like the scratch page, sized by the table BAR, each
 * active entry on the scratch page before the root word is written alone and
 * read back. A root that does not stick refuses with no further write and keeps
 * the table, which the hardware may hold. A root that an earlier kernel's driver
 * left in system RAM refuses before any write. */
int tnc_gtt_own(struct drm_psb_private *dev_priv)
{
	struct drm_device *dev = &dev_priv->dev;
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	resource_size_t pages = pci_resource_len(pdev, PSB_GTT_RESOURCE) >> PAGE_SHIFT;
	struct page *table;
	unsigned int order;
	u32 root = PSB_RVDC32(PSB_PGETBL_CTL) & (u32)PAGE_MASK, posted;
	int ret;

	if (root) {
		dev_err(dev->dev,
			"GTT root 0x%08x is in system RAM, left by an earlier driver; restart the machine\n",
			root);
		return -ENODEV;
	}
	/* Both BARs assigned: psb_gtt_init_ranges then checks the aperture's
	 * entries against this table BAR's size, never against a stand-in. */
	if (!pages || pages > TNC_GTT_MAX_PAGES || !pci_resource_start(pdev, PSB_GTT_RESOURCE) ||
	    !pci_resource_start(pdev, PSB_GATT_RESOURCE) ||
	    !pci_resource_len(pdev, PSB_GATT_RESOURCE))
		return -ENODEV;
	order = get_order(pages << PAGE_SHIFT);
	table = alloc_pages(POULSBACK_VM_GFP | __GFP_ZERO, order);
	if (!table)
		return -ENOMEM;
	if (page_to_phys(table) > U32_MAX - ((PAGE_SIZE << order) - 1)) {
		__free_pages(table, order);
		return -ENODEV;
	}
	root = (u32)page_to_phys(table);
	ret = psb_gtt_init_ranges(dev_priv, root);
	if (ret) {
		__free_pages(table, order);
		return ret;
	}
	ret = set_pages_uc(table, 1 << order);
	if (ret) {
		tnc_gtt_free(table, order);
		return ret;
	}
	dev_priv->gtt_map = (u32 __iomem __force *)page_address(table);
	psb_gtt_clear(dev_priv);

	ret = pci_read_config_word(pdev, PSB_GMCH_CTRL, &dev_priv->gmch_ctrl);
	if (!ret)
		ret = pci_write_config_word(pdev, PSB_GMCH_CTRL,
					    dev_priv->gmch_ctrl | _PSB_GMCH_ENABLED);
	if (ret) {
		dev_priv->gtt_map = NULL;
		tnc_gtt_free(table, order);
		return pcibios_err_to_errno(ret);
	}
	dev_priv->pge_ctl = PSB_RVDC32(PSB_PGETBL_CTL);
	PSB_WVDC32(root, PSB_PGETBL_CTL);
	posted = PSB_RVDC32(PSB_PGETBL_CTL);
	if ((posted & (u32)PAGE_MASK) != root) {
		dev_err(dev->dev, "GTT root 0x%08x did not stick (PGETBL_CTL 0x%08x), table kept\n",
			root, posted);
		dev_priv->gtt_map = NULL;
		return -ENODEV;
	}
	dev_priv->tnc_gtt_table = table;
	dev_priv->tnc_gtt_order = order;
	dev_info(dev->dev, "GTT owned by the driver at 0x%08x (%u pages)\n", root,
		 (unsigned int)pages);
	return 0;
}

/* HW-TNC-005: the firmware's words go back before the owned table is freed. */
void tnc_gtt_disown(struct drm_psb_private *dev_priv)
{
	psb_gtt_disable(dev_priv, dev_priv->gmch_ctrl, dev_priv->pge_ctl);
	dev_priv->gtt_map = NULL;
	tnc_gtt_free(dev_priv->tnc_gtt_table, dev_priv->tnc_gtt_order);
	dev_priv->tnc_gtt_table = NULL;
}

/* HW-TNC-007: the display arbitration: an even split while both pipes run, otherwise the whole FIFO
 * to the one that does. */
static u32 tnc_dsparb(bool pipe_a, bool pipe_b)
{
	if (pipe_a && pipe_b)
		return 0x3232;
	return pipe_b ? 0x3f80 : 0x3fff;
}

/* HW-TNC-007: the FIFO setup once a pipe is on. By the pipes, not their planes, which come and go
 * without it; under the lock, so that of two CRTCs' DPMS the last sees both pipes. DSPCHICKENBIT is
 * not written here: tnc_sdvo_dpms sets its bit for pipe B's palette. */
void tnc_fifo(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long flags;

	spin_lock_irqsave(&dev_priv->poulsback_fifo_lock, flags);
	REG_WRITE(DSPARB, tnc_dsparb(REG_READ(PIPEACONF) & PIPEACONF_ENABLE,
				     REG_READ(PIPEBCONF) & PIPEACONF_ENABLE));
	REG_WRITE(TNC_DISPLAY_PRIORITY, REG_READ(TNC_DISPLAY_PRIORITY) | 0x3f0);
	REG_WRITE(DSPFW1, 0x3f8f0404);
	REG_WRITE(DSPFW2, 0x04040f04);
	REG_WRITE(DSPFW3, 0x0);
	REG_WRITE(DSPFW4, 0x04040404);
	REG_WRITE(DSPFW5, 0x04040404);
	REG_WRITE(DSPFW6, 0x78);
	spin_unlock_irqrestore(&dev_priv->poulsback_fifo_lock, flags);
}

/*
 * HW-TNC-009: Tunnel Creek's pipe B feeds the SDVO port. Its plane and palette
 * are on the graphics function; its PLL and the port are on the second display
 * function (aux) alone; both functions hold the pipe's timings and enable.
 */

/* The divisors for the dot clock CLOCK (kHz) times the link's multiplier:
 * within 0.46 % of it. */
static bool tnc_sdvo_find_pll(struct drm_crtc *crtc, int clock, struct gma_clock_t *best)
{
	int target = clock * gma_sdvo_pixel_multiplier(clock);
	int dot;

	oaktrail_sdvo_pll(crtc, target, best);
	if (!best->n || !best->p)
		return false;
	dot = 96000 * best->m / (best->n * best->p);
	return abs(dot - target) <= target * 46 / 10000;
}

/* Pipe B on the graphics function follows its enable; the other never shows it. */
static void tnc_wait_pipe_b(struct drm_device *dev, bool on)
{
	int i;

	for (i = 0; i < 50; i++) {
		if (!(REG_READ(PIPEBCONF) & PIPECONF_ACTIVE) == !on)
			return;
		msleep(1);
	}
	drm_err(dev, "Tunnel Creek: pipe B did not go %s (0x%08x)\n", on ? "on" : "off",
		REG_READ(PIPEBCONF));
}

/* A register of pipe B's timings, on both functions: two counts of pixels or lines, less one. */
static void tnc_pipe_b_pair(struct drm_device *dev, u32 reg, int low, int high)
{
	u32 value = (low - 1) | (high - 1) << 16;

	REG_WRITE(reg, value);
	REG_WRITE_AUX(reg, value);
}

static void tnc_link_reset(struct drm_device *dev)
{
	REG_WRITE_AUX(TNC_CDVO_CONTROL, TNC_CDVO_RESET);
	REG_WRITE_AUX(TNC_CDVO_CONTROL, TNC_CDVO_READY);
}

/* HW-TNC-014: the analog part of the SDVO link, after a start whose firmware left it unset; it then
 * stays. Nothing is written in any other state. Pipe B and the port are off, its PLL runs. The
 * encoder's mode set has written the port's word before this; it comes back at the end, still off.
 * The strobe is trained twice, six pulses each, before the termination is calibrated. */
static int tnc_link_setup(struct drm_device *dev)
{
	u32 before = REG_READ_AUX(TNC_CDVO_CONTROL), after, port;
	int round, pulse;

	if (before == TNC_CDVO_READY)
		return 0;
	if (before != TNC_CDVO_UNSET) {
		drm_err(dev, "Tunnel Creek: SDVO link in an unknown state (0x%08x)\n", before);
		return POULSBACK_ERRSITE(-EIO);
	}
	/* A pipe that did not stop (tnc_wait_pipe_b has said so) keeps the link as it is. */
	if (REG_READ(PIPEBCONF) & (PIPEACONF_ENABLE | PIPECONF_ACTIVE))
		return POULSBACK_ERRSITE(-EBUSY);
	port = REG_READ_AUX(SDVOB) & ~SDVO_ENABLE;
	REG_WRITE_AUX(SDVOB, 0);
	REG_WRITE_AUX(TNC_CDVO_STALL, 0);
	REG_WRITE_AUX(TNC_CDVO_LINK, 0);
	REG_WRITE_AUX(TNC_CDVO_STALL, 0xf);
	REG_WRITE_AUX(TNC_CDVO_CONTROL, TNC_CDVO_OFF);
	for (round = 0; round < 2; round++) {
		tnc_link_reset(dev);
		REG_WRITE_AUX(TNC_CDVO_TERMINATION, 0x4800);
		REG_WRITE_AUX(TNC_CDVO_STROBE, 0xbb4ff);
		REG_WRITE_AUX(TNC_CDVO_LINK, TNC_CDVO_LINK_ON);
		REG_WRITE_AUX(TNC_CDVO_LEVELS, 0x06000200);
		for (pulse = 0; pulse < 6; pulse++) {
			REG_WRITE_AUX(TNC_CDVO_STROBE, 0x08000);
			REG_WRITE_AUX(TNC_CDVO_STROBE, 0x8b400);
			REG_WRITE_AUX(TNC_CDVO_STROBE, 0x8b4ff);
		}
	}
	tnc_link_reset(dev);
	REG_WRITE_AUX(TNC_CDVO_LEVELS, 0x02000200);
	REG_WRITE_AUX(TNC_CDVO_TERMINATION, 0x4000);
	REG_WRITE_AUX(TNC_CDVO_LINK, TNC_CDVO_LINK_ON);
	REG_WRITE_AUX(TNC_CDVO_LEVELS, 0x02000200);
	REG_WRITE_AUX(TNC_CDVO_TERMINATION, 0x0800);
	REG_WRITE_AUX(TNC_CDVO_TERMINATION, 0x4800);
	REG_WRITE_AUX(TNC_CDVO_TERMINATION, 0);
	REG_WRITE_AUX(TNC_CDVO_CONTROL, TNC_CDVO_OFF);
	REG_WRITE_AUX(TNC_CDVO_CONTROL, TNC_CDVO_READY);
	REG_WRITE_AUX(TNC_CDVO_TERMINATION, 0x4000);
	REG_WRITE_AUX(TNC_CDVO_LINK, TNC_CDVO_LINK_ON);
	REG_WRITE_AUX(SDVOB, port);
	after = REG_READ_AUX(TNC_CDVO_CONTROL);
	if (after != TNC_CDVO_READY) {
		drm_err(dev, "Tunnel Creek: SDVO link does not take its set-up (0x%08x)\n", after);
		return POULSBACK_ERRSITE(-EIO);
	}
	drm_info(dev, "Tunnel Creek: SDVO link set up\n");
	return 0;
}

int tnc_sdvo_mode_set(struct drm_crtc *crtc, struct drm_display_mode *mode,
		      struct drm_display_mode *adjusted_mode, int x, int y,
		      struct drm_framebuffer *old_fb)
{
	const struct drm_crtc_helper_funcs *funcs = crtc->helper_private;
	struct gma_crtc *gma_crtc = to_gma_crtc(crtc);
	struct drm_device *dev = crtc->dev;
	struct gma_clock_t clock;
	u32 dpll, fp;
	int i, ret;

	if (!tnc_sdvo_find_pll(crtc, adjusted_mode->clock, &clock))
		return POULSBACK_ERRSITE(-EINVAL);
	if (!gma_power_begin(dev, true))
		return 0;

	drm_mode_copy(&gma_crtc->saved_mode, mode);
	drm_mode_copy(&gma_crtc->saved_adjusted_mode, adjusted_mode);

	REG_WRITE(VGACNTRL, VGA_DISP_DISABLE);
	if (oaktrail_panel_fitter_pipe(dev) == 1)
		REG_WRITE(PFIT_CONTROL, 0);

	/* The low two bits stay as the firmware left them. */
	dpll = (REG_READ_AUX(DPLL_B) & 3) | DPLL_VGA_MODE_DIS;
	fp = 1 << (clock.n - 1) << 16 | (clock.m - 2);
	REG_WRITE_AUX(DPLL_B, dpll | 2 << 16);
	REG_READ_AUX(DPLL_B);
	REG_WRITE_AUX(FPB0, fp);
	dpll |= DPLL_VCO_ENABLE | DPLL_DVO_HIGH_SPEED | 1 << (clock.p1 - 1) << 16 |
		(gma_sdvo_pixel_multiplier(adjusted_mode->clock) - 1)
			<< SDVO_MULTIPLIER_SHIFT_HIRES;
	/* Double buffered: written twice. */
	REG_WRITE_AUX(DPLL_B, dpll);
	REG_WRITE_AUX(DPLL_B, dpll);
	REG_READ_AUX(DPLL_B);
	/* The lock bit may still be the last mode's: let the PLL settle first. */
	udelay(150);
	for (i = 0; i < 50 && !(REG_READ_AUX(DPLL_TEST) & TNC_DPLL_B_LOCK); i++)
		msleep(1);
	drm_dbg_kms(dev, "pipe B: %d kHz, FPB0 0x%08x, DPLL_B 0x%08x, lock 0x%08x after %d ms\n",
		    adjusted_mode->clock, fp, dpll, REG_READ_AUX(DPLL_TEST), i);
	if (!(REG_READ_AUX(DPLL_TEST) & TNC_DPLL_B_LOCK)) {
		drm_err(dev, "Tunnel Creek: pipe B's PLL does not lock\n");
		ret = POULSBACK_ERRSITE(-EIO);
		goto out;
	}
	ret = tnc_link_setup(dev);
	if (ret)
		goto out;

	tnc_pipe_b_pair(dev, PIPEBSRC, mode->crtc_vdisplay, mode->crtc_hdisplay);
	tnc_pipe_b_pair(dev, HTOTAL_B, adjusted_mode->crtc_hdisplay, adjusted_mode->crtc_htotal);
	tnc_pipe_b_pair(dev, HBLANK_B, adjusted_mode->crtc_hblank_start,
			adjusted_mode->crtc_hblank_end);
	tnc_pipe_b_pair(dev, HSYNC_B, adjusted_mode->crtc_hsync_start,
			adjusted_mode->crtc_hsync_end);
	tnc_pipe_b_pair(dev, VTOTAL_B, adjusted_mode->crtc_vdisplay, adjusted_mode->crtc_vtotal);
	tnc_pipe_b_pair(dev, VBLANK_B, adjusted_mode->crtc_vblank_start,
			adjusted_mode->crtc_vblank_end);
	tnc_pipe_b_pair(dev, VSYNC_B, adjusted_mode->crtc_vsync_start,
			adjusted_mode->crtc_vsync_end);
	ret = funcs->mode_set_base(crtc, x, y, old_fb);
	if (!ret)
		REG_WRITE(DSPBCNTR,
			  REG_READ(DSPBCNTR) | DISPPLANE_GAMMA_ENABLE | DISPPLANE_SEL_PIPE_B);
out:
	gma_power_end(dev);
	return ret;
}

/* Pipe B's plane on or off, latched by its surface register; true if that changed it. */
static bool tnc_plane_b(struct drm_device *dev, bool on)
{
	u32 control = REG_READ(DSPBCNTR);

	if (!(control & DISPLAY_PLANE_ENABLE) == !on)
		return false;
	REG_WRITE(DSPBCNTR, control ^ DISPLAY_PLANE_ENABLE);
	REG_WRITE(DSPBSURF, REG_READ(DSPBSURF));
	return true;
}

void tnc_sdvo_dpms(struct drm_crtc *crtc, int mode)
{
	struct drm_device *dev = crtc->dev;
	u32 temp;

	if (mode != DRM_MODE_DPMS_OFF) {
		temp = REG_READ(PIPEBCONF);
		if (!(temp & PIPEACONF_ENABLE)) {
			REG_WRITE(PIPEBCONF, temp | PIPEACONF_ENABLE);
			REG_WRITE_AUX(PIPEBCONF, REG_READ_AUX(PIPEBCONF) | PIPEACONF_ENABLE);
			tnc_wait_pipe_b(dev, true);
		}
		tnc_fifo(dev);
		if (gma_crtc_plane_shown(crtc))
			tnc_plane_b(dev, true);
		/* Without this bit a write to pipe B's palette can hang. */
		REG_WRITE(DSPCHICKENBIT, REG_READ(DSPCHICKENBIT) | TNC_CHICKEN_PIPEB_PALETTE);
		REG_READ(DSPCHICKENBIT);
		gma_crtc_load_lut(crtc);
		drm_crtc_vblank_on(crtc);
		return;
	}

	drm_crtc_vblank_off(crtc);
	REG_WRITE(VGACNTRL, VGA_DISP_DISABLE);
	if (tnc_plane_b(dev, false)) {
		REG_READ(DSPBSURF);
		gma_wait_for_vblank(dev);
	}
	temp = REG_READ(PIPEBCONF);
	if (temp & PIPEACONF_ENABLE) {
		REG_WRITE(PIPEBCONF, temp & ~PIPEACONF_ENABLE);
		tnc_wait_pipe_b(dev, false);
	}
	/* The PLL keeps running. */
	REG_WRITE_AUX(PIPEBCONF, REG_READ_AUX(PIPEBCONF) & ~PIPEACONF_ENABLE);
}

/* The mode_valid hook of the CRTCs, which Oak Trail shares: only Tunnel Creek's pipe B has clocks to
 * refuse here. */
enum drm_mode_status tnc_crtc_mode_valid(struct drm_crtc *crtc, const struct drm_display_mode *mode)
{
	struct gma_clock_t clock;

	if (IS_TNC(crtc->dev) && to_gma_crtc(crtc)->pipe == 1 &&
	    (mode->clock > 200000 || !tnc_sdvo_find_pll(crtc, mode->clock, &clock)))
		return MODE_NOCLOCK;
	return MODE_OK;
}

/* HW-TNC-006: Tunnel Creek's LVDS port word:
 * the firmware's bits in 0x3e007803 kept, the port on with the A pairs
 * powered and SPWG data order, a polarity bit for each active-low sync, and
 * its defaults for a panel of unknown depth (18 bits, 8-to-6 dithering); a
 * panel reporting 8 bits per colour powers the A3 pair instead. No border
 * bit: the panel fitter scales smaller modes. */
static u32 tnc_lvds_port(u32 firmware, u32 flags, unsigned int bpc)
{
	u32 port = (firmware & 0x3e007803) | LVDS_PORT_EN | LVDS_A0A2_CLKA_POWER_UP |
		   MRST_PANEL_24_DOT_1_FORMAT;

	if (!(flags & DRM_MODE_FLAG_PHSYNC))
		port |= 1 << 20;
	if (!(flags & DRM_MODE_FLAG_PVSYNC))
		port |= 1 << 21;
	return port | (bpc == 8 ? LVDS_A3_POWER_UP : MRST_PANEL_8TO6_DITHER_ENABLE);
}

static unsigned int tnc_lvds_bpc(struct drm_encoder *encoder)
{
	struct drm_connector_list_iter iter;
	struct drm_connector *connector;
	unsigned int bpc = 0;

	drm_connector_list_iter_begin(encoder->dev, &iter);
	drm_for_each_connector_iter(connector, &iter)
	{
		if (connector->encoder == encoder)
			bpc = connector->display_info.bpc;
	}
	drm_connector_list_iter_end(&iter);
	return bpc;
}

/* HW-TNC-006: the panel registers unlocked, then the port word to write. The sync polarities are the
 * panel's: a scaled mode has the panel's timings but keeps its own flags. */
u32 tnc_lvds_prepare(struct drm_encoder *encoder, const struct drm_display_mode *mode)
{
	struct drm_device *dev = encoder->dev;
	const struct drm_display_mode *panel = to_drm_psb_private(dev)->mode_dev.panel_fixed_mode;

	REG_WRITE(PP_CONTROL, TNC_PANEL_UNLOCK);
	return tnc_lvds_port(REG_READ(LVDS), panel ? panel->flags : mode->flags,
			     tnc_lvds_bpc(encoder));
}

/* HW-TNC-004: Tunnel Creek's second display function is device 3 only as 8086:8182 with its
 * registers assigned. */
static struct pci_dev *tnc_aux_function(struct drm_device *dev)
{
	struct pci_dev *aux = pci_get_domain_bus_and_slot(pci_domain_nr(to_pci_dev(dev->dev)->bus),
							  0, PCI_DEVFN(3, 0));

	if (aux && (aux->vendor != PCI_VENDOR_ID_INTEL || aux->device != 0x8182 ||
		    !pci_resource_start(aux, PSB_AUX_RESOURCE) ||
		    !pci_resource_len(aux, PSB_AUX_RESOURCE))) {
		pci_dev_put(aux);
		return NULL;
	}
	return aux;
}

/* HW-TNC-003: the core clock, the LVDS PLL's reference, from the fuse word
 * read over the host bridge's message port (unit
 * 0x81, register 9, every byte lane): SKU bits 14:12 give 200, 100 or 166 MHz;
 * any other SKU is unsourced and refused. No GCT and no PUnit port. */
static int tnc_chip_setup(struct drm_device *dev)
{
	static const unsigned int core_mhz[] = {200, 100, 166};
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int domain = pci_domain_nr(to_pci_dev(dev->dev)->bus);
	struct pci_dev *root;
	unsigned int sku;
	u32 fuse = 0;
	int ret;

	ret = oaktrail_aux_setup(dev, tnc_aux_function(dev));
	if (ret)
		return ret;
	root = pci_get_domain_bus_and_slot(domain, 0, PCI_DEVFN(0, 0));
	if (!root)
		return POULSBACK_ERRSITE(-ENODEV);
	/* HW-TNC-003: the message port only on a Tunnel Creek host bridge
	 * (8086:4114, or 4115 on the ULP parts). */
	if (root->vendor != PCI_VENDOR_ID_INTEL ||
	    (root->device != 0x4114 && root->device != 0x4115)) {
		drm_err(dev, "Tunnel Creek: host bridge %04x:%04x\n", root->vendor, root->device);
		pci_dev_put(root);
		return POULSBACK_ERRSITE(-ENODEV);
	}
	pci_cfg_access_lock(root);
	ret = pci_write_config_dword(root, 0xd0, 0xd08109f0U);
	if (!ret)
		ret = pci_read_config_dword(root, 0xd4, &fuse);
	pci_cfg_access_unlock(root);
	pci_dev_put(root);
	if (ret)
		return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
	sku = (fuse >> 12) & 7;
	if (sku >= ARRAY_SIZE(core_mhz)) {
		drm_err(dev, "Tunnel Creek: fuse word 0x%08x, unknown SKU %u\n", fuse, sku);
		return POULSBACK_ERRSITE(-ENODEV);
	}
	dev_priv->core_freq = core_mhz[sku];
	dev_priv->regmap = oaktrail_regmap;
	psb_intel_opregion_init(dev);
	psb_intel_init_bios(dev);
	drm_info(dev, "Tunnel Creek: fuse word 0x%08x, core clock %u MHz\n", fuse,
		 dev_priv->core_freq);
	/* HW-TNC-008: device 3's GMBUS, for the SDVO output (tnc_output_init). */
	if (dev_priv->aux_pdev) {
		ret = gma_intel_setup_gmbus(dev);
		if (ret)
			drm_warn(dev, "Tunnel Creek: no GMBUS (%d)\n", ret);
	}
	return 0;
}

static void tnc_chip_teardown(struct drm_device *dev)
{
	gma_intel_teardown_gmbus(dev);
}

static int tnc_output_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 link;

	oaktrail_lvds_init(dev, &dev_priv->mode_dev);
	if (!dev_priv->aux_pdev)
		drm_warn(dev, "Tunnel Creek: no second display function (8086:8182), no HDMI\n");
	/* Without the GMBUS the chip setup has said so. */
	if (!dev_priv->aux_pdev || !dev_priv->gmbus)
		return 0;
	/* The receiver answers without the link, which the first mode sets up. */
	link = REG_READ_AUX(TNC_CDVO_CONTROL);
	if (link != TNC_CDVO_READY && link != TNC_CDVO_UNSET)
		drm_warn(dev, "Tunnel Creek: SDVO link in an unknown state (0x%08x), no HDMI\n",
			 link);
	else if (!psb_intel_sdvo_init(dev, SDVOB))
		drm_warn(dev, "Tunnel Creek: the SDVO output did not start, no HDMI\n");
	return 0;
}

/* Tunnel Creek (Atom E6xx, HW-TNC-002): pipe A and the integrated LVDS through Oak Trail's display
 * code, pipe B and the SDVO port (HW-TNC-009); the SGX at Oak Trail's offset, powered as Poulsbo's:
 * clock gating only, no island. No backlight or sleep hooks: the load skips the backlight without
 * them, and system sleep refuses 4108 first. The video decoder has no power switch (HW-TNC-011). */
const struct psb_ops tnc_chip_ops = {
	.name = "Tunnel Creek",
	.pipes = 2,
	.lvds_mask = (1 << 0),
	.sdvo_mask = (1 << 1),
	/* As Oak Trail's (HW-TNC-009). */
	.vblank_irq = {_PSB_VSYNC_PIPEA_FLAG, _MDFLD_PIPEB_EVENT_FLAG},
	.max_vblank_count = 0xffffff,
	.vblank_late = (1 << 1),
	/* No rotate_mask: the plane's turn is not tried (HW-TNC-004). */
	.no_xrgb1555 = true,
	.plane_surf = true,
	.lvds_center = true,
	.pfit_mode = true,
	.pgetbl_mask = (u32)PAGE_MASK,
	.overlay = POULSBACK_OVERLAY_TUNNEL_CREEK,
	.sgx_offset = MRST_SGX_OFFSET,
	.gpu = &poulsback_sgx535,
	.msvdx = &poulsback_msvdx_tunnel_creek,

	.chip_setup = tnc_chip_setup,
	.chip_teardown = tnc_chip_teardown,
	.init_pm = psb_init_pm,
	.sgx_power = psb_chip_sgx_power,
	.crtc_helper = &oaktrail_helper_funcs,

	.output_init = tnc_output_init,
};
