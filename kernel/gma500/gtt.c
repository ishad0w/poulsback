// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2007, Intel Corporation.
 * All Rights Reserved.
 *
 * Authors: Thomas Hellstrom <thomas-at-tungstengraphics.com>
 *	    Alan Cox <alan@linux.intel.com>
 */

#include "gem.h"
#include "poulsback_tunnel_creek.h"
#include "psb_drv.h"
#include <linux/limits.h>


/*
 *	GTT resource allocator - manage page mappings in GTT space
 */

int psb_gtt_allocate_resource(struct drm_psb_private *pdev, struct resource *res,
			      const char *name, resource_size_t size, resource_size_t align,
			      bool stolen, u32 *offset)
{
	struct resource *root = pdev->gtt_mem;
	resource_size_t start, end;
	int ret;

	if (stolen) {
		/* The start of the GTT is backed by stolen pages. */
		start = root->start;
		end = root->start + pdev->gtt.stolen_size - 1;
	} else {
		/* The rest is backed by system pages. */
		start = root->start + pdev->gtt.stolen_size;
		end = root->end;
	}

	res->name = name;
	ret = allocate_resource(root, res, size, start, end, align, NULL, NULL);
	if (ret)
		return ret;
	*offset = res->start - root->start;

	return 0;
}

/**
 *	psb_gtt_mask_pte	-	generate GTT pte entry
 *	@pfn: page number to encode
 *	@type: type of memory in the GTT
 *
 *	Set the GTT entry for the appropriate memory type.
 */
uint32_t psb_gtt_mask_pte(uint32_t pfn, int type)
{
	uint32_t mask = PSB_PTE_VALID;

	/* Ensure we explode rather than put an invalid low mapping of
	   a high mapping page into the gtt */
	BUG_ON(pfn & ~(0xFFFFFFFF >> PAGE_SHIFT));

	if (type & PSB_MMU_CACHED_MEMORY)
		mask |= PSB_PTE_CACHED;
	if (type & PSB_MMU_RO_MEMORY)
		mask |= PSB_PTE_RO;
	if (type & PSB_MMU_WO_MEMORY)
		mask |= PSB_PTE_WO;

	return (pfn << PAGE_SHIFT) | mask;
}

static int psb_gtt_enable(struct drm_psb_private *dev_priv, u16 *live_gmch, u32 *pge)
{
	struct drm_device *dev = &dev_priv->dev;
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	int ret;

	ret = pci_read_config_word(pdev, PSB_GMCH_CTRL, live_gmch);
	if (ret)
		return pcibios_err_to_errno(ret);
	ret = pci_write_config_word(pdev, PSB_GMCH_CTRL, *live_gmch | _PSB_GMCH_ENABLED);
	if (ret)
		return pcibios_err_to_errno(ret);

	*pge = PSB_RVDC32(PSB_PGETBL_CTL);
	PSB_WVDC32(*pge | _PSB_PGETBL_ENABLED, PSB_PGETBL_CTL);

	(void)PSB_RVDC32(PSB_PGETBL_CTL);

	return 0;
}

void psb_gtt_disable(struct drm_psb_private *dev_priv, u16 live_gmch, u32 pge)
{
	struct drm_device *dev = &dev_priv->dev;
	struct pci_dev *pdev = to_pci_dev(dev->dev);

	pci_write_config_word(pdev, PSB_GMCH_CTRL, live_gmch);
	PSB_WVDC32(pge, PSB_PGETBL_CTL);

	(void)PSB_RVDC32(PSB_PGETBL_CTL);
}

void psb_gtt_fini(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	if (dev_priv->tnc_gtt_table) {
		tnc_gtt_disown(dev_priv);
		mutex_destroy(&dev_priv->gtt_mutex);
		return;
	}

	iounmap(dev_priv->gtt_map);
	psb_gtt_disable(dev_priv, dev_priv->gmch_ctrl, dev_priv->pge_ctl);
	mutex_destroy(&dev_priv->gtt_mutex);
}

/* Initial takeover, before any GEM binding. */
void psb_gtt_clear(struct drm_psb_private *pdev)
{
	resource_size_t pfn_base;
	unsigned long i, entries;
	uint32_t pte;

	/* One entry backs one aperture page; psb_gtt_init_ranges() checked that this
	 * active extent fits the table mapping. Unused capacity is not owned
	 * merely because it lies in that mapping.
	 */
	entries = pdev->gtt.gatt_pages;
	pfn_base = page_to_pfn(pdev->scratch_page);
	pte = psb_gtt_mask_pte(pfn_base, PSB_MMU_CACHED_MEMORY);

	mutex_lock(&pdev->gtt_mutex);
	for (i = 0; i < entries; ++i)
		iowrite32(pte, pdev->gtt_map + i);

	(void)ioread32(pdev->gtt_map + i - 1);
	mutex_unlock(&pdev->gtt_mutex);
}

