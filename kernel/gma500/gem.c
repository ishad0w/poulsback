// SPDX-License-Identifier: GPL-2.0-only
/*
 *  psb GEM interface
 *
 * Copyright (c) 2011, Intel Corporation.
 *
 * Authors: Alan Cox
 *
 * TODO:
 *	-	we need to work out if the MMU is relevant (eg for
 *		accelerated operations on a GEM object)
 */

#include <linux/pagemap.h>
#include <linux/string.h>

#include <asm/set_memory.h>

#include <drm/drm.h>
#include <drm/drm_print.h>
#include <drm/drm_vma_manager.h>

#include "gem.h"
#include "power.h"
#include "psb_drv.h"
#include <linux/module.h>
#include <linux/list.h>


/*
 * PSB GEM object
 */

static vm_fault_t psb_gem_fault(struct vm_fault *vmf);

static void psb_gem_free_object(struct drm_gem_object *obj)
{
	struct psb_gem_object *pobj = to_psb_gem_object(obj);
	bool put_module;

	pobj->poulsback_freeing = true;
	/* Undo the mmap pin if we are destroying the object */
	if (pobj->mmapping && !READ_ONCE(pobj->poulsback_held))
		psb_gem_unpin(pobj);
	if (READ_ONCE(pobj->poulsback_held) || (!pobj->stolen && (pobj->in_gart || pobj->pages))) {
		poulsback_gem_hold(pobj, -EBUSY);
		return;
	}
	drm_gem_object_release(obj);

	WARN_ON(pobj->in_gart && !pobj->stolen);

	release_resource(&pobj->resource);
	put_module = pobj->poulsback_put_after_free;
	kfree(pobj);
	if (put_module)
		module_put(THIS_MODULE);
}

static const struct vm_operations_struct psb_gem_vm_ops = {
	.fault = psb_gem_fault,
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

static const struct drm_gem_object_funcs psb_gem_object_funcs = {
	.free = psb_gem_free_object,
	.vm_ops = &psb_gem_vm_ops,
	.export = psb_gem_export,
	.mmap = psb_gem_mmap,
};

struct psb_gem_object *
psb_gem_create(struct drm_device *dev, u64 size, const char *name, bool stolen, u32 align)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct psb_gem_object *pobj;
	struct drm_gem_object *obj;
	int ret;

	size = roundup(size, PAGE_SIZE);

	pobj = kzalloc_obj(*pobj);
	if (!pobj)
		return ERR_PTR(-ENOMEM);
	obj = &pobj->base;
	INIT_LIST_HEAD(&pobj->poulsback_hold_link);

	/* GTT resource */

	ret = psb_gtt_allocate_resource(dev_priv, &pobj->resource, name, size, align, stolen,
					&pobj->offset);
	if (ret)
		goto err_kfree;

	if (stolen) {
		pobj->stolen = true;
		pobj->in_gart = 1;
	}

	/* GEM object */

	obj->funcs = &psb_gem_object_funcs;

	if (stolen) {
		drm_gem_private_object_init(dev, obj, size);
	} else {
		ret = drm_gem_object_init(dev, obj, size);
		if (ret)
			goto err_release_resource;

		/* Limit the object to 32-bit mappings */
		mapping_set_gfp_mask(obj->filp->f_mapping, GFP_KERNEL | __GFP_DMA32);
	}

	return pobj;

err_release_resource:
	release_resource(&pobj->resource);
err_kfree:
	kfree(pobj);
	return ERR_PTR(ret);
}

/**
 *	psb_gem_dumb_create	-	create a dumb buffer
 *	@file: our client file
 *	@dev: our device
 *	@args: the requested arguments copied from userspace
 *
 *	Allocate a buffer suitable for use for a frame buffer of the
 *	form described by user space. Give userspace a handle by which
 *	to reference it.
 */
int psb_gem_dumb_create(struct drm_file *file, struct drm_device *dev,
			struct drm_mode_create_dumb *args)
{
	u64 pitch, size;
	struct psb_gem_object *pobj;
	struct drm_gem_object *obj;
	u32 handle;
	int ret;

	/* DRM has checked the size without this rounding, which can pass 32 bits. */
	pitch = ALIGN((u64)args->width * DIV_ROUND_UP(args->bpp, 8), 64);
	size = ALIGN(pitch * args->height, PAGE_SIZE);
	if (!size || size > U32_MAX)
		return -EINVAL;

	pobj = psb_gem_create(dev, size, "gem", false, PAGE_SIZE);
	if (IS_ERR(pobj))
		return PTR_ERR(pobj);
	obj = &pobj->base;

	ret = drm_gem_handle_create(file, obj, &handle);
	if (ret)
		goto err_drm_gem_object_put;

	drm_gem_object_put(obj);

	args->pitch = pitch;
	args->size = size;
	args->handle = handle;

	return 0;

err_drm_gem_object_put:
	drm_gem_object_put(obj);
	return ret;
}

/**
 *	psb_gem_fault		-	pagefault handler for GEM objects
 *	@vmf: fault detail
 *
 *	Invoked when a fault occurs on an mmap of a GEM managed area. GEM
 *	does most of the work for us including the actual map/unmap calls
 *	but we need to do the actual page work.
 *
 *	This code eventually needs to handle faulting objects in and out
 *	of the GTT and repacking it when we run out of space. We can put
 *	that off for now and for our simple uses
 *
 *	The VMA was set up by GEM. In doing so it also ensured that the
 *	vma->vm_private_data points to the GEM object that is backing this
 *	mapping.
 */
