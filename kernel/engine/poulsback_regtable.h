/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The only registers a SUBMIT job may set, with their value rules
 * (docs/internals/kernel/engine.md#registers). Pure functions; no device access. */
#ifndef POULSBACK_REGTABLE_H
#define POULSBACK_REGTABLE_H

#include "sgx535_types.h"

enum poulsback_reg_phase { POULSBACK_REG_TA = 0, POULSBACK_REG_RASTER = 1 };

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
 * BO's VA + offset in the file's space. */
struct poulsback_reg_request {
	sgx535_u32 offset, value;
	sgx535_u32 has_va;
	sgx535_u64 va;
};

/* The value to write, or why the register is refused. `seen` is a bitmap of the phase's table slots
 * already set. */
#define POULSBACK_REG_TA_SLOTS 7U
#define POULSBACK_REG_RASTER_SLOTS 26U
enum poulsback_reg_status poulsback_reg_resolve(sgx535_u32 phase,
						const struct poulsback_reg_request *request,
						sgx535_u32 *seen, sgx535_u32 *value);
/* Whether `seen` holds every slot of the phase: a job may inherit no register state from an earlier
 * one. */
sgx535_u32 poulsback_reg_complete(sgx535_u32 phase, sgx535_u32 seen);
/* The planes a partial render stores and reloads (docs/internals/kernel/engine.md#split-scenes), by
 * ZLSCTL's ZSTOREFORMAT whatever its store bits. STENCIL_STORE is the value of 0x490, whose ENABLE
 * (bit 31) names a separate stencil plane for F32Z. None with format 3 (the DPM's own buffer),
 * stored or loaded. */
#define POULSBACK_REG_PLANE_DEPTH 1U
#define POULSBACK_REG_PLANE_STENCIL 2U
sgx535_u32 poulsback_reg_planes(sgx535_u32 zlsctl, sgx535_u32 stencil_store);
/* The bytes a BO-bound ZLS base (0x484-0x490) must have behind it for a frame of WIDTH x HEIGHT
 * under ZLSCTL: rows of ZLSEXTENT + 1 tiles of 16 pixels (at least the frame width rounded to 32),
 * the height rounded to 32, 2 bytes per element for 16-bit depth (both formats 2) and 4 otherwise.
 * It is the backing the user driver allocates for each base (sgx535_depth_prepare), as the vendor
 * stack's surface rounds both axes to 32 at 4 bytes
 * (docs/internals/kernel/engine.md#submit-limits-and-zls-bases). Holds for one sample per pixel,
 * the only mode SUBMIT admits: 4x doubles the grid in both axes. */
sgx535_u64 poulsback_reg_zls_bytes(sgx535_u32 zlsctl, sgx535_u32 width, sgx535_u32 height);
#endif
