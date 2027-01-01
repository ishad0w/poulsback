/* SPDX-License-Identifier: GPL-2.0-only */
/**************************************************************************
 * Copyright (c) 2014 Patrik Jakobsson
 * All Rights Reserved.
 *
 **************************************************************************/

#ifndef _GEM_H
#define _GEM_H

#include <linux/kernel.h>
#include <linux/list.h>

#include <drm/drm_gem.h>

#include "poulsback_gem_object.h"

struct drm_device;

/*
 * PSB GEM object
 */

struct psb_gem_object {
	struct drm_gem_object base;

	struct resource resource;	/* GTT resource for our allocation */
	u32 offset;			/* GTT offset of our object */
	int in_gart;			/* Currently in the GART (ref ct) */
	bool stolen;			/* Backed from stolen RAM */
	bool mmapping;			/* Is mmappable */
	struct page **pages;		/* Backing pages if present */
	struct list_head poulsback_hold_link;
	bool poulsback_held, poulsback_pages_module_ref, poulsback_freeing, poulsback_put_after_free;
	int poulsback_display_pins; /* in_gart counts display owners hold */
};

static inline struct psb_gem_object *to_psb_gem_object(struct drm_gem_object *obj)
{
	return container_of(obj, struct psb_gem_object, base);
}

struct psb_gem_object *
psb_gem_create(struct drm_device *dev, u64 size, const char *name, bool stolen, u32 align);

int psb_gem_pin(struct psb_gem_object *pobj);
void psb_gem_unpin(struct psb_gem_object *pobj);
/* Keep the object for good after ERROR (poulsback_gem_hold.c); _locked: under its reservation. */
void poulsback_gem_hold(struct psb_gem_object *pobj, int error);
void poulsback_gem_hold_locked(struct psb_gem_object *pobj, int error);
bool psb_gem_retained(struct drm_device *dev);

/*
 * Memory management
 */

int psb_gem_mm_init(struct drm_device *dev);
void psb_gem_mm_fini(struct drm_device *dev);

#endif
