// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_overlap.h"

#define SLOT_3D 0U
#define SLOT_2D 1U
#define SLOT_KERNEL 15U

poulsback_u32 poulsback_overlap_bank0(const struct poulsback_overlap *s)
{
	poulsback_u32 ta = SLOT_KERNEL, d3 = SLOT_KERNEL, d2 = SLOT_KERNEL;
	if (s->ta || s->ready || s->raster)
		ta = d3 = SLOT_3D;
	if (s->run2d)
		ta = d2 = SLOT_2D;
	return SLOT_KERNEL | ta << 4 | SLOT_KERNEL << 8 | d3 << 12 | d2 << 16;
}

/* No TA starts in the event that moved a raster-only job: the caller's JOINS was for the head
 * before it (a raster then runs, so an event follows). No TA starts while a queued job holds a
 * context, so at most two jobs hold one. */
static void next(struct poulsback_overlap *s, bool joins, poulsback_u32 ro,
		 struct poulsback_overlap_start *out)
{
	out->raster = out->ta = out->twod = false;
	out->ready_ro = 0;
	/* Nothing joins the raster queue during a TA: a raster that starts beside one counts on the USE
	 * cache invalidate of that TA's start (engine_raster_only_build). */
	while (!s->ta && s->wait3d && (ro & 1U)) {
		s->wait3d--;
		ro >>= 1;
		s->ready++;
		out->ready_ro++;
	}
	/* A TA job's raster (its DPM_CONTEXT_ID write) never starts beside a running TA. */
	if (s->ready && !s->raster && (!s->ta || !(s->ready_ctx & 1U))) {
		s->ready--;
		s->raster = out->raster = true;
		s->raster_ctx = s->ready_ctx & 1U;
		s->ready_ctx >>= 1;
	}
	if (s->wait2d && !s->run2d && !s->ta) {
		s->wait2d = false;
		s->run2d = out->twod = true;
	}
	if (s->wait3d && !(ro & 1U) && !out->ready_ro && !s->ta && !s->run2d && !s->ready_ctx &&
	    ((!s->raster && !s->ready) || joins)) {
		s->wait3d--;
		s->ta = out->ta = true;
	}
}

bool poulsback_overlap_event(struct poulsback_overlap *s, enum poulsback_overlap_event event,
			     bool joins, poulsback_u32 ro, struct poulsback_overlap_start *out)
{
	switch (event) {
	case POULSBACK_OVERLAP_ARRIVE3D:
		if (s->wait3d + s->ta + s->ready + s->raster >= POULSBACK_OVERLAP_JOBS_3D)
			return false;
		s->wait3d++;
		break;
	case POULSBACK_OVERLAP_ARRIVE2D:
		if (s->wait2d || s->run2d)
			return false;
		s->wait2d = true;
		break;
	case POULSBACK_OVERLAP_TA_FINISHED:
		if (!s->ta)
			return false;
		s->ta = false;
		s->ready_ctx |= 1U << s->ready;
		s->ready++;
		break;
	case POULSBACK_OVERLAP_DONE3D:
		if (!s->raster)
			return false;
		s->raster = s->raster_ctx = false;
		break;
	case POULSBACK_OVERLAP_DONE2D:
		if (!s->run2d)
			return false;
		s->run2d = false;
		break;
	case POULSBACK_OVERLAP_TA_DEFERRED:
		if (!s->ta)
			return false;
		s->ta = false;
		s->wait3d++;
		break;
	default:
		return false;
	}
	next(s, joins, ro, out);
	return true;
}
