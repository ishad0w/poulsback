// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2007-2011, Intel Corporation.
 * Copyright (c) 2008, Tungsten Graphics, Inc. Cedar Park, TX., USA.
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 *
 * The reset and the event acknowledge are Linux gma500's (psb_drv.c, psb_irq.c), changed.
 */

#include <linux/delay.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/mm.h>

#include <asm/cacheflush.h>

#include <drm/drm_print.h>

#include "poulsback_errsite.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_file.h"
#include "poulsback_gpu.h"
#include "poulsback_sgx.h"
#include "poulsback_sgx_regs.h"
#include "poulsback_vm_layout.h"
#include "psb_drv.h"
#include "poulsback_engine_irq.h"

static void __iomem *sgx_regs(struct drm_device *dev)
{
	return to_drm_psb_private(dev)->sgx_reg;
}

const struct poulsback_gpu *poulsback_sgx_gpu(struct drm_device *dev)
{
	return to_drm_psb_private(dev)->ops->gpu;
}

/* A write that has reached the core when the call returns. */
static void sgx_post(void __iomem *regs, u32 value, u32 offset)
{
	writel(value, regs + offset);
	(void)readl(regs + offset);
}

int poulsback_sgx_init(struct drm_device *dev)
{
	struct page *page = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);

	if (!page)
		return -ENOMEM;
	/* The BIF reads directories without snooping. */
	clflush_cache_range(page_address(page), PAGE_SIZE);
	to_drm_psb_private(dev)->sgx_empty_pd = page;
	return 0;
}

static void sgx_context0(void __iomem *regs, u32 directory)
{
	u32 ctrl;

	writel(directory, regs + REG_BIF_BASE0);
	ctrl = readl(regs + REG_BIF_CTRL) & ~BIF_CTRL_INVALDC;
	writel(ctrl | BIF_CTRL_INVALDC, regs + REG_BIF_CTRL);
	sgx_post(regs, ctrl, REG_BIF_CTRL);
}

void poulsback_sgx_fini(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	if (!dev_priv->sgx_empty_pd)
		return;
	sgx_context0(dev_priv->sgx_reg, 0);
	__free_page(dev_priv->sgx_empty_pd);
	dev_priv->sgx_empty_pd = NULL;
}

void poulsback_sgx_clocks(struct drm_device *dev, bool override)
{
	void __iomem *regs = sgx_regs(dev);
	const u32(*clock)[2] = poulsback_sgx_gpu(dev)->clocks;

	if (override)
		writel(0, regs + REG_CLKGATECTLOVR);
	do
		writel((*clock)[1], regs + (*clock)[0]);
	while ((*clock++)[0] != REG_CLKGATECTL);
	(void)readl(regs + REG_CLKGATECTL);
}

bool poulsback_sgx_known(struct drm_device *dev)
{
	const struct poulsback_gpu *gpu = poulsback_sgx_gpu(dev);
	void __iomem *regs = sgx_regs(dev);
	u32 id = readl(regs + gpu->reg_core_id), revision = readl(regs + gpu->reg_core_revision);

	to_drm_psb_private(dev)->sgx_revision = revision;
	if (id == gpu->core_id && revision == gpu->core_revision)
		return true;
	drm_err(dev, "SGX core 0x%08x revision 0x%08x: not qualified, %s expected\n", id, revision,
		gpu->name);
	return false;
}

/* The probe read the core's identity, so no register is read here and a powered-down core stays so. */
int poulsback_gpu_info_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	const struct poulsback_gpu *gpu = poulsback_sgx_gpu(dev);
	struct poulsback_gpu_info *info = data;

	if (info->abi != POULSBACK_GPU_INFO_ABI || info->caps || info->core_id ||
	    info->core_revision ||
	    !poulsback_reserved_clear(info->reserved, ARRAY_SIZE(info->reserved)))
		return POULSBACK_REFUSE(-EINVAL);
	info->caps = POULSBACK_GPU_CAP_ENGINE | (gpu->twod ? POULSBACK_GPU_CAP_2D : 0);
	info->core_id = gpu->core_id;
	info->core_revision = to_drm_psb_private(dev)->sgx_revision;
	return 0;
}

/* HW-BOOT-005: the BIF pauses before the soft reset, and a fault still pending is cleared while it
 * is paused. Each hold is 10 us, twice the time of 1000 core clocks at 200 MHz. */
