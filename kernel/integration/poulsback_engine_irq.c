// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_engine_irq.h"
#include "poulsback_errsite.h"
#include "poulsback_source_epoch.h"
#include <linux/errno.h>
#include <linux/spinlock.h>
static DEFINE_SPINLOCK(engine_irq_lock);
static struct drm_device *executor_device;
static void (*executor_irq)(struct drm_device *, u32, u32);

unsigned long poulsback_engine_irq_lock(void)
{
	unsigned long flags;
	spin_lock_irqsave(&engine_irq_lock, flags);
	return flags;
}

void poulsback_engine_irq_unlock(unsigned long flags)
{
	spin_unlock_irqrestore(&engine_irq_lock, flags);
}

int poulsback_engine_irq_bind_executor_locked(struct drm_device *dev,
					      void (*handler)(struct drm_device *, u32, u32))
{
	if (!dev || !handler)
		return POULSBACK_ERRSITE(-EINVAL);
	if (executor_device)
		return -EBUSY;
	executor_device = dev;
	executor_irq = handler;
	return 0;
}

void poulsback_engine_irq_unbind_executor_locked(struct drm_device *dev)
{
	if (executor_device == dev) {
		executor_device = NULL;
		executor_irq = NULL;
	}
}

bool poulsback_engine_irq_route_locked(struct drm_device *dev, u32 status1, u32 status2)
{
	if (executor_device == dev && dev) {
		executor_irq(dev, status1, status2);
		return true;
	}
	return false;
}

void poulsback_engine_irq_capture_locked(struct drm_device *dev, u32 status1, u32 status2)
{
	/* No owner takes an event on this path; the master bit alone is no event. */
	if ((status1 & ~(1U << 31)) || status2)
		poulsback_epoch_lost(dev, POULSBACK_EPOCH_FAULT);
}
