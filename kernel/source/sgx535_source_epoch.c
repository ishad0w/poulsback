// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include <linux/errno.h>
#include "poulsback_errsite.h"
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/sched.h>
#include <drm/drm_drv.h>
#include "sgx535_source_epoch.h"
#include "sgx535_debug.h"
static void diag_after(u32 kind, int error, u32 reason)
{
	struct sgx535_epoch_snapshot s;
	sgx535_epoch_snapshot(&s);
	sgx535_diag_record(kind, 0, s.epoch, 0, s.claimed, error, reason, 0);
}
/* One SGX per system. */
static DEFINE_MUTEX(admission);
static DEFINE_SPINLOCK(source_lock);
static struct drm_device *bound;
static u64 epoch = 1;
static u32 lost;
/* closed: PM or removal ended the boot's source; claimed: the engine owns it. */
static bool closed, claimed;
static struct drm_device *external_device;
static struct task_struct *external_task;
int sgx535_epoch_external_begin(struct drm_device *dev)
{
	unsigned long flags;
	int ret = 0;
	if (!dev)
		return POULSBACK_ERRSITE(-EINVAL);
	/* Same-task recursion is reported before the nonrecursive mutex would deadlock. */
	spin_lock_irqsave(&source_lock, flags);
	if (external_task == current)
		ret = -EDEADLK;
	spin_unlock_irqrestore(&source_lock, flags);
	if (ret)
		return ret;
	mutex_lock(&admission);
	spin_lock_irqsave(&source_lock, flags);
	if (bound && bound != dev)
		ret = POULSBACK_ERRSITE(-ENODEV);
	else {
		external_device = dev;
		external_task = current;
	}
	spin_unlock_irqrestore(&source_lock, flags);
	if (ret)
		mutex_unlock(&admission);
	return ret;
}
bool sgx535_epoch_external_active(struct drm_device *dev)
{
	unsigned long flags;
	bool result;
	spin_lock_irqsave(&source_lock, flags);
	result = dev && external_device == dev && external_task == current;
	spin_unlock_irqrestore(&source_lock, flags);
	return result;
}
int sgx535_epoch_external_end(struct drm_device *dev)
{
	unsigned long flags;
	int ret = 0;
	spin_lock_irqsave(&source_lock, flags);
	if (!dev || external_device != dev || external_task != current)
		ret = POULSBACK_ERRSITE(-EPERM);
	else {
		external_device = NULL;
		external_task = NULL;
	}
	spin_unlock_irqrestore(&source_lock, flags);
	if (!ret)
		mutex_unlock(&admission);
	return ret;
}
int sgx535_epoch_bind(struct drm_device *dev)
{
	unsigned long flags;
	int ret = 0;
	if (!dev)
		return POULSBACK_ERRSITE(-EINVAL);
	mutex_lock(&admission);
	spin_lock_irqsave(&source_lock, flags);
	if (bound)
		ret = -EBUSY;
	spin_unlock_irqrestore(&source_lock, flags);
	if (!ret) {
		spin_lock_irqsave(&source_lock, flags);
		bound = dev;
		drm_dev_get(dev);
		spin_unlock_irqrestore(&source_lock, flags);
	}
	mutex_unlock(&admission);
	diag_after(SGX535_DIAG_EPOCH, ret, 0);
	return ret;
}
bool sgx535_epoch_pci_bound(struct pci_dev *pci)
{
	struct pci_dev *owner;
	unsigned long flags;
	bool match = false;

	if (!pci)
		return false;
	spin_lock_irqsave(&source_lock, flags);
	if (bound) {
		/* The bound DRM reference keeps its PCI parent until unbind. */
		owner = to_pci_dev(bound->dev);
		match = pci_domain_nr(owner->bus) == pci_domain_nr(pci->bus) &&
			owner->bus->number == pci->bus->number && owner->devfn == pci->devfn;
	}
	spin_unlock_irqrestore(&source_lock, flags);
	return match;
}
static int epoch_unbind(struct drm_device *dev)
{
	unsigned long flags;
	int ret = 0;
	bool put = false;
	if (!dev)
		return POULSBACK_ERRSITE(-EINVAL);
	mutex_lock(&admission);
	spin_lock_irqsave(&source_lock, flags);
	if (dev != bound)
		ret = POULSBACK_ERRSITE(-ENODEV);
	else if (claimed)
		ret = -EBUSY;
	else {
		bound = NULL;
		closed = true;
		lost |= SGX535_EPOCH_REMOVE;
		if (epoch != U64_MAX)
			epoch++;
		put = true;
	}
	spin_unlock_irqrestore(&source_lock, flags);
	mutex_unlock(&admission);
	if (put)
		drm_dev_put(dev);
	diag_after(SGX535_DIAG_EPOCH, ret, SGX535_EPOCH_REMOVE);
	return ret;
}
static bool sgx535_epoch_busy(struct drm_device *dev)
{
	unsigned long flags;
	bool busy;
	spin_lock_irqsave(&source_lock, flags);
	busy = bound == dev && claimed;
	spin_unlock_irqrestore(&source_lock, flags);
	return busy;
}
int sgx535_epoch_close(struct drm_device *dev)
{
	unsigned long flags;
	bool was_bound;
	/* A probe that failed before the bind published nothing to close. */
	spin_lock_irqsave(&source_lock, flags);
	was_bound = dev && bound == dev;
	spin_unlock_irqrestore(&source_lock, flags);
	if (!was_bound)
		return 0;
	sgx535_epoch_lost(dev, SGX535_EPOCH_REMOVE);
	if (sgx535_epoch_busy(dev))
		return -EBUSY;
	WARN_ON(epoch_unbind(dev));
	return 0;
}
int sgx535_epoch_executor_claim(struct drm_device *dev)
{
	unsigned long flags;
	int ret = 0;
	if (!dev)
		return POULSBACK_ERRSITE(-EINVAL);
	mutex_lock(&admission);
	spin_lock_irqsave(&source_lock, flags);
	if (bound != dev)
		ret = POULSBACK_ERRSITE(-ENODEV);
	else if (claimed || closed)
		ret = POULSBACK_ERRSITE(-EBUSY);
	else
		claimed = true;
	spin_unlock_irqrestore(&source_lock, flags);
	mutex_unlock(&admission);
	diag_after(SGX535_DIAG_LEASE, ret, 0);
	return ret;
}
static void lost_locked(struct drm_device *dev, u32 reason)
{
	/* Before the epoch is bound nothing is published: a loss then must not close admission. */
	if (bound != dev)
		return;
	lost |= reason;
	if (reason & (SGX535_EPOCH_PM | SGX535_EPOCH_REMOVE))
		closed = true;
	if (epoch != U64_MAX)
		epoch++;
}
void sgx535_epoch_lost(struct drm_device *dev, u32 reason)
{
	unsigned long flags;
	if (!dev || !reason)
		return;
	spin_lock_irqsave(&source_lock, flags);
	lost_locked(dev, reason);
	spin_unlock_irqrestore(&source_lock, flags);
	diag_after(SGX535_DIAG_EPOCH, -ESTALE, reason);
}
void sgx535_epoch_executor_release(struct drm_device *dev)
{
	unsigned long flags;
	mutex_lock(&admission);
	spin_lock_irqsave(&source_lock, flags);
	if (bound == dev)
		claimed = false;
	spin_unlock_irqrestore(&source_lock, flags);
	mutex_unlock(&admission);
	diag_after(SGX535_DIAG_LEASE, 0, 0);
}
int sgx535_epoch_quiesce(struct drm_device *dev, u32 reason)
{
	unsigned long flags;
	int ret = 0;
	if (!dev || !reason)
		return POULSBACK_ERRSITE(-EINVAL);
	mutex_lock(&admission);
	spin_lock_irqsave(&source_lock, flags);
	lost_locked(dev, reason);
	if (bound == dev && claimed)
		ret = -EBUSY;
	spin_unlock_irqrestore(&source_lock, flags);
	mutex_unlock(&admission);
	diag_after(SGX535_DIAG_EPOCH, ret, reason);
	return ret;
}
void sgx535_epoch_snapshot(struct sgx535_epoch_snapshot *s)
{
	unsigned long flags;
	if (!s)
		return;
	spin_lock_irqsave(&source_lock, flags);
	s->epoch = epoch;
	s->loss = lost;
	s->bound = !!bound;
	s->claimed = claimed;
	spin_unlock_irqrestore(&source_lock, flags);
}
bool sgx535_epoch_store_begin(struct drm_device *dev, u64 want, u32 tolerated, unsigned long *flags)
{
	bool live;
	spin_lock_irqsave(&source_lock, *flags);
	live = dev && !(lost & ~tolerated) &&
	       (want ? bound == dev && epoch == want : !bound || bound == dev);
	if (!live)
		spin_unlock_irqrestore(&source_lock, *flags);
	return live;
}
void sgx535_epoch_store_end(unsigned long flags)
{
	spin_unlock_irqrestore(&source_lock, flags);
}