static vm_fault_t psb_gem_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct drm_gem_object *obj;
	struct psb_gem_object *pobj;
	int err;
	vm_fault_t ret;
	unsigned long pfn;
	pgoff_t page_offset;
	struct drm_device *dev;
	struct drm_psb_private *dev_priv;

	obj = vma->vm_private_data;	/* GEM object */
	dev = obj->dev;
	dev_priv = to_drm_psb_private(dev);

	pobj = to_psb_gem_object(obj);

	/* Make sure we don't parallel update on a fault, nor move or remove
	   something from beneath our feet */
	mutex_lock(&dev_priv->mmap_mutex);

	/* For now the mmap pins the object and it stays pinned. As things
	   stand that will do us no harm */
	if (pobj->mmapping == 0) {
		err = psb_gem_pin(pobj);
		/* The Oak Trail overlay's display cycle closes the gate for a
		 * moment: resume the client after it (it faults again) rather
		 * than kill it. A held object's refusal stays SIGBUS. A kernel
		 * access with a signal pending faults again at once until the
		 * cycle ends (bounded by the panel's cycle delay). */
		if (err == -EBUSY && !READ_ONCE(pobj->poulsback_held)) {
			mutex_unlock(&dev_priv->mmap_mutex);
			if (gma_display_cycle_wait(dev) != -EBUSY)
				return VM_FAULT_NOPAGE;
			mutex_lock(&dev_priv->mmap_mutex);
		}
		if (err < 0) {
			dev_err(dev->dev, "gma500: pin failed: %d\n", err);
			ret = vmf_error(err);
			goto fail;
		}
		pobj->mmapping = 1;
	}

	/* From the object's start, not the VMA's: that one moves when the
	 * client unmaps or reprotects the front of its map. */
	page_offset = vmf->pgoff - drm_vma_node_start(&obj->vma_node);

	/* CPU view of the page, don't go via the GART for CPU writes */
	if (pobj->stolen)
		pfn = ((dev_priv->stolen_base + pobj->offset) >> PAGE_SHIFT) + page_offset;
	else
		pfn = page_to_pfn(pobj->pages[page_offset]);
	ret = vmf_insert_pfn(vma, vmf->address, pfn);
fail:
	mutex_unlock(&dev_priv->mmap_mutex);

	return ret;
}

/*
 * Memory management
 */

/* Insert vram stolen pages into the GTT. */
static void psb_gem_mm_populate_stolen(struct drm_psb_private *pdev)
{
	struct drm_device *dev = &pdev->dev;
	unsigned int pfn_base;
	unsigned int i, num_pages;
	uint32_t pte;

	pfn_base = pdev->stolen_base >> PAGE_SHIFT;
	num_pages = pdev->vram_stolen_size >> PAGE_SHIFT;

	drm_dbg(dev, "Set up %u stolen pages starting at 0x%08x, GTT offset %dK\n",
		num_pages, pfn_base << PAGE_SHIFT, 0);

	for (i = 0; i < num_pages; ++i) {
		pte = psb_gtt_mask_pte(pfn_base + i, PSB_MMU_CACHED_MEMORY);
		iowrite32(pte, pdev->gtt_map + i);
	}

	(void)ioread32(pdev->gtt_map + i - 1);
}

int psb_gem_mm_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	unsigned long stolen_size, vram_stolen_size;
	struct psb_gtt *pg;
	u32 stolen_base;
	int ret;

	mutex_init(&dev_priv->mmap_mutex);

	pg = &dev_priv->gtt;

	/* HW-TNC-005: a table the driver owns has no stolen memory behind it. */
	if (dev_priv->tnc_gtt_table) {
		pg->stolen_size = 0;
		dev_priv->vram_stolen_size = 0;
		return 0;
	}

	/* Stolen memory runs from BSM to the page below the GTT root, and its
	 * PTEs fill the aperture from entry 0 (psb_gem_mm_populate_stolen). A
	 * failed read, a base that is zero or off a page, or a span that is
	 * empty, inverted or wider than the aperture psb_gtt_init validated is
	 * refused before anything is mapped or written. */
	ret = pcibios_err_to_errno(pci_read_config_dword(pdev, PSB_BSM, &stolen_base));
	if (ret)
		goto err_mutex_destroy;
	if (!stolen_base || (stolen_base & ~PAGE_MASK) ||
	    (u64)stolen_base + 2 * PAGE_SIZE > pg->gtt_phys_start ||
	    (pg->gtt_phys_start - stolen_base - PAGE_SIZE) >> PAGE_SHIFT > pg->gatt_pages) {
		dev_err(dev->dev, "Invalid stolen memory base 0x%x below GTT root 0x%x\n",
			stolen_base, pg->gtt_phys_start);
		ret = -EINVAL;
		goto err_mutex_destroy;
	}
	dev_priv->stolen_base = stolen_base;
	vram_stolen_size = pg->gtt_phys_start - dev_priv->stolen_base - PAGE_SIZE;

	stolen_size = vram_stolen_size;

	dev_dbg(dev->dev, "Stolen memory base 0x%x, size %luK\n",
		dev_priv->stolen_base, vram_stolen_size / 1024);

	pg->stolen_size = stolen_size;
	dev_priv->vram_stolen_size = vram_stolen_size;

	dev_priv->vram_addr = ioremap_wc(dev_priv->stolen_base, stolen_size);
	if (!dev_priv->vram_addr) {
		dev_err(dev->dev, "Failure to map stolen base.\n");
		ret = -ENOMEM;
		goto err_mutex_destroy;
	}

	psb_gem_mm_populate_stolen(dev_priv);

	return 0;

err_mutex_destroy:
	mutex_destroy(&dev_priv->mmap_mutex);
	return ret;
}

void psb_gem_mm_fini(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	iounmap(dev_priv->vram_addr);

	mutex_destroy(&dev_priv->mmap_mutex);
}
