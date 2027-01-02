/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* Who holds a BO's mapping in one address space: the file's handles to the BO and the jobs that
 * resolved it through one. The mapping goes with the last of both. The caller holds the BO's
 * lock. */
#ifndef POULSBACK_BO_USE_H
#define POULSBACK_BO_USE_H

#include "poulsback_types.h"

struct poulsback_bo_use {
	poulsback_u32 handles, jobs;
	poulsback_u32 kept; /* for good (HOLD): no holder drops it */
};

/* A handle closed or a job was released: whether the mapping lost its last holder and is not
 * kept. */
poulsback_u32 poulsback_bo_use_close(struct poulsback_bo_use *use);
poulsback_u32 poulsback_bo_use_release(struct poulsback_bo_use *use);
#endif
