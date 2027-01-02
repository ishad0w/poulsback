/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* When the engine's 3D and 2D jobs may run at once, and how BANK0 routes the requesters meanwhile
 * (docs/internals/kernel/engine.md#overlapping-passes). Pure functions: the engine calls them under
 * its IRQ lock.
 *
 * BANK0: EDM 3:0, TA 7:4, HOST 11:8, 3D 15:12, 2D 19:16. Slot 0 is the 3D jobs' directory, slot 1
 * the 2D job's, slot 15 the kernel's. TA and 3D stay at slot 0 while any job is in its TA, in the
 * raster queue or in its raster: the TA's writes can still arrive after its pass ends
 * (HW-ADDR-007). A running 2D job takes the TA's route.
 *
 * When a 2D job and a TA could both start, the 2D job goes first: back-to-back TA passes would
 * otherwise keep it waiting, and its size is limited to about a quarter of the job timeout. */
#ifndef POULSBACK_OVERLAP_H
#define POULSBACK_OVERLAP_H

#include "poulsback_types.h"
#ifndef __KERNEL__
#include <stdbool.h>
#endif

#define POULSBACK_OVERLAP_CREDITS_3D 3
#define POULSBACK_OVERLAP_RO_QUEUE 24
#define POULSBACK_OVERLAP_JOBS_3D (POULSBACK_OVERLAP_CREDITS_3D + POULSBACK_OVERLAP_RO_QUEUE)
/* ready_ctx and the caller's RO are u32 bit sets over these jobs */
_Static_assert(POULSBACK_OVERLAP_JOBS_3D <= 32, "the overlap's job masks are 32 bits");

struct poulsback_overlap {
	bool ta;
	bool raster;
	bool raster_ctx; /* the running raster's job holds a DPM context (not raster-only) */
	bool run2d;
	bool wait2d;
	poulsback_u8 wait3d;
	poulsback_u8 ready;	 /* the raster queue */
	poulsback_u32 ready_ctx; /* bit i: its i-th job holds a DPM context */
};

/* What the caller does after an event, in this order: move READY_RO raster-only jobs from the head
 * of the wait to the end of the raster queue; start the queue's head (RASTER); start the waiting 2D
 * job or the first waiting 3D job's TA (never both, and no TA when READY_RO). */
struct poulsback_overlap_start {
	bool raster, ta, twod;
	poulsback_u8 ready_ro;
};

#define POULSBACK_OVERLAP_BANK0_IDLE 0x000fffffU

enum poulsback_overlap_event {
	POULSBACK_OVERLAP_ARRIVE3D,
	POULSBACK_OVERLAP_ARRIVE2D,
	POULSBACK_OVERLAP_TA_FINISHED,
	POULSBACK_OVERLAP_DONE3D,
	POULSBACK_OVERLAP_DONE2D,
	/* the started TA did not start after all (its 3D's USSE did not drain): its job is the first
	 * waiting 3D job again */
	POULSBACK_OVERLAP_TA_DEFERRED
};

poulsback_u32 poulsback_overlap_bank0(const struct poulsback_overlap *);
/* JOINS: the first waiting 3D job may start its TA beside the 3D jobs queued for or in their raster
 * after the event. RO: bit i, the i-th waiting 3D job is raster-only. False, changing nothing, when
 * the event does not fit the state (an engine bug: the caller wedges). */
bool poulsback_overlap_event(struct poulsback_overlap *, enum poulsback_overlap_event event,
			     bool joins, poulsback_u32 ro, struct poulsback_overlap_start *);
#endif
