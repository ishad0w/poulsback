/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2007, Intel Corporation.
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* The interrupt route across sleep, and the register and flag of a pipe's vblank. */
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

/* The IIR bit that carries a pipe's vblank. Oak Trail and Tunnel Creek route
 * pipe B's PIPEBSTAT through the pipe event bit 4; the VSYNC bit 5 does not
 * rise with its output on (HW-GMA600-013, HW-TNC-009). */
static inline u32 gma_vblank_flag(struct drm_device *dev, unsigned int pipe)
{
	if (pipe == 0)
		return _PSB_VSYNC_PIPEA_FLAG;
	if (pipe == 1)
		return IS_MRST(dev) ? _MDFLD_PIPEB_EVENT_FLAG : _PSB_VSYNC_PIPEB_FLAG;
	return 0;
}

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
