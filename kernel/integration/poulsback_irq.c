// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2007, Intel Corporation.
 * All Rights Reserved.
 *
 * Intel funded Tungsten Graphics (http://www.tungstengraphics.com) to
 * develop this driver.
 *
 **************************************************************************/
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The interrupt route across sleep: sealed, masked, and published again. */
#include "poulsback_irq.h"

#include <linux/interrupt.h>
#include <linux/pci.h>

#include "poulsback_errsite.h"
#include "poulsback_sgx.h"
#include "poulsback_video.h"

/* Firmware may have restored the VDC route. Mask it before restoring SGX. */
int gma_irq_mask(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long flags;
	u32 enabled;

	spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
	PSB_WVDC32(0xFFFFFFFF, PSB_INT_MASK_R);
	PSB_WVDC32(0, PSB_INT_ENABLE_R);
	enabled = PSB_RVDC32(PSB_INT_ENABLE_R);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
	return enabled ? POULSBACK_ERRSITE(-EIO) : 0;
}

/* Replay timer disables only while the caller has validated live MMIO. */
static void gma_irq_reconcile_vblank(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned int i;

	for (i = 0; i < dev->num_crtcs; i++) {
		u32 reg, enabled;

		if (!(dev_priv->poulsback_vblank_disable_pending & BIT(i)))
			continue;
		dev_priv->vdc_irq_mask &= ~dev_priv->ops->vblank_irq[i];
		reg = gma_pipestat(i);
		enabled = PSB_RVDC32(reg) & 0x7fff0000U;
		PSB_WVDC32(enabled & ~PIPE_VBLANK_INTERRUPT_ENABLE, reg);
		dev_priv->pipestat[i] &= ~PIPE_VBLANK_INTERRUPT_ENABLE;
	}
	dev_priv->poulsback_vblank_disable_pending = 0;
}

/* vdc_irq_mask in the display controller's mask and enable. Under irqmask_lock. */
void gma_irq_route(struct drm_psb_private *dev_priv)
{
	PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
	PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
}

/* Opens the sources of vdc_irq_mask; false when they do not read back. Under
 * irqmask_lock. */
static bool gma_irq_open_route(struct drm_psb_private *dev_priv)
{
	u32 route_mask, route_enable;

	gma_irq_route(dev_priv);
	route_mask = PSB_RVDC32(PSB_INT_MASK_R);
	route_enable = PSB_RVDC32(PSB_INT_ENABLE_R);
	return route_enable != ~0U && !(route_mask & dev_priv->vdc_irq_mask) &&
	       route_enable == dev_priv->vdc_irq_mask;
}

/* The handler and its SGX register owner are ready. In-flight shared IRQs
 * see both this publication and the accessible register state under the lock. */
int gma_irq_publish(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long flags;
	unsigned int i;
	bool sgx_route, msvdx_route;

	spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
	gma_irq_reconcile_vblank(dev);
	for (i = 0; i < dev->num_crtcs; i++) {
		u32 reg, enabled;

		if (!(dev_priv->pipestat[i] & PIPE_LEGACY_BLC_EVENT_ENABLE))
			continue;
		reg = gma_pipestat(i);
		enabled = PSB_RVDC32(reg) & 0x7fff0000U;
		/* The lower status half is write-one-to-clear. */
		PSB_WVDC32(enabled | PIPE_LEGACY_BLC_EVENT_ENABLE, reg);
	}
	if (!gma_irq_open_route(dev_priv)) {
		spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
		return POULSBACK_ERRSITE(-EIO);
	}
	sgx_route = dev_priv->vdc_irq_mask & _PSB_IRQ_SGX_FLAG;
	msvdx_route = dev_priv->vdc_irq_mask & _PSB_IRQ_MSVDX_FLAG;
	WRITE_ONCE(dev_priv->poulsback_sleeping, false);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
	/* An SGX event raised while the route was masked (the MK init's SW_EVENT
	 * at resume) may not have latched in INT_IDENTITY_R and keeps the SGX
	 * output asserted, so no later event would latch. Service what is pending
	 * once, after the route opened: anything raised later latches as usual,
	 * and a latched bit only finds its events already acknowledged. */
	if (sgx_route)
		poulsback_sgx_service(dev);
	/* The same for MSVDX: a resume reload sets the unit's interrupt enable
	 * while this route is still masked (poulsback_video.c, video_open_route). */
	if (msvdx_route)
		poulsback_video_route_opened(dev);
	return 0;
}

/* The PM source is drained, or an unknown preflight cannot mask the device:
 * exclude new handler work and wait for any handler already in flight, with
 * no register access and the MSI kept, before validating live power/decode
 * state. */
void gma_irq_seal(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	unsigned long flags;

	spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
	WRITE_ONCE(dev_priv->poulsback_sleeping, true);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
	if (dev_priv->irq_enabled)
		synchronize_irq(pdev->irq);
}

bool gma_irq_unseal(struct drm_device *dev, bool mmio_safe)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long flags;

	spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
	if (dev_priv->poulsback_vblank_disable_pending && !mmio_safe) {
		spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
		return false;
	}
	if (dev_priv->poulsback_vblank_disable_pending) {
		gma_irq_reconcile_vblank(dev);
		if (!gma_irq_open_route(dev_priv)) {
			spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
			return false;
		}
	}
	WRITE_ONCE(dev_priv->poulsback_sleeping, false);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
	return true;
}

/* A failed resume has a masked route. Free it without GPU register access. */
void gma_irq_free(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pdev = to_pci_dev(dev->dev);

	if (!dev_priv->irq_enabled)
		return;
	free_irq(pdev->irq, dev);
	dev_priv->irq_enabled = false;
	if (dev_priv->use_msi)
		pci_disable_msi(pdev);
}
