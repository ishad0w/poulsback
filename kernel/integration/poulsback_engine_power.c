// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2007-2011, Intel Corporation.
 * All Rights Reserved.
 * Copyright (c) 2008, Tungsten Graphics, Inc. Cedar Park, TX., USA.
 * All Rights Reserved.
 *
 **************************************************************************/
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* Both engines' interrupt route and power. */
#include "poulsback_engine_power.h"

#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/spinlock.h>

#include "poulsback_irq.h"
#include "poulsback_sgx.h"
#include "psb_drv.h"
#include "psb_reg.h"

/* An engine's interrupt FLAG in the display controller's mask and enable
 * registers. SEALED: written during a sealed sleep too. Under the island lock
 * first: an overlay display island cycle holds it while the display island is
 * off and while it routes the engines again. */
static void psb_engine_irq(struct drm_psb_private *dev_priv, u32 flag, bool on, bool sealed)
{
	unsigned long flags;

	mutex_lock(&dev_priv->poulsback_island_lock);
	spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
	if (on)
		dev_priv->vdc_irq_mask |= flag;
	else
		dev_priv->vdc_irq_mask &= ~flag;
	if (sealed || !dev_priv->poulsback_sleeping) {
		gma_irq_route(dev_priv);
		/* A latched bit would otherwise stay: the handler no longer clears it. */
		if (!on)
			PSB_WVDC32(flag, PSB_INT_IDENTITY_R);
		(void)PSB_RVDC32(PSB_INT_ENABLE_R);
	}
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
	mutex_unlock(&dev_priv->poulsback_island_lock);
}

/* The SGX's interrupt; it is dropped before the graphics island is cut. */
static void psb_sgx_irq(struct drm_psb_private *dev_priv, bool on)
{
	psb_engine_irq(dev_priv, _PSB_IRQ_SGX_FLAG, on, true);
}

int psb_sgx_restore(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int ret;

	ret = dev_priv->ops->sgx_power ? dev_priv->ops->sgx_power(dev, true) : 0;
	if (ret)
		return ret;
	poulsback_sgx_reset(dev);
	poulsback_sgx_bases(dev);
	return 0;
}

/* The engine's idle power-down (docs/internals/kernel/engine.md), after its
 * power-down writes or before it programs again. Off masks the SGX
 * interrupt, waits out a handler in flight, then lets the chip cut the
 * graphics island (Oak Trail with its APM port; Poulsbo and
 * Tunnel Creek have none, and their idle power-down never runs). On restores the
 * island, the clock gating and the state probe established (BIF, reset,
 * requester bases, context 0) and unmasks the interrupt. */
int psb_sgx_power(struct drm_device *dev, bool on)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	int ret;

	if (!on) {
		psb_sgx_irq(dev_priv, false);
		synchronize_irq(to_pci_dev(dev->dev)->irq);
		return dev_priv->ops->sgx_power ? dev_priv->ops->sgx_power(dev, false) : 0;
	}
	ret = psb_sgx_restore(dev);
	if (!ret)
		psb_sgx_irq(dev_priv, true);
	return ret;
}

/* Whether psb_sgx_power cuts a power island (the engine's default delay). */
bool psb_sgx_has_island(struct drm_device *dev)
{
	return to_drm_psb_private(dev)->apm_base;
}

/* The island alone, for an SGX that is deinitialised: the engine's CPU hotplug
 * hold powers it while a CPU is offline (no programming, no interrupt). */
int psb_sgx_island(struct drm_device *dev, bool on)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	return dev_priv->ops->sgx_power ? dev_priv->ops->sgx_power(dev, on) : 0;
}

/* The MSVDX's interrupt; a sealed sleep keeps the registers (gma_irq_publish
 * opens the route after resume). */
void psb_msvdx_irq(struct drm_psb_private *dev_priv, bool on)
{
	psb_engine_irq(dev_priv, _PSB_IRQ_MSVDX_FLAG, on, false);
}

int psb_msvdx_power(struct drm_device *dev, bool on)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	return dev_priv->ops->msvdx_power ? dev_priv->ops->msvdx_power(dev, on) : 0;
}
