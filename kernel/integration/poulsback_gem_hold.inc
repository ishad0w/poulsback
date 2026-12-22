// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* Keeps a whole gma500 GEM object for good, GTT reservation and page array included. A zero GEM
 * kref is not resurrected: the final free keeps the allocation itself; a live object gains a
 * kref. */
#include "poulsback_errsite.h"
#include <drm/drm_drv.h>
static LIST_HEAD(poulsback_gem_holds);
static DEFINE_MUTEX(poulsback_gem_holds_lock);
static int poulsback_gem_hold_record(struct psb_gem_object *pobj, int error,
				     bool transfer_pages_ref)
{
	struct drm_device *dev = pobj->base.dev;
	bool live;
	int ret = 0;
	mutex_lock(&poulsback_gem_holds_lock);
	if (!pobj->poulsback_held) {
		WRITE_ONCE(pobj->poulsback_held, true);
		/* A published nonstolen page array already owns a module reference: it is transferred, never
		 * taken anew after a cache or PTE failure. The object of a refused stolen admission takes its
		 * own. */
		if (transfer_pages_ref &&
		    (pobj->poulsback_pages_module_ref || pobj->poulsback_put_after_free)) {
			pobj->poulsback_pages_module_ref = false;
			pobj->poulsback_put_after_free = false;
			pobj->poulsback_module_ref = true;
		} else {
			pobj->poulsback_module_ref = try_module_get(THIS_MODULE);
			if (!pobj->poulsback_module_ref)
				ret = POULSBACK_ERRSITE(-ENODEV);
		}
		drm_dev_get(dev);
		live = kref_get_unless_zero(&pobj->base.refcount);
		list_add_tail(&pobj->poulsback_hold_link, &poulsback_gem_holds);
		dev_err(dev->dev,
			"poulsback: legacy GEM retained, error=%d pins=%d module=%u live=%u\n",
			error, READ_ONCE(pobj->in_gart), pobj->poulsback_module_ref, live);
	} else if (!pobj->poulsback_module_ref) {
		ret = POULSBACK_ERRSITE(-ENODEV);
	}
	mutex_unlock(&poulsback_gem_holds_lock);
	/* The loss refuses every later external finalize (gma500's GEM, GTT and MMU writers), not the
	 * engine's claim; the held object (psb_gem_retained) also bars system sleep and teardown. No
	 * device operation or IRQ source lock is taken while the mutex is held. */
	sgx535_epoch_lost(dev, SGX535_EPOCH_FAULT);
	/* Nonzero when no module reference was obtained: the module text is then not pinned for the
	 * object. */
	return ret;
}
/* Reads and transfers the page and module ownership only under the reservation lock of pin and
 * unpin. Never takes the admission lock: a failed admission has already dropped it. */
static int poulsback_gem_hold_locked(struct psb_gem_object *pobj, int error)
{
	dma_resv_assert_held(pobj->base.resv);
	return poulsback_gem_hold_record(pobj, error, true);
}
static int poulsback_gem_hold(struct psb_gem_object *pobj, int error)
{
	int ret = dma_resv_lock(pobj->base.resv, NULL);
	if (ret) {
		/* Not expected from a noninterruptible lock without a context. The object is kept without reading
		 * the page array's reference, which stays with the array; a module reference of its own is
		 * attempted. */
		(void)poulsback_gem_hold_record(pobj, error, false);
		return ret;
	}
	ret = poulsback_gem_hold_locked(pobj, error);
	dma_resv_unlock(pobj->base.resv);
	return ret;
}
bool psb_gem_retained(struct drm_device *dev)
{
	struct psb_gem_object *pobj;
	bool retained = false;
	mutex_lock(&poulsback_gem_holds_lock);
	list_for_each_entry(pobj, &poulsback_gem_holds,
			    poulsback_hold_link) if (pobj->base.dev == dev)
	{
		retained = true;
		break;
	}
	mutex_unlock(&poulsback_gem_holds_lock);
	return retained;
}
