/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_GPU_H
#define POULSBACK_GPU_H

/* What the SGX cores differ in (docs/architecture/gpu-cores.md). The chip's psb_ops name the
 * profile and the probe checks the core against it. Code asks the profile for a value, never which
 * core it runs on. */

#include <linux/types.h>

#include "sgx535_spm.h"

struct drm_device;
struct poulsback_code_rules;
struct poulsback_mk_image;
struct poulsback_reg_table;
struct poulsback_vm_layout;

/* Register writes in order. */
struct poulsback_gpu_steps {
	const struct sgx535_engine121_action *list;
	u32 count;
};

/* A scene's memory and register programs. */
struct poulsback_gpu_programs {
	sgx535_engine121_scene_builder *scene;
	enum sgx535_engine121_status (*ta)(const struct sgx535_engine121_scene_binding *scene,
					   struct sgx535_engine121_action *out, size_t capacity,
					   size_t *written);
	bool raster_only_regions; /* a raster-only job reads headers of empty tiles */
	size_t (*raster)(const struct sgx535_engine121_raster *raster,
			 struct sgx535_engine121_action *out);
	/* A scene that runs out of memory, rendered in parts: the TA's state into the other context, and
	 * a render (sgx535_spm.h). */
	enum sgx535_engine121_status (*split_handoff)(u32 dpm_id, u32 context, u32 state_table,
						      int partial, struct sgx535_spm_program *out);
	enum sgx535_engine121_status (*split_render)(const struct sgx535_spm_render *render,
						     struct sgx535_spm_program *out);
	bool split_planeless;	 /* a job without a depth word may be split, too */
	bool split_keeps_mask;	 /* the job's own depth plane holds the draw mask */
	bool split_raises_last;	 /* the limit rises once, after a render that freed too little, and
				  * stays up until the scene's end; else page by page before a render */
	bool split_global_first; /* where the vertex unit alone asks, the TA goes on until its
				  * global list runs out, and is ended then */
};

struct poulsback_gpu {
	const char *name;
	u32 core_id, core_revision;
	u32 reg_core_id, reg_core_revision;
	/* {offset, value} at power-on, CLKGATECTL (offset 0) last; 0 at a power-down, CLKGATECTL first */
	u32 clocks[2][2];
	u32 reg_clock_status; /* CLKGATESTATUS */
	u32 soft_reset;	      /* every unit */
	u32 bypass_after_reset; /* requesters that skip the page tables, in BIF_CTRL; cleared at a reset */
	u32 events, events2; /* the host's without an engine; events2 with one, too: a BIF fault */
	u32 engine_events;   /* the host's with an engine, when no microkernel takes any */
	u32 polled2;	     /* bits of EVENT_STATUS2 that a program waits for and acknowledges */
	/* Bits of it that the programs of a split scene may leave, and that a TA program waits for:
	 * acknowledged at the scene's end, or they would refuse sleep and pass for the next TA's own.
	 * Without a wait, as they need not come; the last of these programs is over before the flush
	 * that ends the scene. */
	u32 split_events2;
	u32 start_up_events2; /* bits of it that the start-up leaves, acknowledged once after it */
	struct {
		u32 requesters; /* one bit each */
		u32 no_page;	/* the bit of an address without a valid page; 0: not known */
		u32 rest;	/* bits that may stand without a fault */
	} fault;		/* BIF_INT_STAT; without a bit in events2 no event tells of one */
	const u32 *absent;	/* the engine's registers not known on this core; 0 last */
	const u32 *hang_regs;	/* what the hang dump reads after the common ones; 0 last */
	const struct poulsback_code_rules *code;
	const struct poulsback_vm_layout *layout;    /* of the address spaces */
	const struct poulsback_reg_table *registers; /* what a job may set, by phase */
	const struct poulsback_gpu_programs *programs;
	struct poulsback_gpu_steps start_up; /* after a reset, before the page tables */
	struct {
		/* Code window w: the vertex tasks' bank and the pixel tasks' are the first ones here plus
		 * STEP * w. */
		u8 vertex, pixel, step, windows;
		u32 unused; /* the banks no task of ours names, one bit each */
	} code_banks;
	struct {
		bool load_waits; /* struct sgx535_engine121_dpm */
		/* The table of free pages names each page's neighbours, 0xffff at the ends; else it
		 * holds zeros, which this core takes as "the following page". */
		bool links;
		u32 thresholds; /* enum sgx535_engine121_thresholds */
		u32 reserve;	/* its pages that no TA gets before a raise */
	} dpm;
	/* The USE pipes' registers, 0 last: the task slots of the data masters, and the pixel tasks (bit
	 * 16 set: none) */
	u32 use_slots[5], use_pixel[5];
	/* with an engine: never NULL */
	const struct poulsback_mk_image *microkernel;
	struct poulsback_gpu_steps raster_begin; /* before a raster with no TA beside it */
	/* {offset, bit}: stands while a raster works, which may be a little longer than its events say;
	 * zeros: they suffice */
	u32 raster_busy[2];
	/* {offset, bits}: the units' clocks, none of which runs without work; zeros: not asked before the
	 * power goes off */
	u32 rest_clocks[2];
	u32 jobs_3d;	       /* 3D jobs in the engine at once */
	bool reset_pauses_bif; /* HW-BOOT-005 */
	bool twod;	       /* the 2D core and its request base */
};

extern const struct poulsback_gpu poulsback_sgx535, poulsback_sgx545;

/* The code bank of WINDOW for the pixel or the vertex tasks. */
u32 poulsback_gpu_code_bank(const struct poulsback_gpu *gpu, u32 window, bool pixel);

const struct poulsback_gpu *poulsback_sgx_gpu(struct drm_device *dev);

#endif
