// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2007, Intel Corporation.
 * All Rights Reserved.
 *
 * Intel funded Tungsten Graphics (http://www.tungstengraphics.com) to
 * develop this driver.
 *
 **************************************************************************/

#include <drm/drm_drv.h>
#include <drm/drm_print.h>
#include <drm/drm_vblank.h>

#include "power.h"
#include "psb_drv.h"
#include "psb_intel_reg.h"
#include "psb_irq.h"
#include "poulsback_display_psb_source.h"
#include "poulsback_display_vblank.h"
#include "poulsback_errsite.h"
#include "poulsback_sgx.h"
#include "poulsback_video.h"
#include "psb_reg.h"

/*
 * inline functions
 */

static inline u32 gma_pipeconf(int pipe)
{
	if (pipe == 0)
		return PIPEACONF;
	if (pipe == 1)
		return PIPEBCONF;
	if (pipe == 2)
		return PIPECCONF;
	BUG();
}

/* PIPExSTAT's write-back clears every sticky status bit set in it. Bit 31
 * (FIFO underrun) raises no interrupt and is left to the display debugfs,
 * which reports it as seen since its last read; every write here masks it. */
void gma_enable_pipestat(struct drm_psb_private *dev_priv, int pipe, u32 mask)
{
	if ((dev_priv->pipestat[pipe] & mask) != mask) {
		u32 reg = gma_pipestat(pipe);
		dev_priv->pipestat[pipe] |= mask;
		/* Enable the interrupt, clear any pending status */
		if (gma_power_begin(&dev_priv->dev, false)) {
			u32 writeVal = PSB_RVDC32(reg) & ~PIPE_FIFO_UNDERRUN;
			writeVal |= (mask | (mask >> 16));
			PSB_WVDC32(writeVal, reg);
			(void) PSB_RVDC32(reg);
			gma_power_end(&dev_priv->dev);
		}
	}
}

static void gma_disable_pipestat(struct drm_psb_private *dev_priv, int pipe, u32 mask)
{
	if ((dev_priv->pipestat[pipe] & mask) != 0) {
		u32 reg = gma_pipestat(pipe);
		dev_priv->pipestat[pipe] &= ~mask;
		if (gma_power_begin(&dev_priv->dev, false)) {
			u32 writeVal = PSB_RVDC32(reg);
			writeVal &= ~(mask | PIPE_FIFO_UNDERRUN);
			PSB_WVDC32(writeVal, reg);
			(void) PSB_RVDC32(reg);
			gma_power_end(&dev_priv->dev);
		}
	}
}

/*
 * Display controller interrupt handler for pipe event.
 */
static void gma_pipe_event_handler(struct drm_device *dev, int pipe)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	uint32_t pipe_stat_val = 0;
	uint32_t pipe_stat_reg = gma_pipestat(pipe);
	uint32_t pipe_enable = dev_priv->pipestat[pipe];
	uint32_t pipe_status = dev_priv->pipestat[pipe] >> 16;
	uint32_t pipe_clear;
	uint32_t i = 0;

	spin_lock(&dev_priv->irqmask_lock);

	pipe_stat_val = PSB_RVDC32(pipe_stat_reg);
	pipe_stat_val &= pipe_enable | pipe_status;
	pipe_stat_val &= pipe_stat_val >> 16;

	/* Clear the 2nd level interrupt status bits
	 * Sometimes the bits are very sticky so we repeat until they unstick.
	 * Under the lock: each write puts back the enables it read. */
	for (i = 0; i < 0xffff; i++) {
		PSB_WVDC32(PSB_RVDC32(pipe_stat_reg) & ~PIPE_FIFO_UNDERRUN, pipe_stat_reg);
		pipe_clear = PSB_RVDC32(pipe_stat_reg) & pipe_status;

		if (pipe_clear == 0)
			break;
	}

	spin_unlock(&dev_priv->irqmask_lock);

	if (pipe_clear)
		dev_err(dev->dev,
		"%s, can't clear status bits for pipe %d, its value = 0x%x.\n",
		__func__, pipe, PSB_RVDC32(pipe_stat_reg));

	if (pipe_stat_val & PIPE_VBLANK_STATUS) {
		drm_handle_vblank(dev, pipe);
		poulsback_display_psb_vblank(dev, pipe);
	}
}

