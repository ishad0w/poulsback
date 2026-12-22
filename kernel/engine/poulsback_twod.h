/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* SUBMIT_2D's planner: checks a job's surfaces and operations once and encodes them into the words
 * the executor feeds to the 2D core. Pure functions; no device access. */
#ifndef POULSBACK_TWOD_H
#define POULSBACK_TWOD_H

#include "poulsback_exec_uapi.h"
#include "sgx535_2d_encoder.h"
#include "sgx535_types.h"

/* Every operation a copy split in two (HW-2D-006), then the scratch fill. */
#define POULSBACK_TWOD_WORDS(n)                                                                    \
	((n) * 2 * SGX535_2D_RASTER_COPY_WORDS + SGX535_2D_RASTER_FILL_WORDS)
#define POULSBACK_TWOD_MAX_WORDS POULSBACK_TWOD_WORDS(POULSBACK_2D_MAX_OPS)
/* An operation whose destination starts off a 64-byte boundary is split when it keeps at least this
 * much of each row and this many rows after clipping (HW-2D-006). */
#define POULSBACK_TWOD_SPLIT_BYTES 192
#define POULSBACK_TWOD_SPLIT_ROWS 8
/* BLIT_STATUS's completed count per encoded operation (FENCE ... FLUSH). */
#define POULSBACK_TWOD_COUNT_PER_OP 2U

enum poulsback_twod_status {
	POULSBACK_TWOD_OK = 0,
	POULSBACK_TWOD_INVALID,
	POULSBACK_TWOD_UNSUPPORTED /* valid, but not encodable */
};

struct poulsback_bo_span {
	sgx535_u64 va, size;
};

struct poulsback_twod_plan {
	sgx535_u32 count;    /* words */
	sgx535_u32 expected; /* BLIT_STATUS count delta at completion */
	sgx535_u32 writes;   /* bit i: an operation writes BO i */
};

/* Plans one job into words[0, capacity). The caller has bounded bo_count, surface_count and
 * op_count to 1..POULSBACK_2D_MAX_* and sized capacity to POULSBACK_TWOD_WORDS(op_count). A job
 * that encodes anything ends with a 1x1 fill of the file's 2D scratch page (HW-2D-004). On failure
 * the plan is unset and words hold no defined content. */
enum poulsback_twod_status
poulsback_twod_plan(const struct poulsback_bo_span *bos, sgx535_u32 bo_count,
		    const struct poulsback_2d_surface *surfaces, sgx535_u32 surface_count,
		    const struct poulsback_2d_op *ops, sgx535_u32 op_count, sgx535_u32 *words,
		    sgx535_u32 capacity, struct poulsback_twod_plan *plan);
#endif
