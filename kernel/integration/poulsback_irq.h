/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2007, Intel Corporation.
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* The interrupt route across sleep, and the status register of a pipe. */
#ifndef POULSBACK_IRQ_H
#define POULSBACK_IRQ_H

#include <linux/bug.h>
#include <linux/types.h>

#include "psb_drv.h"
#include "psb_intel_reg.h"

static inline u32 gma_pipestat(int pipe)
{
	if (pipe == 0)
		return PIPEASTAT;
	if (pipe == 1)
		return PIPEBSTAT;
	if (pipe == 2)
		return PIPECSTAT;
	BUG();
}

void gma_irq_route(struct drm_psb_private *dev_priv);
/* No handler work from here on, until the route is unsealed or published. */
void gma_irq_seal(struct drm_device *dev);
/* A HOLD exit's seal: the same exclusion, named for its call sites. */
static inline void gma_irq_hold(struct drm_device *dev)
{
	gma_irq_seal(dev);
}
/* False: a vblank waits to be turned off, and MMIO is not safe or the route did not take it. */
bool gma_irq_unseal(struct drm_device *dev, bool mmio_safe);
int gma_irq_mask(struct drm_device *dev);
int gma_irq_publish(struct drm_device *dev);
void gma_irq_free(struct drm_device *dev);

#endif
