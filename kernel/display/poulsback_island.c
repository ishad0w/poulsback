// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The power cycle of Oak Trail's display island (docs/internals/kernel/overlay.md). */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <drm/drm_print.h>
#include "poulsback_errsite.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "poulsback_hdmi.h"
#include "poulsback_island.h"
#include "poulsback_video.h"
#include "psb_intel_reg.h"

/* The MSVDX clock-gating override and the auto-clock-gating disable bits the video sets before a
 * kick. A firmware load behind the cycle's closed gate skips that write, so the cycle sets them. */
#define ISLAND_MSVDX_CLOCKGATING 0x2064
#define ISLAND_MSVDX_CLOCKGATING_OFF 0x000101ffU

/* The panel sequencer's power-cycle delay must be over before the island goes down. */
static int island_panel_rest(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned int i;
	u32 status;

	for (i = 0; i < 5000; i++) {
		status = PSB_RVDC32(PP_STATUS);
		if (status == U32_MAX)
			return POULSBACK_ERRSITE(-EIO);
		if (!(status & PP_CYCLE_DELAY_ACTIVE))
			return 0;
		usleep_range(1000, 2000);
	}
	return POULSBACK_ERRSITE(-ETIMEDOUT);
}

/* Waits up to 100 ms for the short display users (backlight, lid, ASLE, a video reload) to finish.
 * base counts the caller's and the overlay session's; GEM bindings and display owners stay. A user
 * waiting for the caller's locks (a hotplug work) never leaves, and the cycle waits for the next
 * drop. */
static int island_drain(struct drm_device *dev, unsigned int base)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned int i, users, owners;
	unsigned long flags;

	for (i = 0;; i++) {
		owners = !!READ_ONCE(dev_priv->poulsback_display_owners[0]) +
			 !!READ_ONCE(dev_priv->poulsback_display_owners[1]);
		spin_lock_irqsave(&dev->event_lock, flags);
		users = dev_priv->poulsback_display_users - dev_priv->poulsback_display_bindings;
		spin_unlock_irqrestore(&dev->event_lock, flags);
		if (users <= base + owners)
			return 0;
		if (i == 100)
			return POULSBACK_REFUSE(-EBUSY);
		usleep_range(1000, 1100);
	}
}