/*
 * Display controller interrupt handler.
 */
static void gma_vdc_interrupt(struct drm_device *dev, uint32_t vdc_stat)
{
	const u32 *vblank_irq = to_drm_psb_private(dev)->ops->vblank_irq;

	if (vdc_stat & _PSB_IRQ_ASLE)
		psb_intel_opregion_asle_intr(dev);

	if (vdc_stat & vblank_irq[0])
		gma_pipe_event_handler(dev, 0);

	if (vdc_stat & vblank_irq[1])
		gma_pipe_event_handler(dev, 1);
}

static irqreturn_t gma_irq_handler(int irq, void *arg)
{
	struct drm_device *dev = arg;
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	uint32_t vdc_stat, dsp_int = 0, sgx_int = 0, msvdx_int = 0, hotplug_int = 0;
	int handled = 0;

	spin_lock(&dev_priv->irqmask_lock);

	/* A shared IRQ can arrive before our masked resume route is published. */
	if (READ_ONCE(dev_priv->poulsback_sleeping)) {
		spin_unlock(&dev_priv->irqmask_lock);
		return IRQ_NONE;
	}
	vdc_stat = PSB_RVDC32(PSB_INT_IDENTITY_R);

	if (vdc_stat & (dev_priv->ops->vblank_irq[0] | dev_priv->ops->vblank_irq[1] |
			_PSB_IRQ_ASLE))
		dsp_int = 1;

	/* Not while psb_sgx_power has the SGX masked: its island may be cut. */
	if (vdc_stat & dev_priv->vdc_irq_mask & _PSB_IRQ_SGX_FLAG)
		sgx_int = 1;
	if (vdc_stat & dev_priv->vdc_irq_mask & _PSB_IRQ_MSVDX_FLAG)
		msvdx_int = 1;
	if (vdc_stat & _PSB_IRQ_DISP_HOTSYNC)
		hotplug_int = 1;

	vdc_stat &= dev_priv->vdc_irq_mask;
	spin_unlock(&dev_priv->irqmask_lock);

	if (dsp_int) {
		gma_vdc_interrupt(dev, vdc_stat);
		handled = 1;
	}

	if (sgx_int) {
		poulsback_sgx_service(dev);
		handled = 1;
	}

	if (msvdx_int) {
		/* Write-one-to-clear before the status read, never after it: an
		 * MSVDX event raised while this one is serviced latches again. */
		PSB_WVDC32(_PSB_IRQ_MSVDX_FLAG, PSB_INT_IDENTITY_R);
		poulsback_video_irq(dev);
		handled = 1;
	}

	/* Oak Trail's HDMI function hotplug (HW-GMA600-013); its handler
	 * acknowledges its own source. */
	if (hotplug_int && dev_priv->ops->hotplug && dev_priv->ops->hotplug(dev))
		handled = 1;

	PSB_WVDC32(vdc_stat & ~_PSB_IRQ_MSVDX_FLAG, PSB_INT_IDENTITY_R);
	(void) PSB_RVDC32(PSB_INT_IDENTITY_R);
	rmb();

	if (!handled)
		return IRQ_NONE;

	return IRQ_HANDLED;
}

static void gma_irq_preinstall(struct drm_device *dev, bool masked)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long irqflags;

	spin_lock_irqsave(&dev_priv->irqmask_lock, irqflags);

	PSB_WVDC32(0xFFFFFFFF, PSB_HWSTAM);
	PSB_WVDC32(masked ? 0xFFFFFFFF : 0x00000000, PSB_INT_MASK_R);
	PSB_WVDC32(0x00000000, PSB_INT_ENABLE_R);
	poulsback_sgx_events(dev, false);

	if (dev->vblank[0].enabled)
		dev_priv->vdc_irq_mask |= dev_priv->ops->vblank_irq[0];
	if (dev->vblank[1].enabled)
		dev_priv->vdc_irq_mask |= dev_priv->ops->vblank_irq[1];

	/* Revisit this area - want per device masks ? */
	if (dev_priv->ops->hotplug)
		dev_priv->vdc_irq_mask |= _PSB_IRQ_DISP_HOTSYNC;
	dev_priv->vdc_irq_mask |= _PSB_IRQ_ASLE | _PSB_IRQ_SGX_FLAG;

	/* This register is safe even if display island is off */
	if (!masked)
		PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, irqflags);
}