int psb_gtt_init_ranges(struct drm_psb_private *dev_priv, u32 pge)
{
	struct drm_device *dev = &dev_priv->dev;
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	struct psb_gtt *pg = &dev_priv->gtt;
	resource_size_t gtt_phys_start, gtt_start, gtt_pages,
			gatt_start, gatt_pages;
	struct resource *gtt_mem;

	/* The root resource we allocate address space from */
	gtt_phys_start = pge & PAGE_MASK;

	gtt_start = pci_resource_start(pdev, PSB_GTT_RESOURCE);
	gtt_pages = pci_resource_len(pdev, PSB_GTT_RESOURCE) >> PAGE_SHIFT;

	/* CDV doesn't report this. In which case the system has 64 gtt pages */
	if (!gtt_start || !gtt_pages) {
		dev_dbg(dev->dev, "GTT PCI BAR not initialized.\n");
		gtt_pages = 64;
		gtt_start = gtt_phys_start;
	}

	/*
	 * Linux's gma500 warned here that the video MMU has a hardware bug when it
	 * accesses 0xd0000000, and kept its range from 0xe0000000 on.
	 */
	gatt_start = pci_resource_start(pdev, PSB_GATT_RESOURCE);
	gatt_pages = pci_resource_len(pdev, PSB_GATT_RESOURCE) >> PAGE_SHIFT;

	if (!gatt_pages || !gatt_start) {
		static struct resource fudge;	/* Preferably peppermint */

		/*
		 * This can occur on CDV systems. Fudge it in this case. We
		 * really don't care what imaginary space is being allocated
		 * at this point.
		 */
		dev_dbg(dev->dev, "GATT PCI BAR not initialized.\n");
		gatt_start = 0x40000000;	/* HW-ADDR-011 */
		gatt_pages = (128 * 1024 * 1024) >> PAGE_SHIFT;

		/*
		 * This is a little confusing but in fact the GTT is providing
		 * a view from the GPU into memory and not vice versa. As such
		 * this is really allocating space that is not the same as the
		 * CPU address space on CDV.
		 */
		fudge.start = 0x40000000;
		fudge.end = 0x40000000 + 128 * 1024 * 1024 - 1;
		fudge.name = "fudge";
		fudge.flags = IORESOURCE_MEM;

		gtt_mem = &fudge;
	} else {
		gtt_mem = &pdev->resource[PSB_GATT_RESOURCE];
	}

	/* The table mapping uses unsigned long bytes and both counts are stored
	 * as unsigned int. One u32 table entry backs one aperture page.
	 */
	if (!gtt_pages || gtt_pages > UINT_MAX ||
	    gtt_pages > (ULONG_MAX >> PAGE_SHIFT) ||
	    !gatt_pages || gatt_pages > UINT_MAX ||
	    gatt_pages > (gtt_pages << PAGE_SHIFT) / sizeof(*dev_priv->gtt_map))
		return -EINVAL;

	pg->gtt_phys_start = gtt_phys_start;
	pg->gtt_start = gtt_start;
	pg->gtt_pages = gtt_pages;
	pg->gatt_start = gatt_start;
	pg->gatt_pages = gatt_pages;
	dev_priv->gtt_mem = gtt_mem;
	return 0;
}

int psb_gtt_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct psb_gtt *pg = &dev_priv->gtt;
	int ret;

	mutex_init(&dev_priv->gtt_mutex);

	if (IS_TNC(dev) && !tnc_gtt_firmware_root(dev_priv)) {
		ret = tnc_gtt_own(dev_priv);
		if (ret)
			mutex_destroy(&dev_priv->gtt_mutex);
		return ret;
	}

	ret = psb_gtt_enable(dev_priv, &dev_priv->gmch_ctrl, &dev_priv->pge_ctl);
	if (ret)
		goto err_mutex_destroy;

	ret = psb_gtt_init_ranges(dev_priv, dev_priv->pge_ctl);
	if (ret)
		goto err_psb_gtt_disable;

	dev_priv->gtt_map = ioremap(pg->gtt_phys_start,
				(unsigned long)pg->gtt_pages << PAGE_SHIFT);
	if (!dev_priv->gtt_map) {
		dev_err(dev->dev, "Failure to map gtt.\n");
		ret = -ENOMEM;
		goto err_psb_gtt_disable;
	}

	psb_gtt_clear(dev_priv);

	return 0;

err_psb_gtt_disable:
	psb_gtt_disable(dev_priv, dev_priv->gmch_ctrl, dev_priv->pge_ctl);
err_mutex_destroy:
	mutex_destroy(&dev_priv->gtt_mutex);
	return ret;
}
