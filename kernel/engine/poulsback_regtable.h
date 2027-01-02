/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The only registers a SUBMIT job may set, with their value rules
 * (docs/internals/kernel/engine.md#registers). Pure functions; no device access. */
#ifndef POULSBACK_REGTABLE_H
#define POULSBACK_REGTABLE_H

#include "poulsback_types.h"

enum poulsback_reg_phase { POULSBACK_REG_TA, POULSBACK_REG_RASTER, POULSBACK_REG_PHASES };
/* The most registers of a phase, on any core. */
#define POULSBACK_REG_TA_SLOTS 7U
#define POULSBACK_REG_RASTER_SLOTS 26U

/* The planes' bases, 0x484 to 0x490. */
enum poulsback_reg_plane_base {
	POULSBACK_REG_DEPTH_LOAD,
	POULSBACK_REG_DEPTH_STORE,
	POULSBACK_REG_STENCIL_LOAD,
	POULSBACK_REG_STENCIL_STORE,
	POULSBACK_REG_PLANE_BASES
};
/* Where a core has what the kernel reads of the depth word (ZLSCTL, 0x480). */
struct poulsback_reg_depth_word {
	poulsback_u32 uses[POULSBACK_REG_PLANE_BASES]; /* the bits that use each base */
	poulsback_u32 formats;	     /* the format of a load in 17:16, of a store in 19:18 */
	poulsback_u32 stencil_shift; /* a stencil plane has room for the depth's bytes >> this */
	poulsback_u32 pitch_shift, pitch_mask; /* the rows' length, minus 1 */
	poulsback_u32 unit_shift;	       /* and its unit in pixels, as a shift */
	/* The bit that gives the planes, 0: none. With one a job has planes only if its rows hold the
	 * frame and a stencil that it loads is one of them. */
	poulsback_u32 given;
};
/* The registers of a phase, each with a slot. A core's profile names its two tables. */
struct poulsback_reg_entry;
struct poulsback_reg_table {
	const struct poulsback_reg_entry *entries;
	poulsback_u32 slots;
	const struct poulsback_reg_depth_word *depth; /* the core's, in both phases */
};
extern const struct poulsback_reg_table poulsback_registers_sgx535[POULSBACK_REG_PHASES],
	poulsback_registers_sgx545[POULSBACK_REG_PHASES];

enum poulsback_reg_status {
	POULSBACK_REG_OK = 0,
	POULSBACK_REG_UNKNOWN,
	POULSBACK_REG_DUPLICATE,
	POULSBACK_REG_BAD_VALUE,
	POULSBACK_REG_NEEDS_BO,
	POULSBACK_REG_UNEXPECTED_BO,
	POULSBACK_REG_BAD_ADDRESS
};

/* One register of a job as the kernel resolved it: `has_va` when the request named a BO, `va` the
 * BO's VA + offset in the file's space, `raster_only` when the job has no TA. */
struct poulsback_reg_request {
	poulsback_u32 offset, value;
	poulsback_u32 has_va;
	poulsback_u64 va;
	poulsback_u32 raster_only;
};

/* The value to write, or why the register is refused. `seen` is a bitmap of the table's slots
 * already set. */
enum poulsback_reg_status poulsback_reg_resolve(const struct poulsback_reg_table *table,
						const struct poulsback_reg_request *request,
						poulsback_u32 *seen, poulsback_u32 *value);
/* Whether `seen` holds every slot that a job must name; the kernel's program writes the others: a job
 * may inherit no register state from an earlier one. */
poulsback_u32 poulsback_reg_complete(const struct poulsback_reg_table *table, poulsback_u32 seen);
/* The planes a partial render stores and reloads (docs/internals/kernel/engine.md#split-scenes), by
 * ZLSCTL's ZSTOREFORMAT whatever its store bits. STENCIL_STORE is the value of 0x490, whose ENABLE
 * (bit 31) names a separate stencil plane for F32Z; WIDTH is the frame's. None with format 3 (the
 * DPM's own buffer), stored or loaded. */
#define POULSBACK_REG_PLANE_DEPTH 1U
#define POULSBACK_REG_PLANE_STENCIL 2U
poulsback_u32 poulsback_reg_planes(const struct poulsback_reg_depth_word *depth,
				   poulsback_u32 zlsctl, poulsback_u32 stencil_store,
				   poulsback_u32 width);
/* The bytes a BO-bound ZLS base (0x484-0x490) must have behind it for a frame of WIDTH x HEIGHT
 * under ZLSCTL: rows of ZLSEXTENT + 1 tiles (at least the frame width rounded to 32),
 * the height rounded to 32, 2 bytes per element for 16-bit depth (both formats 2) and 4 otherwise.
 * It is the backing the user driver allocates for each base
 * (docs/internals/kernel/engine.md#submit-limits-and-zls-bases). Holds for one sample per pixel,
 * the only mode SUBMIT admits: 4x doubles the grid in both axes. */
poulsback_u64 poulsback_reg_zls_bytes(const struct poulsback_reg_depth_word *depth,
				      poulsback_u32 zlsctl, poulsback_u32 width,
				      poulsback_u32 height);
#endif
