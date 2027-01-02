// SPDX-License-Identifier: GPL-2.0-only
/*
 *  psb GEM interface
 *
 * Copyright (c) 2011, Intel Corporation.
 *
 * Authors: Alan Cox
 */
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* A gma500 GEM object's pins in the display's GTT, its export and its CPU map
 * (docs/internals/kernel/memory.md). */
#include "poulsback_gem_object.h"

#include <linux/dma-resv.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/module.h>

#include <drm/drm_print.h>
#include <drm/drm_vma_manager.h>

#include "gem.h"
#include "poulsback_bo.h"
#include "poulsback_compat.h"
#include "poulsback_display.h"
#include "poulsback_errsite.h"
#include "psb_drv.h"
#include "poulsback_source_epoch.h"

/* DISPLAY: a display owner's pin of the legacy framebuffer it replaces,
 * counted under the pin's own reservation hold, so another
 * caller's unpin never meets the pin without its count. */
static int psb_gem_pin_for(struct psb_gem_object *pobj, bool display)
{
	struct drm_gem_object *obj = &pobj->base;
	struct drm_device *dev = obj->dev;
	struct page **pages;
	unsigned int npages;
	int ret;
	bool put_pages_ref = false;
	bool published = false;

	if (READ_ONCE(pobj->poulsback_held))
		return -EBUSY;
	ret = gma_display_get(dev);
	if (ret)
		return ret;
	ret = poulsback_epoch_external_begin(dev);
	if (ret)
		goto put_display;
	ret = dma_resv_lock(obj->resv, NULL);
	if (drm_WARN_ONCE(dev, ret, "dma_resv_lock() failed, ret=%d\n", ret))
		goto end_epoch;

	if (READ_ONCE(pobj->poulsback_held)) {
		ret = -EBUSY;
		goto unlock;
	}
	if (pobj->in_gart || pobj->stolen) {
		if (!pobj->stolen && (!pobj->pages || !pobj->poulsback_pages_module_ref)) {
			ret = -ESTALE;
			poulsback_gem_hold_locked(pobj, ret);
			goto unlock;
		}
		goto out; /* already mapped */
	}

	/* A mapped nonstolen page array pins this module before the first PAT
	 * or GTT writer, through every pin and uncertain final release. */
	if (!try_module_get(THIS_MODULE)) {
		ret = -ENODEV;
		goto unlock;
	}
	pobj->poulsback_pages_module_ref = true;
	pages = drm_gem_get_pages(obj);
	if (IS_ERR(pages)) {
		ret = PTR_ERR(pages);
		pobj->poulsback_pages_module_ref = false;
		put_pages_ref = true;
		goto unlock;
	}

	npages = obj->size / PAGE_SIZE;

	/* A partial cache change or insertion owns the entire original page
	 * array until an independently proven cleanup. Never free on errno. */
	pobj->pages = pages;
	ret = poulsback_set_pages(pages, npages, set_pages_array_wc);
	if (ret) {
		poulsback_gem_hold_locked(pobj, ret);
		goto unlock;
	}

	/* Display uses the GTT only; SGX context0 never aliases the object.
	 * Each group is gated on a loss-free source; a refusal
	 * holds the pages, whatever part of them the GTT maps. */
	ret = poulsback_display_gtt_store(dev, 0, 0, &pobj->resource, pages, NULL);
	if (ret) {
		poulsback_gem_hold_locked(pobj, ret);
		goto unlock;
	}
	/* The binding owns this admission through its last unpin. */
	published = true;
	gma_display_bind(dev);

out:
	if (pobj->in_gart == INT_MAX) {
		ret = -EOVERFLOW;
		goto unlock;
	}
	++pobj->in_gart;
	if (display)
		pobj->poulsback_display_pins++;

unlock:
	dma_resv_unlock(obj->resv);
end_epoch:
	WARN_ON(poulsback_epoch_external_end(dev));
put_display:
	if (!published)
		gma_display_put(dev);
	if (put_pages_ref)
		module_put(THIS_MODULE);
	return ret;
}

int psb_gem_pin(struct psb_gem_object *pobj)
{
	return psb_gem_pin_for(pobj, false);
}

int psb_gem_display_pin(struct psb_gem_object *pobj)
{
	return psb_gem_pin_for(pobj, true);
}

