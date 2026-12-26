/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The engine's teardown decisions and register words (docs/internals/kernel/engine.md#teardown).
 * Pure functions, no device access or locking.
 *
 * - Power-down: a read-only idle check of the event, 2D, BIF fault and USSE slot registers and the
 *   microkernel's ring, then EMGD's deinit, eight registers written 0, the host enables before the
 *   clock gating.
 * - Clock gating, at every load before the probe's reset: EMGD's power-on values, whatever an
 *   unload or the BIOS left. Oak Trail gets the second word only. */
#ifndef POULSBACK_TEARDOWN_H
#define POULSBACK_TEARDOWN_H

#include "sgx535_types.h"

struct poulsback_teardown_write {
	sgx535_u32 offset, value;
};

#define POULSBACK_TEARDOWN_POWER_DOWN_WRITES 8U
extern const struct poulsback_teardown_write
	poulsback_teardown_power_down[POULSBACK_TEARDOWN_POWER_DOWN_WRITES];
#define POULSBACK_TEARDOWN_CLOCK_GATING_WRITES 2U
extern const struct poulsback_teardown_write
	poulsback_teardown_clock_gating[POULSBACK_TEARDOWN_CLOCK_GATING_WRITES];

/* Why the engine may not quiesce or be freed now; 0 when it may. */
enum poulsback_teardown_refusal {
	POULSBACK_TEARDOWN_OK = 0,
	POULSBACK_TEARDOWN_LOST, /* wedged, recovering or a failed bring-up */
	POULSBACK_TEARDOWN_HELD,
	POULSBACK_TEARDOWN_BUSY,
	POULSBACK_TEARDOWN_EVENT,
	POULSBACK_TEARDOWN_TWOD,
	POULSBACK_TEARDOWN_FAULT,
	POULSBACK_TEARDOWN_USSE, /* a USSE task slot busy or an MK command pending */
	POULSBACK_TEARDOWN_FENCES,
	POULSBACK_TEARDOWN_UNQUIESCED
};

struct poulsback_teardown_engine {
	int ready, quiesced;
	sgx535_u32 slots, held, fences;
};

/* EVENT_STATUS bit 31 (the master bit) reads 1 at idle. USE0/1_DM_SLOT read 0xaaaaaaaa with no task
 * in any USSE slot, the microkernel's own included; mk_pending is its ring's unconsumed
 * commands. */
struct poulsback_teardown_idle {
	sgx535_u32 event1, event2, blit_status, bif_int_stat, use_dm_slot0, use_dm_slot1,
		mk_pending;
};

/* Before the idle reads: refused when lost, holding or not drained. */
enum poulsback_teardown_refusal
poulsback_teardown_drained(const struct poulsback_teardown_engine *);
enum poulsback_teardown_refusal poulsback_teardown_idle(const struct poulsback_teardown_idle *);
/* After quiesce, still ready, no job, no hold, no hardware fence alive (each pins the module). */
enum poulsback_teardown_refusal
poulsback_teardown_may_free(const struct poulsback_teardown_engine *);
#endif
