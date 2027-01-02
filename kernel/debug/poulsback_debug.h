/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef SGX535_DEBUG_H
#define SGX535_DEBUG_H
#include <linux/types.h>
/* The `debug` module parameter's categories
 * (docs/internals/kernel/diagnostics.md#debug-parameter-and-lifecycle-log). Errors and reasons are
 * recorded whatever the mask. */
#define SGX535_DEBUG_CORE 0x01U	   /* epoch and lease records are delivered */
#define SGX535_DEBUG_MMU 0x02U	   /* BO/VM/job owner lifetime (pr_debug) */
#define SGX535_DEBUG_ENGINE 0x04U  /* transition records (debugfs poulsback/transitions) */
#define SGX535_DEBUG_SUBMIT 0x08U  /* refused requests are logged (POULSBACK_REFUSE) */
#define SGX535_DEBUG_DISPLAY 0x10U /* vblank and flip timing (debugfs poulsback_flips) */
#define SGX535_DEBUG_DMESG 0x20U   /* delivered records are also printed, rate-limited */
#define SGX535_DEBUG_METRICS                                                                       \
	0x40U		       /* run metrics (debugfs poulsback/metrics); errsite counts stay on */
#define SGX535_DEBUG_SPM 0x80U /* each partial render's region tails (dmesg), read only */
bool sgx535_debug_on(u32 categories);
/* Tested without a call: a hot path's only cost while they are off. */
extern bool sgx535_metrics_active, sgx535_engine_active;
#define sgx535_metrics_on() READ_ONCE(sgx535_metrics_active)
#define sgx535_engine_on() READ_ONCE(sgx535_engine_active)
enum sgx535_diag_kind { SGX535_DIAG_EPOCH = 1, SGX535_DIAG_LEASE, SGX535_DIAG_KINDS };
/* Copies scalars only, no pointer, PFN, MMIO or memory content. Read them under the caller's lock
 * and record after releasing it. */
void sgx535_diag_record(u32 kind, u64 id, u64 epoch, u64 serial, u32 state, s32 error, u32 reason,
			u64 bytes);
/* Each successful start owns one reference; a failure owns none. The last stop takes delivery
 * offline, waits for the worker and removes the proc entry. */
int sgx535_diag_start(void);
void sgx535_diag_stop(void);
#endif
