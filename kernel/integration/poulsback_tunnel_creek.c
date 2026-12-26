// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2007-2011, Intel Corporation.
 * All Rights Reserved.
 */
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* Tunnel Creek (Atom E6xx, 8086:4108): what differs from Oak Trail's display block and Poulsbo's
 * power code (docs/hardware/platforms.md, HW-TNC-001 to HW-TNC-007). */
#include "poulsback_tunnel_creek.h"

#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/pci.h>

#include <asm/set_memory.h>

#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>

#include "gma_display.h"
#include "gtt.h"
#include "intel_bios.h"
#include "power.h"
#include "poulsback_errsite.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"

/* The display priority register (HW-TNC-007) */
#define TNC_DISPLAY_PRIORITY 0x020f8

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
	table = alloc_pages(GFP_KERNEL | __GFP_ZERO, order);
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
 * without it; under the lock, so that of two CRTCs' DPMS the last sees both pipes. */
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

/* HW-TNC-003: the core clock, the LVDS PLL's reference, from the fuse word
 * read over the host bridge's message port (unit
 * 0x81, register 9, every byte lane): SKU bits 14:12 give 200, 100 or 166 MHz;
 * any other SKU is unsourced and refused. No GCT and no PUnit port. */
static int tnc_chip_setup(struct drm_device *dev)
{
	static const unsigned int core_mhz[] = {200, 100, 166};
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int domain = pci_domain_nr(to_pci_dev(dev->dev)->bus);
	struct pci_dev *root = pci_get_domain_bus_and_slot(domain, 0, PCI_DEVFN(0, 0));
	unsigned int sku;
	u32 fuse = 0;
	int ret;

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
	return 0;
}

static int tnc_output_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	oaktrail_lvds_init(dev, &dev_priv->mode_dev);
	return 0;
}

/* Tunnel Creek (Atom E6xx, HW-TNC-002): pipe A and the integrated LVDS through Oak Trail's display
 * code; the SGX at Oak Trail's offset, powered as Poulsbo's:
 * clock gating only, no island. No backlight or sleep hooks: the load skips the backlight without
 * them, and system sleep refuses 4108 first. */
const struct psb_ops tnc_chip_ops = {
	.name = "Tunnel Creek",
	.pipes = 2,
	.crtcs = 2,
	.lvds_mask = (1 << 0),
	.sgx_offset = MRST_SGX_OFFSET,

	.chip_setup = tnc_chip_setup,
	.init_pm = psb_init_pm,
	.sgx_power = psb_chip_sgx_power,
	.crtc_helper = &oaktrail_helper_funcs,

	.output_init = tnc_output_init,
};