int poulsback_island_cycle(struct drm_device *dev, unsigned int users,
			   struct poulsback_island_seen *seen, const char **reason)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pci = to_pci_dev(dev->dev);
	const u32 engines = _PSB_IRQ_SGX_FLAG | _PSB_IRQ_MSVDX_FLAG;
	const u32 root = dev_priv->gtt.gtt_phys_start & (u32)PAGE_MASK;
	unsigned long flags;
	u32 display, live, i;
	u16 gmch = 0, posted = 0;
	bool busy, sgx, msvdx;
	int ret, cfg;

	spin_lock_irqsave(&dev->event_lock, flags);
	busy = dev_priv->poulsback_sleep_prepared;
	if (!busy) {
		dev_priv->poulsback_display_cycling = true;
		/* Set as the gate closes: an MSVDX cold boot behind the closed gate skips its own
		 * write, and no island is held through the drain and the panel waits below. */
		seen->gate = PSB_RVDC32(ISLAND_MSVDX_CLOCKGATING);
		PSB_WVDC32(seen->gate | ISLAND_MSVDX_CLOCKGATING_OFF, ISLAND_MSVDX_CLOCKGATING);
	}
	spin_unlock_irqrestore(&dev->event_lock, flags);
	if (busy) {
		*reason = "system-sleep";
		return POULSBACK_REFUSE(-EBUSY);
	}
	ret = island_drain(dev, users);
	if (ret) {
		*reason = "display-users";
		goto gate;
	}
	/* Pipe B's HDMI clock comes from the island. */
	if (PSB_RVDC32(PIPEBCONF) & PIPEACONF_ENABLE) {
		*reason = "pipe-b-on";
		ret = POULSBACK_REFUSE(-EBUSY);
		goto gate;
	}
	ret = poulsback_hdmi_cycle(dev, true);
	if (ret) {
		*reason = "hdmi-work";
		goto gate;
	}
	live = PSB_RVDC32(PSB_PGETBL_CTL);
	cfg = pci_read_config_word(pci, PSB_GMCH_CTRL, &gmch);
	if (cfg || gmch == U16_MAX || live == U32_MAX || (live & (u32)PAGE_MASK) != root) {
		ret = POULSBACK_ERRSITE(-EIO);
		goto hdmi;
	}
	spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
	display = dev_priv->vdc_irq_mask & ~engines;
	dev_priv->vdc_irq_mask &= engines;
	PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
	PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
	synchronize_irq(pci->irq);
	WRITE_ONCE(dev_priv->poulsback_pm_i2c_owner, current);
	ret = dev_priv->ops->save_regs(dev);
	WRITE_ONCE(dev_priv->poulsback_pm_i2c_owner, NULL);
	/* The panel off first, so its cycle delay is the one this off starts. */
	if (!ret)
		ret = oaktrail_sleep_blank(dev);
	if (!ret)
		ret = island_panel_rest(dev);
	if (ret)
		goto display;
	/* Held only while the island is off and the engines are routed again, so an engine's power
	 * or route change waits microseconds, never for a panel. */
	mutex_lock(&dev_priv->poulsback_island_lock);
	seen->unknown = true;
	ret = oaktrail_display_island(dev, false);
	if (!ret)
		ret = oaktrail_display_island(dev, true);
	if (!ret) {
		seen->gate_up = PSB_RVDC32(ISLAND_MSVDX_CLOCKGATING);
		seen->enable_up = PSB_RVDC32(PSB_INT_ENABLE_R);
		seen->mask_up = PSB_RVDC32(PSB_INT_MASK_R);
		seen->identity_up = PSB_RVDC32(PSB_INT_IDENTITY_R);
		PSB_WVDC32(root | _PSB_PGETBL_ENABLED, PSB_PGETBL_CTL);
		cfg = pci_write_config_word(pci, PSB_GMCH_CTRL, gmch | _PSB_GMCH_ENABLED);
		if (!cfg)
			cfg = pci_read_config_word(pci, PSB_GMCH_CTRL, &posted);
		live = PSB_RVDC32(PSB_PGETBL_CTL);
		/* Compared without the enable bits: PGETBL_CTL's may read 0 (HW-GMA600-008). */
		if (cfg || posted == U16_MAX || ((posted ^ gmch) & ~_PSB_GMCH_ENABLED) ||
		    live == U32_MAX || (live & (u32)PAGE_MASK) != root)
			ret = POULSBACK_ERRSITE(-EIO);
	}
	if (!ret) {
		PSB_WVDC32(seen->gate | ISLAND_MSVDX_CLOCKGATING_OFF, ISLAND_MSVDX_CLOCKGATING);
		spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
		PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
		PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
		sgx = dev_priv->vdc_irq_mask & _PSB_IRQ_SGX_FLAG;
		msvdx = dev_priv->vdc_irq_mask & _PSB_IRQ_MSVDX_FLAG;
		spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
		/* An SGX or MSVDX event raised while the island's reset route was closed may not
		 * have latched. The graphics and video islands stay on while this lock is held. */
		if (sgx)
			gma_sgx_service(dev);
		if (msvdx)
			poulsback_video_route_opened(dev);
	}
	mutex_unlock(&dev_priv->poulsback_island_lock);
	if (!ret) {
		WRITE_ONCE(dev_priv->poulsback_pm_i2c_owner, current);
		ret = dev_priv->ops->restore_regs(dev);
		WRITE_ONCE(dev_priv->poulsback_pm_i2c_owner, NULL);
	}
	if (ret) {
		/* Nothing is published into an island of unknown state: the gate stays closed and
		 * the HDMI unit gated until reboot, and system sleep is refused. The engines keep
		 * their routes. */
		spin_lock_irqsave(&dev->event_lock, flags);
		dev_priv->poulsback_display_island_unknown = true;
		spin_unlock_irqrestore(&dev->event_lock, flags);
		/* Orders the state before the waitqueue check; a GEM fault may wait for the cycle's
		 * end (gma_display_cycle_wait). */
		smp_mb();
		wake_up_var(&dev_priv->poulsback_display_cycling);
		drm_err(dev,
			"display island state unknown after its cycle (%d): held until reboot\n",
			ret);
		return ret;
	}
	seen->unknown = false;
display:
	spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
	dev_priv->vdc_irq_mask |= display;
	for (i = 0; i < 2; i++) {
		const u32 reg = i ? PIPEBSTAT : PIPEASTAT;

		if (!(dev_priv->pipestat[i] & PIPE_LEGACY_BLC_EVENT_ENABLE))
			continue;
		/* The lower status half is write-one-to-clear. */
		PSB_WVDC32((PSB_RVDC32(reg) & 0x7fff0000U) | PIPE_LEGACY_BLC_EVENT_ENABLE, reg);
	}
	PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
	PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
hdmi:
	poulsback_hdmi_cycle(dev, false);
gate:
	spin_lock_irqsave(&dev->event_lock, flags);
	dev_priv->poulsback_display_cycling = false;
	spin_unlock_irqrestore(&dev->event_lock, flags);
	smp_mb();
	wake_up_var(&dev_priv->poulsback_display_cycling);
	/* With the gate open: a firmware brightness request and a hotplug work run during the
	 * cycle were refused. */
	psb_intel_opregion_asle_resume(dev);
	poulsback_hdmi_reprobe(dev);
	return ret;
}
