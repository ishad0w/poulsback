// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The cores' profiles (docs/architecture/gpu-cores.md). */

#include <linux/types.h>

#include "poulsback_code_check.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_gpu.h"
#include "poulsback_mk_ring.h"
#include "poulsback_overlap.h"
#include "poulsback_regtable.h"
#include "poulsback_sgx_regs.h"
#include "poulsback_vm_layout.h"
#include "sgx535_engine121.h"
#include "sgx545_engine.h"
#include "sgx545_spm.h"

#define STEP(offset, value) {SGX535_ENGINE121_WRITE, offset, value, 0}
#define STEPS(steps) {steps, sizeof(steps) / sizeof((steps)[0])}

static const struct sgx535_engine121_action sgx535_raster_begin[] = {
	STEP(REG_SOFT_RESET, SOFT_RESET_ISP_TSP),
	STEP(REG_SOFT_RESET, 0),
};

static const struct poulsback_gpu_programs sgx535_programs = {
	.scene = sgx535_engine121_scene_build,
	.ta = sgx535_engine121_ta_build,
	.raster = sgx535_engine121_raster_build,
	.raster_only_regions = true,
	.split_handoff = sgx535_spm_handoff_build,
	.split_render = sgx535_spm_render_build,
};

static const struct poulsback_mk_image sgx535_microkernel = {
	.use = poulsback_mk_resident_use,
	.pds = poulsback_mk_resident_pds,
	.use_bytes = sizeof(poulsback_mk_resident_use),
	.pds_bytes = sizeof(poulsback_mk_resident_pds),
	.pds_chunks = POULSBACK_MK_PDS_DATA_CHUNKS,
	.pds_info = 0x3d01U,
	.events = POULSBACK_MK_PDS_ENABLE_BASE,
	.host = ENGINE_HOST_ENABLE_MK,
	.r3d_free = 0x00400000U,
};

static const struct poulsback_gpu_programs sgx545_programs = {
	.scene = sgx545_engine_scene_build,
	.ta = sgx545_engine_ta_build,
	.raster = sgx545_engine_raster_build,
	.split_handoff = sgx545_spm_handoff_build,
	.split_render = sgx545_spm_render_build,
	.split_planeless = true,
	.split_keeps_mask = true,
	.split_raises_last = true,
	.split_global_first = true,
};

/* GMA 500, GMA 600 and Tunnel Creek. The clocks are EMGD's: every unit on before the reset. */
const struct poulsback_gpu poulsback_sgx535 = {
	.name = "SGX535",
	.core_id = POULSBACK_GPU_CORE_SGX535,
	.core_revision = SGX535_ENGINE121_REVISION,
	.reg_core_id = 0x0010U,
	.reg_core_revision = 0x0014U,
	.clocks = {{REG_CLKGATECTL, 0x00111111U}},
	.reg_clock_status = 0x0004U,
	.soft_reset = SOFT_RESET_ALL,
	.events = EV_TWOD_COMPLETE,
	.events2 = ENGINE_HOST_ENABLE2,
	.engine_events = ENGINE_HOST_ENABLE,
	.polled2 = 0xfU, /* the free lists' loads: TA, 3D, host, dhost */
	.fault = {.requesters = BIF_INT_STAT_FAULT, .no_page = BIF_INT_STAT_PF_N_RW},
	.code = &poulsback_code_sgx535,
	.layout = &poulsback_vm_sgx535,
	.registers = poulsback_registers_sgx535,
	.programs = &sgx535_programs,
	.start_up = STEPS(sgx535_engine121_bootstrap),
	.code_banks = {.vertex = 3, .pixel = 4, .step = 2, .windows = 6, .unused = 0x0007U},
	.use_slots = {REG_USE0_DM_SLOT, REG_USE1_DM_SLOT},
	.use_pixel = {REG_USE0_SERV_PIXEL, REG_USE1_SERV_PIXEL},
	.raster_begin = STEPS(sgx535_raster_begin),
	.dpm = {.thresholds = SGX535_ENGINE121_THRESHOLDS_ENGINE, .reserve = 477},
	.jobs_3d = POULSBACK_OVERLAP_JOBS_3D,
	.reset_pauses_bif = true,
	.twod = true,
	.microkernel = &sgx535_microkernel,
};

