// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2007, Intel Corporation.
 *
 * Authors: Thomas Hellstrom <thomas-at-tungstengraphics-dot-com>
 **************************************************************************/
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The lid: its state in the OpRegion, read ten times a second, switches the panel. */
#include "poulsback_lid.h"

#include <linux/workqueue.h>
#include <drm/drm_modeset_lock.h>

#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"

/* Linux 6.1's psb_drv.h has the same definition. */
#define PSB_LID_DELAY (HZ / 10)

/* The lid switches the panel only through its DPMS step, so open restores the
 * duty close saved. Open leaves a panel whose DPMS is off dark, and one that a
 * DPMS on already lit at its level. */
static void psb_lid_update(struct drm_device *dev, u32 state)
{
	bool open = state & 0x01;

	if (!!(REG_READ(PP_CONTROL) & POWER_TARGET_ON) == open)
		return;
	if (!open || psb_intel_lvds_dpms_on(dev))
		psb_intel_lvds_set_power(dev, open);
}

static void psb_lid_poll(struct work_struct *work)
{
	struct drm_psb_private *dev_priv =
		container_of(to_delayed_work(work), struct drm_psb_private, lid_work);
	struct drm_device *dev = &dev_priv->dev;
	u32 state;

	if (!READ_ONCE(dev_priv->lid_enabled) || gma_display_get(dev))
		return;
	state = readl(dev_priv->opregion.lid_state);
	if (state != dev_priv->lid_last_state) {
		drm_modeset_lock_all(dev);
		if (gma_power_begin(dev, false)) {
			dev_priv->lid_last_state = state;
			psb_lid_update(dev, state);
			gma_power_end(dev);
		}
		drm_modeset_unlock_all(dev);
	}
	psb_lid_resume(dev_priv);
	gma_display_put(dev);
}

void psb_lid_init(struct drm_psb_private *dev_priv)
{
	if (!dev_priv->opregion.lid_state)
		return;
	INIT_DELAYED_WORK(&dev_priv->lid_work, psb_lid_poll);
	WRITE_ONCE(dev_priv->lid_enabled, true);
	psb_lid_resume(dev_priv);
}

void psb_lid_pause(struct drm_psb_private *dev_priv)
{
	if (READ_ONCE(dev_priv->lid_enabled))
		cancel_delayed_work_sync(&dev_priv->lid_work);
}

void psb_lid_resume(struct drm_psb_private *dev_priv)
{
	if (READ_ONCE(dev_priv->lid_enabled))
		schedule_delayed_work(&dev_priv->lid_work, PSB_LID_DELAY);
}

void psb_lid_fini(struct drm_psb_private *dev_priv)
{
	if (!READ_ONCE(dev_priv->lid_enabled))
		return;
	WRITE_ONCE(dev_priv->lid_enabled, false);
	cancel_delayed_work_sync(&dev_priv->lid_work);
}
