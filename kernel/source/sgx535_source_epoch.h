/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef SGX535_SOURCE_EPOCH_H
#define SGX535_SOURCE_EPOCH_H
#include <linux/types.h>
struct drm_device;
struct pci_dev;
/* Why the bound SGX source was lost. No MMIO here. */
enum sgx535_epoch_loss {
	SGX535_EPOCH_PM = 1,
	SGX535_EPOCH_RESET = 2,
	SGX535_EPOCH_REMOVE = 4,
	SGX535_EPOCH_FAULT = 8
};
struct sgx535_epoch_snapshot {
	u64 epoch;
	u32 loss;
	bool bound, claimed;
};
int sgx535_epoch_bind(struct drm_device *);
/* Whether the epoch is bound to this PCI function, before probing it again. */
bool sgx535_epoch_pci_bound(struct pci_dev *);
/* Device removal: marks the epoch lost, then unbinds unless the SGX is claimed (-EBUSY: the caller
 * keeps the engine on HOLD). Nothing to do for a device the epoch was never bound to (a probe that
 * failed before the bind). */
int sgx535_epoch_close(struct drm_device *);
/* Around a complete external MMU, GTT or GEM write operation, not a per-PTE check: begin holds the
 * common admission until the same task's end. Lock order: admission, the caller's reservation or
 * MMU semaphore, source and PTE spinlocks. Allowed before epoch_bind; never clears a loss. */
int sgx535_epoch_external_begin(struct drm_device *);
int sgx535_epoch_external_end(struct drm_device *);
/* Whether this task is inside such an operation: an internal MMU writer may join it. It admits
 * nothing; the outer caller owns begin and end. */
bool sgx535_epoch_external_active(struct drm_device *);
/* The engine's claim: refused (-EBUSY) while claimed and after PM or removal closed the source. It
 * stays until the engine gives it back, after a refused allocation or at a successful unload. */
int sgx535_epoch_executor_claim(struct drm_device *);
void sgx535_epoch_executor_release(struct drm_device *);
/* IRQ-safe. A loss is never cleared. */
void sgx535_epoch_lost(struct drm_device *, u32 reason);
int sgx535_epoch_quiesce(struct drm_device *, u32 reason);
void sgx535_epoch_snapshot(struct sgx535_epoch_snapshot *);
/* One bounded store group's guard: true with the source lock held, IRQs off, while dev's source has
 * no loss outside tolerated and, for a nonzero want, is bound to dev at epoch want (0: any epoch,
 * an unbound source admitting initialization and drained teardown). No loss (an IRQ FAULT included)
 * commits between the check and sgx535_epoch_store_end. No sleep, poll or read in between. false:
 * refused, nothing held. */
bool sgx535_epoch_store_begin(struct drm_device *, u64 want, u32 tolerated, unsigned long *flags);
void sgx535_epoch_store_end(unsigned long flags);
#endif
