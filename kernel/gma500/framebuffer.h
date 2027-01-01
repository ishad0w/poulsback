/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2008-2011, Intel Corporation
 *
 * Authors:
 *      Eric Anholt <eric@anholt.net>
 */

#ifndef _FRAMEBUFFER_H_
#define _FRAMEBUFFER_H_

#include "psb_drv.h"

extern int gma_connector_clones(struct drm_device *dev, int type_mask);
/* Exact private legacy type identity; no reference, pin or display authority. */
bool psb_framebuffer_is_legacy(const struct drm_framebuffer *fb);

#endif