/* DISPLAY: the display owner's unpin, whose count drops under the same hold. */
static void psb_gem_unpin_for(struct psb_gem_object *pobj, bool display)
{
	struct drm_gem_object *obj = &pobj->base;
	struct drm_device *dev = obj->dev;
	unsigned long npages;
	int ret;
	bool put_pages_ref = false;
	bool removed = false;

	if (READ_ONCE(pobj->poulsback_held))
		return;
	ret = poulsback_epoch_external_begin(dev);
	if (ret) {
		poulsback_gem_hold(pobj, ret);
		return;
	}
	ret = dma_resv_lock(obj->resv, NULL);
	if (drm_WARN_ONCE(dev, ret, "dma_resv_lock() failed, ret=%d\n", ret)) {
		poulsback_gem_hold(pobj, ret);
		WARN_ON(poulsback_epoch_external_end(dev));
		return;
	}
	if (READ_ONCE(pobj->poulsback_held))
		goto out;
	if (WARN_ON(!pobj->in_gart)) {
		poulsback_gem_hold_locked(pobj, -EINVAL);
		goto out;
	}
	if (!pobj->stolen && (!pobj->pages || !pobj->poulsback_pages_module_ref)) {
		poulsback_gem_hold_locked(pobj, -ESTALE);
		goto out;
	}
	/* Another caller's unpin never consumes a display owner's pin. */
	if (display ? pobj->poulsback_display_pins <= 0
		    : pobj->in_gart <= pobj->poulsback_display_pins) {
		poulsback_gem_hold_locked(pobj, -EBUSY);
		goto out;
	}
	if (display)
		pobj->poulsback_display_pins--;

	--pobj->in_gart;

	if (pobj->in_gart || pobj->stolen)
		goto out;

	npages = obj->size / PAGE_SIZE;

	/* A drained removal's teardown still unmaps; any other loss holds. */
	ret = poulsback_display_gtt_store(dev, 0, POULSBACK_EPOCH_REMOVE, &pobj->resource, NULL,
					  NULL);
	if (ret) {
		poulsback_gem_hold_locked(pobj, ret);
		goto out;
	}

	/* Reset caching flags */
	ret = poulsback_set_pages(pobj->pages, npages, set_pages_array_wb);
	if (ret) {
		poulsback_gem_hold_locked(pobj, ret);
		goto out;
	}

	drm_gem_put_pages(obj, pobj->pages, true, false);
	pobj->pages = NULL;
	pobj->poulsback_pages_module_ref = false;
	removed = true;
	if (pobj->poulsback_freeing)
		pobj->poulsback_put_after_free = true;
	else
		put_pages_ref = true;

out:
	dma_resv_unlock(obj->resv);
	WARN_ON(poulsback_epoch_external_end(dev));
	if (removed)
		gma_display_unbind(dev);
	if (put_pages_ref)
		module_put(THIS_MODULE);
}

void psb_gem_unpin(struct psb_gem_object *pobj)
{
	psb_gem_unpin_for(pobj, false);
}

void psb_gem_display_unpin(struct psb_gem_object *pobj)
{
	psb_gem_unpin_for(pobj, true);
}

/* A page-backed object exports for this device's import and mmap only
 * (poulsback_prime_export_legacy); stolen memory never leaves as a dma-buf: its
 * export stops here, before any dma-buf or fd exists. Its handle can still be
 * mapped (GETFB and MAP_DUMB of the console, by the display's master). */
struct dma_buf *psb_gem_export(struct drm_gem_object *obj, int flags)
{
	if (to_psb_gem_object(obj)->stolen)
		return ERR_PTR(POULSBACK_REFUSE(-EOPNOTSUPP));
	return poulsback_prime_export_legacy(obj, flags);
}

/* The dumb map offset and a dma-buf map both land here: shared maps from the
 * object's first page only. psb_gem_fault counts pages from the fake offset,
 * which MAP_DUMB or the export made before and which then stays, and a PFN map
 * cannot be copy-on-write (vmf_insert_pfn's BUG_ON, under mmap_mutex). */
int psb_gem_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	if (vma_is_cow_mapping(vma) || vma->vm_pgoff != drm_vma_node_start(&obj->vma_node))
		return POULSBACK_REFUSE(-EINVAL);
	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_page_prot = pgprot_writecombine(vm_get_page_prot(vma->vm_flags));
	vma->vm_page_prot = pgprot_decrypted(vma->vm_page_prot);
	return 0;
}
