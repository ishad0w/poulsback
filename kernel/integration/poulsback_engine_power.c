// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2007-2011, Intel Corporation.
 * All Rights Reserved.
 * Copyright (c) 2008, Tungsten Graphics, Inc. Cedar Park, TX., USA.
 * All Rights Reserved.
 *
 **************************************************************************/
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The SGX's reset, and both engines' interrupt route and power. */
#include "poulsback_engine_power.h"

#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/spinlock.h>

#include <drm/drm_print.h>

#include "poulsback_vm_layout.h"
#include "psb_drv.h"
#include "psb_reg.h"

/**
 *	psb_spank		-	reset the 2D engine
 *	@dev_priv: our PSB DRM device
 *
 *	Soft reset the graphics engine and then reload the necessary registers.
 */
static void psb_spank(struct drm_psb_private *dev_priv)
{
	u32 ctrl = PSB_RSGX32(PSB_CR_BIF_CTRL) & ~_PSB_CB_CTRL_CLEAR_FAULT;
	u32 fault;

	/* HW-BOOT-005: the BIF pauses before the soft reset, and a fault still
	 * pending is cleared while it is paused (revision 121). Each hold is
	 * 10 us, twice the time of 1000 core clocks at 200 MHz; this runs on
	 * every wake. */
	PSB_WSGX32(ctrl | _PSB_CB_CTRL_PAUSE, PSB_CR_BIF_CTRL);
	(void)PSB_RSGX32(PSB_CR_BIF_CTRL);
	udelay(10);
	fault = PSB_RSGX32(PSB_CR_BIF_INT_STAT) & _PSB_CBI_STAT_FAULT_MASK;
	if (fault) {
		PSB_WSGX32(ctrl | _PSB_CB_CTRL_PAUSE | _PSB_CB_CTRL_CLEAR_FAULT, PSB_CR_BIF_CTRL);
		(void)PSB_RSGX32(PSB_CR_BIF_CTRL);
		udelay(10);
		PSB_WSGX32(ctrl | _PSB_CB_CTRL_PAUSE, PSB_CR_BIF_CTRL);
		(void)PSB_RSGX32(PSB_CR_BIF_CTRL);
		udelay(10);
		dev_priv->bif_reset_fault_clears++;
		drm_warn(
			&dev_priv->dev,
			"BIF fault %08x pending at the SGX reset, cleared (HW-BOOT-005), count %u\n",
			fault, dev_priv->bif_reset_fault_clears);
	}

	PSB_WSGX32(_PSB_CS_RESET_BIF_RESET | _PSB_CS_RESET_DPM_RESET | _PSB_CS_RESET_TA_RESET |
			   _PSB_CS_RESET_USE_RESET | _PSB_CS_RESET_ISP_RESET |
			   _PSB_CS_RESET_TSP_RESET | _PSB_CS_RESET_TWOD_RESET,
		   PSB_CR_SOFT_RESET);
	PSB_RSGX32(PSB_CR_SOFT_RESET);

	/* 1 ms holds: msleep(1) takes 2-3 jiffies (8-12 ms at HZ=250) and
	 * this runs on each SGX wake (poulsback idle power-down). */
	usleep_range(1000, 2000);

	PSB_WSGX32(0, PSB_CR_SOFT_RESET);
	wmb();
	PSB_WSGX32(PSB_RSGX32(PSB_CR_BIF_CTRL) | _PSB_CB_CTRL_CLEAR_FAULT, PSB_CR_BIF_CTRL);
	wmb();
	(void)PSB_RSGX32(PSB_CR_BIF_CTRL);

	usleep_range(1000, 2000);
	PSB_WSGX32(PSB_RSGX32(PSB_CR_BIF_CTRL) & ~(_PSB_CB_CTRL_CLEAR_FAULT | _PSB_CB_CTRL_PAUSE),
		   PSB_CR_BIF_CTRL);
	(void)PSB_RSGX32(PSB_CR_BIF_CTRL);
	/* Packet offsets address our SGX VA class, not the physical GATT aperture. */
	PSB_WSGX32(POULSBACK_VM_TWOD_REQ_BASE, PSB_CR_BIF_TWOD_REQ_BASE);
}

/* The SGX's BIF and reset as probe leaves them: banks 0, faults trapped, a
 * soft reset, the private 2D requester base. */
void psb_sgx_bif_reset(struct drm_psb_private *dev_priv)
{
	PSB_WSGX32(0x00000000, PSB_CR_BIF_BANK0);
	PSB_WSGX32(0x00000000, PSB_CR_BIF_BANK1);
	PSB_RSGX32(PSB_CR_BIF_BANK1);

	/* Do not bypass any MMU access, let them pagefault instead */
	PSB_WSGX32((PSB_RSGX32(PSB_CR_BIF_CTRL) & ~_PSB_MMU_ER_MASK), PSB_CR_BIF_CTRL);
	PSB_RSGX32(PSB_CR_BIF_CTRL);

	psb_spank(dev_priv);

	/* The reset and final posted write use the same private 2D VA base. */
	PSB_WSGX32(POULSBACK_VM_TWOD_REQ_BASE, PSB_CR_BIF_TWOD_REQ_BASE);
	PSB_RSGX32(PSB_CR_BIF_TWOD_REQ_BASE); /* Post */
}

/* After the SGX identity gate: context 0's directory and the PDS and 3D
 * requester bases. */
void psb_sgx_bases(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	/* Only context 0 is gma500's. Upstream's pf_pd as context 1 lands in
	 * DIR_LIST_BASE2 (BASE1 + 1 * 4), which no requester uses, and its free
	 * writes 0 to BASE0 + 4, TWOD_REQ_BASE: it is not made. */
	psb_mmu_set_pd_context(psb_mmu_get_default_pd(dev_priv->mmu), 0);

	PSB_WSGX32(POULSBACK_VM_PDS_EXEC_BASE, PSB_CR_PDS_EXEC_BASE);
	PSB_WSGX32(POULSBACK_VM_3D_REQ_BASE, PSB_CR_BIF_3D_REQ_BASE);
}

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
		PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
		PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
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
	psb_sgx_bif_reset(dev_priv);
	psb_sgx_bases(dev);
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
	return IS_MRST(dev) && to_drm_psb_private(dev)->apm_base;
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