static void sgx_pause_bif(struct drm_device *dev, u32 ctrl)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	void __iomem *regs = dev_priv->sgx_reg;
	u32 fault;

	ctrl &= ~BIF_CTRL_CLEAR_FAULT;
	sgx_post(regs, ctrl | BIF_CTRL_PAUSE, REG_BIF_CTRL);
	udelay(10);
	fault = readl(regs + REG_BIF_INT_STAT) & BIF_INT_STAT_FAULT;
	if (fault) {
		sgx_post(regs, ctrl | BIF_CTRL_PAUSE | BIF_CTRL_CLEAR_FAULT, REG_BIF_CTRL);
		udelay(10);
		sgx_post(regs, ctrl | BIF_CTRL_PAUSE, REG_BIF_CTRL);
		udelay(10);
		dev_priv->bif_reset_fault_clears++;
		drm_warn(
			dev,
			"BIF fault %08x pending at the SGX reset, cleared (HW-BOOT-005), count %u\n",
			fault, dev_priv->bif_reset_fault_clears);
	}
}

/* The reset holds are 1 ms each, not a jiffy-rounded msleep: this runs on every wake. */
void poulsback_sgx_reset(struct drm_device *dev)
{
	const struct poulsback_gpu *gpu = poulsback_sgx_gpu(dev);
	void __iomem *regs = sgx_regs(dev);
	u32 ctrl;

	writel(0, regs + REG_BIF_BANK0);
	writel(0, regs + REG_BIF_BANK0 + 4U);
	/* No requester bypasses the MMU: a stray access faults. */
	ctrl = readl(regs + REG_BIF_CTRL) & ~BIF_CTRL_BYPASS;
	sgx_post(regs, ctrl, REG_BIF_CTRL);
	if (gpu->reset_pauses_bif)
		sgx_pause_bif(dev, ctrl);

	sgx_post(regs, gpu->soft_reset, REG_SOFT_RESET);
	usleep_range(1000, 2000);
	writel(0, regs + REG_SOFT_RESET);
	/* The reset may have changed the control word: from here it is the core's. */
	ctrl = readl(regs + REG_BIF_CTRL) & ~gpu->bypass_after_reset;
	sgx_post(regs, ctrl | BIF_CTRL_CLEAR_FAULT, REG_BIF_CTRL);
	usleep_range(1000, 2000);
	ctrl = readl(regs + REG_BIF_CTRL);
	sgx_post(regs, ctrl & ~(BIF_CTRL_CLEAR_FAULT | BIF_CTRL_PAUSE), REG_BIF_CTRL);

	/* Packet offsets address our SGX VA class, not the physical GATT aperture. */
	if (gpu->twod)
		sgx_post(regs, POULSBACK_VM_TWOD_REQ_BASE, REG_TWOD_REQ_BASE);
}

void poulsback_sgx_bases(struct drm_device *dev)
{
	void __iomem *regs = sgx_regs(dev);

	sgx_context0(regs, (u32)page_to_phys(to_drm_psb_private(dev)->sgx_empty_pd));
	writel(POULSBACK_VM_PDS_EXEC_BASE, regs + REG_PDS_EXEC_BASE);
	writel(POULSBACK_VM_3D_REQ_BASE, regs + REG_3D_REQ_BASE);
}

void poulsback_sgx_events(struct drm_device *dev, bool on)
{
	const struct poulsback_gpu *gpu = poulsback_sgx_gpu(dev);
	void __iomem *regs = sgx_regs(dev);

	if (on)
		writel(gpu->events2, regs + REG_HOST_ENABLE2);
	sgx_post(regs, on ? gpu->events : 0, REG_HOST_ENABLE);
}

void poulsback_sgx_service(struct drm_device *dev)
{
	void __iomem *regs = sgx_regs(dev);
	unsigned long flags = poulsback_engine_irq_lock();
	u32 status1 = readl(regs + REG_EVENT_STATUS), status2 = readl(regs + REG_EVENT_STATUS2);

	if (!poulsback_engine_irq_route_locked(dev, status1, status2)) {
		poulsback_engine_irq_capture_locked(dev, status1, status2);
		if (status2 & poulsback_sgx_gpu(dev)->events2)
			drm_err(dev, "SGX MMU fault without an engine: status %08x at %08x\n",
				readl(regs + REG_BIF_INT_STAT), readl(regs + REG_BIF_FAULT));
		writel(status1, regs + REG_HOST_CLEAR);
		sgx_post(regs, status2, REG_HOST_CLEAR2);
	}
	poulsback_engine_irq_unlock(flags);
}
