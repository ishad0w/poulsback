/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef POULSBACK_DEBUG_H
#define POULSBACK_DEBUG_H
#include <linux/types.h>
/* The `debug` module parameter's categories
 * (docs/internals/kernel/diagnostics.md#debug-parameter-and-lifecycle-log). Errors and reasons are
 * recorded whatever the mask. */
#define POULSBACK_DEBUG_CORE 0x01U    /* epoch and lease records are delivered */
#define POULSBACK_DEBUG_MMU 0x02U     /* BO/VM/job owner lifetime (pr_debug) */
#define POULSBACK_DEBUG_ENGINE 0x04U  /* transition records (debugfs poulsback/transitions) */
#define POULSBACK_DEBUG_SUBMIT 0x08U  /* refused requests are logged (POULSBACK_REFUSE) */
#define POULSBACK_DEBUG_DISPLAY 0x10U /* vblank and flip timing (debugfs poulsback_flips) */
#define POULSBACK_DEBUG_DMESG 0x20U   /* delivered records are also printed, rate-limited */
#define POULSBACK_DEBUG_METRICS                                                                    \
	0x40U /* run metrics (debugfs poulsback/metrics); errsite counts stay on */
#define POULSBACK_DEBUG_SPM 0x80U /* each partial render's region tails (dmesg), read only */
bool poulsback_debug_on(u32 categories);
/* Tested without a call: a hot path's only cost while they are off. */
extern bool poulsback_debug_metrics_active, poulsback_debug_engine_active;
#define poulsback_debug_metrics_on() READ_ONCE(poulsback_debug_metrics_active)
#define poulsback_debug_engine_on() READ_ONCE(poulsback_debug_engine_active)
enum poulsback_diag_kind { POULSBACK_DIAG_EPOCH = 1, POULSBACK_DIAG_LEASE, POULSBACK_DIAG_KINDS };
/* Copies scalars only, no pointer, PFN, MMIO or memory content. Read them under the caller's lock
 * and record after releasing it. */
void poulsback_diag_record(u32 kind, u64 id, u64 epoch, u64 serial, u32 state, s32 error,
			   u32 reason, u64 bytes);
/* Each successful start owns one reference; a failure owns none. The last stop takes delivery
 * offline, waits for the worker and removes the proc entry. */
int poulsback_diag_start(void);
void poulsback_diag_stop(void);
#endif
