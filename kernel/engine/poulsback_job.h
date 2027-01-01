/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* One engine job, shared by SUBMIT, SUBMIT_2D and the executor: a TA -> 3D job, a raster-only 3D
 * job, or a 2D job (no scene). */
#ifndef POULSBACK_JOB_H
#define POULSBACK_JOB_H

#include "poulsback_mk_ring.h"
#include "poulsback_regtable.h"
#include "poulsback_scene.h"
#include "sgx535_engine121.h"
#include "sgx545_engine.h"

#include <drm/gpu_scheduler.h>
#include <drm/drm_mm.h>
#include <linux/kref.h>
#include <linux/list.h>

/* The client's registers of the phase, then the kernel's TA or raster sequence (a raster-only job's
 * is built at its start). SGX545 has the longer TA sequence, SGX535 the longer raster. */
#define POULSBACK_JOB_TA_ACTIONS (POULSBACK_REG_TA_SLOTS + SGX545_ENGINE_TA_ACTIONS)
#define POULSBACK_JOB_RASTER_ACTIONS (POULSBACK_REG_RASTER_SLOTS + SGX535_ENGINE121_RASTER_ACTIONS)

struct drm_device;
struct drm_file;
struct poulsback_exec_ctx;

struct poulsback_job {
	struct drm_sched_job base;
	struct poulsback_vm *vm;
	struct poulsback_scene *scene;
	/* Its context's entities, from its push (poulsback_exec_ctx_job_get). */
	struct poulsback_exec_ctx *ctx;
	struct dma_fence_cb snapshot_cb;
	struct list_head snapshot_link;
	struct dma_fence *snapshot_fence;
	u64 number; /* among its context's 3D or 2D jobs, from 1, in the order of their pushes */
	struct drm_gem_object **bos;
	u32 bo_count;
	struct sgx535_engine121_action *ta, *raster; /* in `programs` */
	u32 ta_count, raster_count;
	u32 clear_start, clear_count; /* scene root pages cleared before the TA */
	u32 region_array;	      /* the scene's region-header array its TA and raster use */
	u32 dpm;		      /* the DPM context its TA allocates in and its raster frees */
	/* `spare` is the fence's memory, allocated at submission so that nothing after queueing fails on
	 * capacity; run_job moves it to `done`. */
	struct dma_fence *spare, *done;
	/* 2D with every operation clipped away: `done` signals at the previous 2D fence's signal (fences
	 * of one context signal in order). */
	struct dma_fence_cb clip_cb;
	u32 events;
	u32 irqs_missed; /* events of it, or of its scene's running part, that a timeout served */
	/* On a core without a fault event, when the job's 2 s are over; 0 before the timer's first look
	 * at them. */
	u64 due_ns;
	/* An occlusion query: counter i goes to query_offset + 4 * i in `query` (one of `bos`). */
	struct drm_gem_object *query;
	u32 query_offset, query_mask;
	/* A partial render's inputs (docs/internals/kernel/engine.md#split-scenes). raster_client: the
	 * client's writes at the start of `raster`; state_table: the DPM state table's VA; continuation:
	 * BGOBJTAG, 0 for none; partials: the scene's partial renders so far; nostore: its own ZLSCTL has
	 * no store bit. */
	struct sgx535_engine121_scene_binding binding;
	u32 raster_client, state_table, planes, continuation, te_psg, partials;
	bool nostore;
	bool splits; /* it has what its partial renders need */
	/* On a core that raises the limit last: its last partial render freed fewer than two pages; its
	 * renders that left more than half of the pool in use. */
	bool split_little;
	u8 split_poor;
	/* The global list's own limit (0x628) while a lower one makes the TA stop for that list next; else
	 * 0. */
	u32 global_limit;
	/* SUBMIT's DRAW_MASK_CUT and its scratch (`mask`): the ZLS base values (low 28 address bits) of
	 * its depth and stencil planes. */
	bool mask_cut, mask;
	u32 mask_depth, mask_stencil;
	bool oom_resumed, held, twod;
	/* No TA, no DPM context, no parameter pages; ends at pixel end
	 * (docs/internals/kernel/engine.md#raster-only-jobs). */
	bool raster_only;
	/* Its TA may sample textures (no TA_NO_TEXTURES): it starts only with no raster ahead of it queued
	 * or running. */
	bool ta_samples;
	/* Its TA started beside a raster whose 3D USSE did not drain: it starts again only with no raster
	 * ahead of it queued or running. */
	bool ta_alone;
	/* Its TA ran out of memory, or ran a split: the scene root may hold tail pointers after it. */
	bool ta_oom, ta_split;
	/* 2D: `fed` words written, the BLIT_STATUS count at the start and its expected delta. */
	u32 *words;
	u32 count, fed, start, expected;
	/* SUBMIT's entry, the TA's start work, the raster's or the 2D job's start work. */
	u64 submit_ns, ta_start_ns, run_start_ns;
	/* Its key in the engine transition records. */
	u32 serial;
	/* In `programs`; NULL without the MK and for a raster-only job. */
	struct poulsback_mk_quad *mk_quads;
	/* mk_dpm_word_idx: the DPM_CONTEXT_ID word of the quads, filled in at the TA's start, which
	 * decides the job's DPM context. */
	u32 mk_ta_quads, mk_r3d_quads, mk_dpm_word_idx;
	/* The MK job chain, under the engine IRQ lock: the entry's id while armed (0: not armed), the
	 * r3d_done_seq the MK starts it at, the ta3d_jobs count at its hand-off and its TA's DPM context
	 * selector. chain_dep: its push waited for another context's fence. */
	u32 chain_id, chain_wait, chain_expect, chain_dpm_id;
	bool chain_dep;
	/* Counted in the engine's twod_blocked until it runs or is freed
	 * (poulsback_engine_twod_prepare_push). */
	bool push_blocked;
	/* run_job waits for a recovery, the power lock or the SGX's wake: not on the GPU yet. Cleared
	 * under the IRQ lock. */
	bool waking;
	/* 3D jobs only, allocated with the job: the TA program, the raster one, then the MK quads. */
	struct sgx535_engine121_action programs[];
};

/* Drops everything the job references (bo_count counts only resolved BOs) and frees it. */
void poulsback_job_release(struct poulsback_job *job);
/* A held job once a recovery made the engine ready again: its BOs and scene stay referenced for
 * good and never count as reclaimable at an admission. */
void poulsback_job_retain(struct poulsback_job *job);
/* FILE's context HANDLE for one submission, held until poulsback_exec_ctx_put (a destroyed context
 * lives until its last holder): its 3D entity with its scene (also held) when SCENE is given, else
 * its 2D entity. A job is armed and pushed with poulsback_exec_ctx_lock held, so that jobs reach
 * the entity in the order of their fences. */
int poulsback_exec_context(struct drm_device *dev, struct drm_file *file, u32 handle,
			   struct poulsback_exec_ctx **held, struct drm_sched_entity **entity,
			   struct poulsback_scene **scene);
void poulsback_exec_ctx_lock(struct poulsback_exec_ctx *ctx);
void poulsback_exec_ctx_unlock(struct poulsback_exec_ctx *ctx);
void poulsback_exec_ctx_put(struct poulsback_exec_ctx *ctx);
/* JOB's hold on CTX's entities, from just before its push to its release (a held job keeps it); the
 * context's users need not hold it. */
void poulsback_exec_ctx_job_get(struct poulsback_job *job, struct poulsback_exec_ctx *ctx);
void poulsback_exec_ctx_track(struct poulsback_job *job, struct dma_fence *fence);
void poulsback_exec_ctx_job_put(struct poulsback_job *job);
#endif
