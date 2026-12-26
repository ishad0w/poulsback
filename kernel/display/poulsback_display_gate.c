// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The code follows Linux gma500's power.c, which carries: */
/**************************************************************************
 * Copyright (c) 2009-2011, Intel Corporation.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Authors:
 *    Benjamin Defnet <benjamin.r.defnet@intel.com>
 *    Rajesh Poornachandran <rajesh.poornachandran@intel.com>
 * Massively reworked
 *    Alan Cox <alan@linux.intel.com>
 */

/* The display gate: who uses the display or an I2C bus is counted, and system sleep
 * (poulsback_sleep.c) and an Oak Trail display cycle close it to new users. */
#include "poulsback_display_gate.h"

#include <linux/atomic.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/wait_bit.h>

#include "poulsback_errsite.h"
#include "psb_drv.h"

/* An in-flight commit, a pending release or a live mapping can outlast its
 * ioctl. Account for those lifetimes until their last hardware-facing work. */
int gma_display_get(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&dev->event_lock, flags);
	if (p->poulsback_sleep_prepared || p->poulsback_display_cycling)
		ret = -EBUSY;
	else
		p->poulsback_display_users++;
	spin_unlock_irqrestore(&dev->event_lock, flags);
	return ret;
}

void gma_display_put(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	unsigned long flags;

	spin_lock_irqsave(&dev->event_lock, flags);
	if (!WARN_ON(!p->poulsback_display_users))
		p->poulsback_display_users--;
	spin_unlock_irqrestore(&dev->event_lock, flags);
}

/* A GEM fault refused by a closed gate waits only for the Oak Trail overlay's
 * display cycle, which ends after the panel's cycle delay. 0 or -ERESTARTSYS:
 * fault again (0 at once when the cycle already ended after the refusal);
 * -EBUSY: the gate is closed for system sleep or for good (an island of
 * unknown state). */
int gma_display_cycle_wait(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);

	if (READ_ONCE(p->poulsback_sleep_prepared) ||
	    READ_ONCE(p->poulsback_display_island_unknown))
		return -EBUSY;
	return wait_var_event_interruptible(&p->poulsback_display_cycling,
					    !READ_ONCE(p->poulsback_display_cycling) ||
						    READ_ONCE(p->poulsback_display_island_unknown));
}

/* A nonstolen GEM object's GTT binding (poulsback_gem_object.c) keeps the
 * display user its first pin took until its removal; system sleep parks idle
 * ones. */
void gma_display_bind(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	unsigned long flags;

	spin_lock_irqsave(&dev->event_lock, flags);
	if (!WARN_ON(p->poulsback_display_bindings >= p->poulsback_display_users))
		p->poulsback_display_bindings++;
	spin_unlock_irqrestore(&dev->event_lock, flags);
}

void gma_display_unbind(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	unsigned long flags;

	spin_lock_irqsave(&dev->event_lock, flags);
	if (!WARN_ON(!p->poulsback_display_bindings || !p->poulsback_display_users)) {
		p->poulsback_display_bindings--;
		p->poulsback_display_users--;
	}
	spin_unlock_irqrestore(&dev->event_lock, flags);
}

/* Only the synchronous PM snapshot/replay task may use a closed display gate. */
int gma_i2c_get(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	int ret;

	if (READ_ONCE(p->poulsback_pm_i2c_owner) == current)
		return 0;
	ret = gma_display_get(dev);
	if (!ret && !atomic_inc_unless_negative(&p->poulsback_i2c_users)) {
		gma_display_put(dev);
		ret = POULSBACK_REFUSE(-ENODEV);
	}
	return ret;
}

void gma_i2c_put(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);

	if (READ_ONCE(p->poulsback_pm_i2c_owner) == current)
		return;
	gma_display_put(dev);
	if (atomic_dec_return(&p->poulsback_i2c_users) == INT_MIN)
		wake_up_var(&p->poulsback_i2c_users);
}

/* For good: no transfer starts from here on, and those that ran have ended. */
void gma_i2c_close(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);

	atomic_or(INT_MIN, &p->poulsback_i2c_users);
	wait_var_event(&p->poulsback_i2c_users,
		       atomic_read_acquire(&p->poulsback_i2c_users) == INT_MIN);
}