static void gma_irq_postinstall(struct drm_device *dev, bool masked)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long irqflags;
	unsigned int i;

	spin_lock_irqsave(&dev_priv->irqmask_lock, irqflags);

	poulsback_sgx_events(dev, true);

	/* This register is safe even if display island is off */
	if (!masked)
		PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
	PSB_WVDC32(0xFFFFFFFF, PSB_HWSTAM);

	for (i = 0; i < dev->num_crtcs; ++i) {
		if (dev->vblank[i].enabled)
			gma_enable_pipestat(dev_priv, i, PIPE_VBLANK_INTERRUPT_ENABLE);
		else
			gma_disable_pipestat(dev_priv, i, PIPE_VBLANK_INTERRUPT_ENABLE);
	}

	if (dev_priv->ops->hotplug_enable)
		dev_priv->ops->hotplug_enable(dev, true);

	spin_unlock_irqrestore(&dev_priv->irqmask_lock, irqflags);
}

static int gma_irq_request(struct drm_device *dev, bool masked)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	int ret;

	if (dev_priv->use_msi && pci_enable_msi(pdev)) {
		dev_warn(dev->dev, "Enabling MSI failed!\n");
		/* Saved PCI command may still disable INTx on this wake. */
		if (masked)
			return POULSBACK_ERRSITE(-EIO);
		dev_priv->use_msi = false;
	}

	ret = -ENOTCONN;
	if (pdev->irq != IRQ_NOTCONNECTED) {
		gma_irq_preinstall(dev, masked);
		/* PCI devices require shared interrupts. */
		ret = request_irq(pdev->irq, gma_irq_handler, IRQF_SHARED, dev->driver->name, dev);
	}
	if (ret) {
		if (dev_priv->use_msi)
			pci_disable_msi(pdev);
		return ret;
	}
	gma_irq_postinstall(dev, masked);
	dev_priv->irq_enabled = true;

	return 0;
}

int gma_irq_install(struct drm_device *dev)
{
	return gma_irq_request(dev, false);
}

int gma_irq_install_masked(struct drm_device *dev)
{
	return gma_irq_request(dev, true);
}

void gma_irq_uninstall(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long irqflags;
	unsigned int i;

	if (!dev_priv->irq_enabled)
		return;

	spin_lock_irqsave(&dev_priv->irqmask_lock, irqflags);

	if (dev_priv->ops->hotplug_enable)
		dev_priv->ops->hotplug_enable(dev, false);

	PSB_WVDC32(0xFFFFFFFF, PSB_HWSTAM);

	for (i = 0; i < dev->num_crtcs; ++i) {
		if (dev->vblank[i].enabled)
			gma_disable_pipestat(dev_priv, i, PIPE_VBLANK_INTERRUPT_ENABLE);
	}

	/* A registered IRQ is being removed: disable every source before
	 * free_irq synchronizes with handlers and private MMIO is freed. */
	dev_priv->vdc_irq_mask = 0;

	/* These two registers are safe even if display island is off */
	gma_irq_route(dev_priv);

	wmb();

	/* This register is safe even if display island is off */
	PSB_WVDC32(PSB_RVDC32(PSB_INT_IDENTITY_R), PSB_INT_IDENTITY_R);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, irqflags);

	gma_irq_free(dev);
}

int gma_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned int pipe = crtc->index;
	unsigned long irqflags;
	bool powered = gma_power_begin(dev, false);
	int ret = 0;

	spin_lock_irqsave(&dev_priv->irqmask_lock, irqflags);
	if (dev_priv->poulsback_sleeping)
		ret = -EBUSY;
	else if (!powered || !(REG_READ(gma_pipeconf(pipe)) & PIPEACONF_ENABLE))
		ret = -EINVAL;
	else {
		dev_priv->vdc_irq_mask |= dev_priv->ops->vblank_irq[pipe];
		gma_irq_route(dev_priv);
		gma_enable_pipestat(dev_priv, pipe, PIPE_VBLANK_INTERRUPT_ENABLE);
	}
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, irqflags);
	if (powered)
		gma_power_end(dev);
	return ret;
}

