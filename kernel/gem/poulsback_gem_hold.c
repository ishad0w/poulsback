// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* Keeps a whole gma500 GEM object for good, GTT reservation and page array included. A zero GEM
 * kref is not resurrected: the final free keeps the allocation itself; a live object gains a
 * kref. */
#include "gem.h"
#include "sgx535_source_epoch.h"

#include <drm/drm_drv.h>
#include <linux/dma-resv.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>

static LIST_HEAD(poulsback_gem_holds);
static DEFINE_MUTEX(poulsback_gem_holds_lock);

/* Under the reservation lock of pin and unpin, which guards the page array and its module
 * reference. Never takes the admission lock: a failed admission has already dropped it. */
void poulsback_gem_hold_locked(struct psb_gem_object *pobj, int error)
{
	struct drm_device *dev = pobj->base.dev;
	bool live;

	dma_resv_assert_held(pobj->base.resv);
	mutex_lock(&poulsback_gem_holds_lock);
	if (!pobj->poulsback_held) {
		WRITE_ONCE(pobj->poulsback_held, true);
		/* A published nonstolen page array already owns a module reference: it is transferred, never
		 * taken anew after a cache or PTE failure. The object of a refused stolen admission takes its
		 * own; without one the module text is not pinned for the object, and the message says so. */
		if (pobj->poulsback_pages_module_ref || pobj->poulsback_put_after_free) {
			pobj->poulsback_pages_module_ref = false;
			pobj->poulsback_put_after_free = false;
			pobj->poulsback_module_ref = true;
		} else {
			pobj->poulsback_module_ref = try_module_get(THIS_MODULE);
		}
		drm_dev_get(dev);
		live = kref_get_unless_zero(&pobj->base.refcount);
		list_add_tail(&pobj->poulsback_hold_link, &poulsback_gem_holds);
		dev_err(dev->dev,
			"poulsback: legacy GEM retained, error=%d pins=%d module=%u live=%u\n",
			error, READ_ONCE(pobj->in_gart), pobj->poulsback_module_ref, live);
	}
	mutex_unlock(&poulsback_gem_holds_lock);
	/* The loss refuses every later external finalize (gma500's GEM, GTT and plane writers), not the
	 * engine's claim; the held object (psb_gem_retained) also bars system sleep and teardown. No
	 * device operation or IRQ source lock is taken while the mutex is held. */
	sgx535_epoch_lost(dev, SGX535_EPOCH_FAULT);
}

void poulsback_gem_hold(struct psb_gem_object *pobj, int error)
{
	/* Not interruptible and without a context: this lock cannot fail. */
	dma_resv_lock(pobj->base.resv, NULL);
	poulsback_gem_hold_locked(pobj, error);
	dma_resv_unlock(pobj->base.resv);
}

bool psb_gem_retained(struct drm_device *dev)
{
	struct psb_gem_object *pobj;
	bool retained = false;

	mutex_lock(&poulsback_gem_holds_lock);
	list_for_each_entry(pobj, &poulsback_gem_holds, poulsback_hold_link)
	{
		retained |= pobj->base.dev == dev;
	}
	mutex_unlock(&poulsback_gem_holds_lock);
	return retained;
}
