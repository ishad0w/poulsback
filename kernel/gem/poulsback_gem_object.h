/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2011, Intel Corporation.
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* A gma500 GEM object's display pins, export and CPU map; gem.h declares the plain pins. */
#ifndef POULSBACK_GEM_OBJECT_H
#define POULSBACK_GEM_OBJECT_H

#include <linux/types.h>

struct dma_buf;
struct drm_gem_object;
struct psb_gem_object;
struct vm_area_struct;

/* A display owner's pin: no other unpin consumes it. */
int psb_gem_display_pin(struct psb_gem_object *pobj);
void psb_gem_display_unpin(struct psb_gem_object *pobj);
/* The object's callbacks. */
struct dma_buf *psb_gem_export(struct drm_gem_object *obj, int flags);
int psb_gem_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma);

#endif