void gma_crtc_disable_vblank(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	unsigned int pipe = crtc->index;
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long irqflags;

	spin_lock_irqsave(&dev_priv->irqmask_lock, irqflags);
	if (dev_priv->poulsback_sleeping) {
		dev_priv->poulsback_vblank_disable_pending |= BIT(pipe);
		goto out;
	}
	dev_priv->vdc_irq_mask &= ~dev_priv->ops->vblank_irq[pipe];
	gma_irq_route(dev_priv);
	gma_disable_pipestat(dev_priv, pipe, PIPE_VBLANK_INTERRUPT_ENABLE);
out:
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, irqflags);
}

/* Called from drm generic code, passed a 'crtc', which
 * we use as a pipe index
 */
u32 gma_crtc_get_vblank_counter(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned int pipe = crtc->index;
	const struct psb_offset *map = &dev_priv->regmap[pipe];
	uint32_t high_frame = PIPEAFRAMEHIGH;
	uint32_t low_frame = PIPEAFRAMEPIXEL;
	uint32_t pipeconf_reg = PIPEACONF;
	uint32_t reg_val = 0;
	uint32_t high1 = 0, high2 = 0, low = 0, count = 0;
	unsigned long irqflags;
	bool powered;
	switch (pipe) {
	case 0:
		break;
	case 1:
		high_frame = PIPEBFRAMEHIGH;
		low_frame = PIPEBFRAMEPIXEL;
		pipeconf_reg = PIPEBCONF;
		break;
	case 2:
		high_frame = PIPECFRAMEHIGH;
		low_frame = PIPECFRAMEPIXEL;
		pipeconf_reg = PIPECCONF;
		break;
	default:
		dev_err(dev->dev, "%s, invalid pipe.\n", __func__);
		return 0;
	}

	powered = gma_power_begin(dev, false);
	spin_lock_irqsave(&dev_priv->irqmask_lock, irqflags);
	if (dev_priv->poulsback_sleeping) {
		count = dev_priv->poulsback_vblank_count[pipe];
		goto err_gma_power_end;
	}
	if (!powered)
		goto err_gma_power_end;

	reg_val = REG_READ(pipeconf_reg);

	if (!(reg_val & PIPEACONF_ENABLE)) {
		dev_err(dev->dev, "trying to get vblank count for disabled pipe %u\n",
			pipe);
		goto err_gma_power_end;
	}

	/* Cedarview's counter is the high register alone: the frame byte of
	 * the low one stays 0. */
	if (dev_priv->ops->max_vblank_count == PIPE_FRAME_HIGH_MASK) {
		count = REG_READ(high_frame) & PIPE_FRAME_HIGH_MASK;
		dev_priv->poulsback_vblank_count[pipe] = count;
		goto err_gma_power_end;
	}

	/*
	 * High & low register fields aren't synchronized, so make sure
	 * we get a low value that's stable across two reads of the high
	 * register.
	 */
	do {
		high1 = ((REG_READ(high_frame) & PIPE_FRAME_HIGH_MASK) >>
			 PIPE_FRAME_HIGH_SHIFT);
		low = REG_READ(low_frame);
		high2 = ((REG_READ(high_frame) & PIPE_FRAME_HIGH_MASK) >>
			 PIPE_FRAME_HIGH_SHIFT);
	} while (high1 != high2);

	/* Count vblank starts, as the vblank interrupt sees them: the raw
	 * frame counter increments at the start of active (HW-DISP-004); on
	 * Tunnel Creek's pipe B from past the pixel it waits at (HW-TNC-012). */
	count = poulsback_display_vblank_count(
		(high1 << 8) | (low & PIPE_FRAME_LOW_MASK) >> PIPE_FRAME_LOW_SHIFT,
		low & PIPE_PIXEL_MASK, REG_READ(map->htotal), REG_READ(map->vblank),
		dev_priv->ops->vblank_late & BIT(pipe) ? (REG_READ(map->hsync) & 0x1fff) + 1 : 0);
	dev_priv->poulsback_vblank_count[pipe] = count;

err_gma_power_end:
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, irqflags);
	if (powered)
		gma_power_end(dev);

	return count;
}
