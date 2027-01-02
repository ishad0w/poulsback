/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* Engine transition records behind the `debug` parameter's engine category
 * (docs/internals/kernel/diagnostics.md#engine-transitions). Off, a producer pays the branch on
 * poulsback_debug_engine_on(). */
#ifndef POULSBACK_TRANSITION_H
#define POULSBACK_TRANSITION_H

#include "poulsback_debug.h"

#include <linux/types.h>

enum poulsback_transition {
	POULSBACK_TRANSITION_IRQ = 1,  /* job: EVENT_STATUS as read; aux: EVENT_STATUS2 */
	POULSBACK_TRANSITION_SUBMIT3D, /* aux: the file's id (poulsback_file_id) */
	POULSBACK_TRANSITION_SUBMIT2D,
	POULSBACK_TRANSITION_RUN,
	POULSBACK_TRANSITION_TA_START, /* aux: route */
	POULSBACK_TRANSITION_TA_END,   /* aux: route */
	POULSBACK_TRANSITION_RASTER_START,
	POULSBACK_TRANSITION_RASTER_END, /* aux: raster-only */
	POULSBACK_TRANSITION_CHAIN_ARM,	 /* aux: the r3d_done_seq it starts at */
	POULSBACK_TRANSITION_TWOD_START, /* aux: route */
	POULSBACK_TRANSITION_TWOD_END,
	POULSBACK_TRANSITION_KINDS
};
/* Who started or ended a pass: the host, the MK from a host ring kick, the MK beside the raster
 * before it (TA starts), the MK seen only with the job's completion (TA ends), the MK at an earlier
 * job's completion (the host's view). */
enum poulsback_transition_route {
	POULSBACK_TRANSITION_HOST,
	POULSBACK_TRANSITION_MK,
	POULSBACK_TRANSITION_MK_PIPE,
	POULSBACK_TRANSITION_MK_LATE = POULSBACK_TRANSITION_MK_PIPE,
	POULSBACK_TRANSITION_MK_CHAIN,
};
/* Any context, including interrupt. */
void poulsback_transition_note(u32 kind, u32 job, u32 aux);
static inline void poulsback_transition(u32 kind, u32 job, u32 aux)
{
	if (poulsback_debug_engine_on())
		poulsback_transition_note(kind, job, aux);
}
/* Process context, before a submission's first record: allocates the ring once while the category
 * is set; it stays until module exit. */
void poulsback_transitions_alloc(void);
static inline void poulsback_transitions_prepare(void)
{
	if (poulsback_debug_engine_on())
		poulsback_transitions_alloc();
}
#endif