/* The 2D core's, and two status words of the ISP. */
static const u32 sgx545_absent[] = {
	REG_TWOD_REQ_BASE, REG_TWOD_BLIT_STATUS, REG_TWOD_SOCIF, 0x04e0U, 0x04e4U, 0,
};

/* What moves while a pass works, so that a dump shows which unit stands: the task slots of the third
 * and the fourth pipe, each pipe's pixel, vertex and event tasks, then the raster's and the TA's
 * progress. */
static const u32 sgx545_hang_regs[] = {
	0x0b80U, 0x0b84U, 0x0b0cU, 0x0b18U, 0x0b88U, 0x0b94U, 0x0b10U,
	0x0b1cU, 0x0b8cU, 0x0b98U, 0x0b14U, 0x0b20U, 0x0308U, 0x030cU,
	0x0438U, 0x0444U, 0x0448U, 0x02a0U, 0x02a4U, 0x0304U, 0,
};

static const struct poulsback_mk_image sgx545_microkernel = {
	.use = poulsback_mk_sgx545_use,
	.pds = poulsback_mk_sgx545_pds,
	.use_bytes = sizeof(poulsback_mk_sgx545_use),
	.pds_bytes = sizeof(poulsback_mk_sgx545_pds),
	.pds_chunks = 1,
	.pds_info = 6,
	.events = EV_DONE,
	.host = 0x0200700eU, /* the engine's, without EV_DONE and with EV_SW_EVENT */
	.r3d_free = EV_DPM_3D_MEM_FREE,
};

/* GMA 3600 and GMA 3650, revision 1.0.13. Every unit is gated automatically but the DPM, which stays
 * on. A BIF fault raises no event. Its raster starts without a reset pulse. One 3D job at a time: a
 * context's scenes share the three pages that the TA keeps its state in. Two jobs need the second
 * context, whose state address is 0x674 and not 0x62c. */
const struct poulsback_gpu poulsback_sgx545 = {
	.name = "SGX545",
	.core_id = POULSBACK_GPU_CORE_SGX545,
	.core_revision = 0x0001000dU,
	.reg_core_id = 0x001cU,
	.reg_core_revision = 0x0020U,
	.clocks = {{0x0004U, 0x00aaaaaaU}, {REG_CLKGATECTL, 0x0000a6aaU}},
	.reg_clock_status = 0x0008U,
	.soft_reset = 0x3fU,
	.bypass_after_reset = 0xff00U,
	.engine_events = 0x0204300fU,
	.polled2 = 0x100fU, /* the lists' loads, and the TA's state clear */
	.split_events2 = 0x1000U,
	.start_up_events2 = 0x400U,
	/* bits 16 to 18 name the kind of a fault, 19 a flush that is over */
	.fault = {.requesters = 0xffffU, .rest = 0x000f0000U},
	.absent = sgx545_absent,
	.hang_regs = sgx545_hang_regs,
	.code = &poulsback_code_sgx545,
	.layout = &poulsback_vm_sgx545,
	/* ten banks for pixel tasks, four for vertex tasks, two more */
	.code_banks = {.vertex = 10, .pixel = 0, .step = 1, .windows = 4, .unused = 0xc3f0U},
	.dpm = {.load_waits = true,
		.links = true,
		.thresholds = SGX535_ENGINE121_THRESHOLDS_SGX545,
		.reserve = 4},
	.registers = poulsback_registers_sgx545,
	.programs = &sgx545_programs,
	.start_up = STEPS(sgx545_engine_start_up),
	.use_slots = {REG_USE0_DM_SLOT, REG_USE1_DM_SLOT, 0x0b80U, 0x0b84U},
	.use_pixel = {0x0b0cU, 0x0b18U, 0x0b88U, 0x0b94U},
	.microkernel = &sgx545_microkernel,
	.raster_busy = {0x0008U, 1},	  /* CLKGATESTATUS: the ISP's clock */
	.rest_clocks = {0x0008U, ~0x20U}, /* all but the DPM's, which stays on */
	.jobs_3d = 1,
};

u32 poulsback_gpu_code_bank(const struct poulsback_gpu *gpu, u32 window, bool pixel)
{
	return (pixel ? gpu->code_banks.pixel : gpu->code_banks.vertex) +
	       gpu->code_banks.step * window;
}
