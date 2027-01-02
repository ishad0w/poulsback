// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_bo.h"
#include "poulsback_engine.h"
#include "poulsback_errsite.h"
#include "poulsback_debug.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_job.h"
#include "poulsback_transition.h"
#include "poulsback_sched_compat.h"
#include "poulsback_sched_resv.h"
#include "poulsback_regtable.h"
#include "poulsback_sgx_regs.h"
#include "poulsback_file.h"
#include "poulsback_gpu.h"
#include "poulsback_twod.h"
#include "poulsback_vm.h"
#include "poulsback_vm_layout.h"

#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_syncobj.h>
#include <linux/dma-resv.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/ww_mutex.h>

/* The request is validated once here; the executor runs what this builds without re-checking it. */

/* A phase's ZLS words: the bases bound so far (bits 0-3, across both phases), and the raster
 * phase's ZLSCTL, the BO of each base and of 0xcb0 (1-based, 0: none) and 0xcb0's window (the top 4
 * address bits). */
struct submit_zls {
	u32 bound, ctl, bo[4], high_bo, high, stencil_store;
};
/* One phase's registers against the table, and the ZLS bases against their BOs
 * (docs/internals/kernel/engine.md#submit-limits-and-zls-bases): an access past a base's extent
 * would be a BIF fault, one outside 0xcb0's window would land below the address space or in another
 * range, and a store base's BO not listed WRITE would get only a read fence. */
static int submit_regs(const struct poulsback_reg_table *table, const struct poulsback_submit *args,
		       u64 user, u32 count, const struct poulsback_submit_bo *bos,
		       const struct poulsback_bo_span *spans, struct sgx535_engine121_action *out,
		       u32 *written, struct submit_zls *zls, struct poulsback_mk_packer *packer,
		       u32 *out_te_psg)
{
	struct poulsback_submit_reg regs[POULSBACK_SUBMIT_MAX_REGS];
	u64 zls_room[4] = {0}, zls_bytes, zls_va[4] = {0};
	u32 i, seen = 0, zlsctl = 0, zls_bo[4] = {0}, high_bo = 0, high = 0;
	BUILD_BUG_ON(POULSBACK_REG_TA_SLOTS > POULSBACK_SUBMIT_MAX_REGS ||
		     POULSBACK_REG_RASTER_SLOTS > POULSBACK_SUBMIT_MAX_REGS);
	/* More registers than slots would set one twice. */
	if (count > table->slots)
		return POULSBACK_REFUSE(-EINVAL);
	if (copy_from_user(regs, u64_to_user_ptr(user), count * sizeof(regs[0])))
		return -EFAULT;
	for (i = 0; i < count; i++) {
		struct poulsback_reg_request r = {
			.offset = regs[i].offset,
			.value = regs[i].value,
			.raster_only = args->flags & POULSBACK_SUBMIT_RASTER_ONLY,
		};
		u32 value;
		if (regs[i].bo) {
			u32 index = regs[i].bo - 1;
			if (index >= args->bo_count || regs[i].bo_offset >= spans[index].size)
				return POULSBACK_REFUSE(-EINVAL);
			r.has_va = 1;
			r.va = spans[index].va + regs[i].bo_offset;
			if (regs[i].offset >= REG_ZLS_DEPTH_LOAD &&
			    regs[i].offset <= REG_ZLS_STENCIL_STORE) {
				u32 base = (regs[i].offset - REG_ZLS_DEPTH_LOAD) / 4;
				if ((regs[i].offset == REG_ZLS_DEPTH_STORE ||
				     regs[i].offset == REG_ZLS_STENCIL_STORE) &&
				    !(bos[index].flags & POULSBACK_SUBMIT_BO_WRITE))
					return POULSBACK_REFUSE(-EINVAL);
				zls->bound |= 1U << base;
				zls_room[base] = spans[index].size - regs[i].bo_offset;
				zls_bo[base] = regs[i].bo;
				zls_va[base] = r.va;
				if (regs[i].offset == REG_ZLS_STENCIL_STORE)
					zls->stencil_store = regs[i].value;
			}
			if (regs[i].offset == REG_ZLS_HIGH) {
				high_bo = regs[i].bo;
				high = (u32)r.va & 0xf0000000U;
			}
		} else if (regs[i].bo_offset) {
			return POULSBACK_REFUSE(-EINVAL);
		}
		if (poulsback_reg_resolve(table, &r, &seen, &value))
			return POULSBACK_REFUSE(-EINVAL);
		out[i] = (struct sgx535_engine121_action){SGX535_ENGINE121_WRITE, regs[i].offset,
							  value, 0};
		if (packer)
			(void)poulsback_mk_packer_write(packer, regs[i].offset, value, 0);
		if (regs[i].offset == REG_ISP_ZLSCTL)
			zlsctl = value;
		if (out_te_psg && regs[i].offset == 0x218)
			*out_te_psg = value;
	}
	zls_bytes = poulsback_reg_zls_bytes(table->depth, zlsctl, args->width, args->height);
	for (i = 0; i < 4; i++) {
		if (i == POULSBACK_REG_STENCIL_LOAD)
			zls_bytes >>= table->depth->stencil_shift;
		if ((zlsctl & table->depth->uses[i]) && !zls_bo[i])
			return POULSBACK_REFUSE(-EINVAL);
		if (zls_bo[i] &&
		    (zls_room[i] < zls_bytes || !high_bo || (zls_va[i] & 0xf0000000U) != high ||
		     ((zls_va[i] + zls_bytes - 1) & 0xf0000000U) != high))
			return POULSBACK_REFUSE(-EINVAL);
	}
	/* An incomplete table would leave an earlier job's stream base or raster state in place. */
	if (!poulsback_reg_complete(table, seen))
		return POULSBACK_REFUSE(-EINVAL);
	zls->ctl = zlsctl;
	for (i = 0; i < 4; i++)
		zls->bo[i] = zls_bo[i];
	zls->high_bo = high_bo;
	zls->high = high;
	*written = count;
	return 0;
}

/* What a partial render of the job needs (docs/internals/kernel/engine.md#split-scenes). No planes
 * unless each has both bases its partial renders load and store bound. A job without a continuation
 * cannot be split, nor one without planes but where the core allows it (split_planeless). */
static int submit_split(const struct poulsback_gpu_programs *programs,
			const struct poulsback_reg_table *raster, struct poulsback_job *job,
			const struct poulsback_submit *args, const struct poulsback_bo_span *spans,
			const struct submit_zls *zls)
{
	const u32 bo = args->continuation & POULSBACK_SUBMIT_CONTINUATION_BO;
	const u32 planes =
		poulsback_reg_planes(raster->depth, zls->ctl, zls->stencil_store, args->width);
	const u32 need = (planes & POULSBACK_REG_PLANE_DEPTH ? 0x3U : 0) |
			 (planes & POULSBACK_REG_PLANE_STENCIL ? 0xcU : 0);
	u32 seen = 0;
	if (args->continuation &
	    ~(POULSBACK_SUBMIT_CONTINUATION_BO | POULSBACK_SUBMIT_CONTINUATION_TSP))
		return POULSBACK_REFUSE(-EINVAL);
	if (bo) {
		struct poulsback_reg_request r = {
			.offset = 0x4c4,
			.value = args->continuation & POULSBACK_SUBMIT_CONTINUATION_TSP,
			.has_va = 1,
		};
		if (bo > args->bo_count)
			return POULSBACK_REFUSE(-EINVAL);
		r.va = spans[bo - 1].va;
		if (poulsback_reg_resolve(raster, &r, &seen, &job->continuation))
			return POULSBACK_REFUSE(-EINVAL);
	} else if (args->continuation) {
		return POULSBACK_REFUSE(-EINVAL);
	}
	job->planes = (zls->bound & need) == need ? planes : 0;
	/* a job without a depth word says that its draws leave nothing in depth or stencil */
	job->splits = job->continuation &&
		      (job->planes || (programs->split_planeless && !zls->ctl && !zls->bound));
	job->nostore = !(zls->ctl & (raster->depth->uses[POULSBACK_REG_DEPTH_STORE] |
				     raster->depth->uses[POULSBACK_REG_STENCIL_STORE]));
	job->state_table = poulsback_scene_state_table(job->scene);
	return 0;
}

/* The draw-mask scratch (docs/internals/kernel/engine.md#the-draw-mask-across-partial-renders): an
 * F32Z depth plane at offset 0 and a 1-byte stencil plane at mask_stencil, both inside 0xcb0's
 * window. Runs after submit_split, whose planes decide whether the job must name one. */
static int submit_mask(const struct poulsback_gpu_programs *programs,
		       const struct poulsback_reg_depth_word *word, struct poulsback_job *job,
		       const struct poulsback_submit *args, const struct poulsback_submit_bo *bos,
		       const struct poulsback_bo_span *spans, const struct submit_zls *zls)
{
	const u32 index = args->mask_bo - 1U;
	u64 depth, end, va;
	u32 i;
	job->mask_cut = args->flags & POULSBACK_SUBMIT_DRAW_MASK_CUT;
	if (!args->mask_bo) {
		if (args->mask_stencil)
			return POULSBACK_REFUSE(-EINVAL);
		/* A job that can split would lose its mask across a partial render: refused before
		 * publication. */
		return job->mask_cut && job->splits &&
				       !(programs->split_keeps_mask &&
					 (job->planes & POULSBACK_REG_PLANE_DEPTH))
			       ? POULSBACK_REFUSE(-ENOSPC)
			       : 0;
	}
	if (programs->split_keeps_mask || !job->mask_cut || index >= args->bo_count ||
	    !(bos[index].flags & POULSBACK_SUBMIT_BO_WRITE) || (args->mask_stencil & 15U))
		return POULSBACK_REFUSE(-EINVAL);
	/* By list index: a BO listed twice is refused at job_push's lock. */
	for (i = 0; i < 4; i++)
		if (zls->bo[i] == args->mask_bo)
			return POULSBACK_REFUSE(-EINVAL);
	if (zls->high_bo == args->mask_bo)
		return POULSBACK_REFUSE(-EINVAL);
	depth = poulsback_reg_zls_bytes(word, zls->ctl & ~word->formats, args->width, args->height);
	end = args->mask_stencil + depth / 4U;
	va = spans[index].va;
	if (args->mask_stencil < depth || end > spans[index].size || !zls->high_bo || (va & 15U) ||
	    (va & 0xf0000000ULL) != zls->high || ((va + end - 1U) & ~0x0fffffffULL) != zls->high)
		return POULSBACK_REFUSE(-EINVAL);
	job->mask = true;
	job->mask_depth = (u32)va & 0x0fffffffU;
	job->mask_stencil = (u32)(va + args->mask_stencil) & 0x0fffffffU;
	return 0;
}

/* A raster-only job's raster (docs/internals/kernel/engine.md#raster-only-jobs): the client's
 * raster table; its start builds the raster program after it, once its region table has an address.
 * Only the background object and the pixel program draw: ZLSCTL 0 and IPFMISC PROCESSEMPTY are
 * required. */
static int submit_raster_only(const struct poulsback_reg_table *raster, struct poulsback_job *job,
			      const struct poulsback_submit *args,
			      const struct poulsback_submit_bo *bos,
			      const struct poulsback_bo_span *spans,
			      const struct sgx535_engine121_scene_binding *binding)
{
	struct submit_zls zls = {0};
	u32 n = 0, i;
	bool empty = false;
	int ret = submit_regs(raster, args, args->raster_regs, args->raster_reg_count, bos, spans,
			      job->raster, &n, &zls, NULL, NULL);
	if (ret)
		return ret;
	for (i = 0; i < n; i++)
		if (job->raster[i].offset == REG_ISP_IPFMISC)
			empty = job->raster[i].value & IPFMISC_PROCESSEMPTY;
	if (zls.ctl || !empty)
		return POULSBACK_REFUSE(-EINVAL);
	job->raster_client = n;
	job->binding = *binding;
	job->raster_only = true;
	return 0;
}

static u64 submit_lap(u64 *mark)
{
	const u64 now = ktime_get_ns(), ns = now - *mark;
	*mark = now;
	return ns;
}

void poulsback_job_release(struct poulsback_job *job)
{
	u32 i;
	for (i = 0; i < job->bo_count; i++)
		poulsback_bo_release(job->bos[i], job->vm);
	kvfree(job->bos);
	kvfree(job->words);
	poulsback_scene_put(job->scene);
	poulsback_vm_put(job->vm);
	if (sgx535_debug_on(SGX535_DEBUG_MMU))
		pr_debug("poulsback: %s job=%px vm=%px bos=%u held=%u "
			 "fence=%px context=%llu seqno=%llu\n",
			 __func__, job, job->vm, job->bo_count, (u32)job->held, job->done,
			 job->done ? job->done->context : 0, job->done ? job->done->seqno : 0);
	if (job->done)
		dma_fence_put(job->done);
	kfree(job->spare);
	/* Last: in free_job it may destroy the context's entities. */
	poulsback_exec_ctx_job_put(job);
	kfree(job);
}

void poulsback_job_retain(struct poulsback_job *job)
{
	u32 i;
	for (i = 0; i < job->bo_count; i++)
		poulsback_bo_retain(job->bos[i]);
	poulsback_scene_retain(job->scene);
}

/* Brings the engine up on first use. Returns a job of BYTES with CONTEXT and its ENTITY held (and
 * its scene when SCENE), or an ERR_PTR with nothing held. */
static struct poulsback_job *job_begin(struct drm_device *dev, struct drm_file *file, u32 context,
				       size_t bytes, bool scene, struct poulsback_engine **engine,
				       struct poulsback_exec_ctx **ctx,
				       struct drm_sched_entity **entity)
{
	struct poulsback_job *job;
	int ret;
	*engine = poulsback_engine_get(dev);
	if (IS_ERR(*engine))
		return ERR_CAST(*engine);
	if (poulsback_engine_vm_lost(*engine, poulsback_file_vm(file)))
		return ERR_PTR(POULSBACK_ERRSITE(-EIO));
	job = kmalloc(bytes, GFP_KERNEL);
	if (!job)
		return ERR_PTR(-ENOMEM);
	memset(job, 0, sizeof(*job));
	job->spare = kzalloc(sizeof(*job->spare), GFP_KERNEL);
	if (!job->spare) {
		kfree(job);
		return ERR_PTR(-ENOMEM);
	}
	job->vm = poulsback_vm_get(poulsback_file_vm(file));
	ret = poulsback_exec_context(dev, file, context, ctx, entity, scene ? &job->scene : NULL);
	if (ret) {
		poulsback_job_release(job);
		return ERR_PTR(ret);
	}
	return job;
}

#define SUBMIT_WRITE_WORDS ((POULSBACK_SUBMIT_MAX_BOS + 63U) / 64U)
static void write_set(u64 *writes, u32 i)
{
	writes[i >> 6] |= 1ULL << (i & 63U);
}
static bool write_test(const u64 *writes, u32 i)
{
	return (writes[i >> 6] >> (i & 63U) & 1U) != 0;
}

/* A BO listed twice is refused only at job_push's reservation lock. */
static int job_resolve(struct poulsback_job *job, struct drm_file *file,
		       const struct poulsback_submit_bo *bos, u32 count, u32 allowed,
		       struct poulsback_bo_span *spans, u64 *writes)
{
	u32 i;
	int ret;
	for (i = 0; i < SUBMIT_WRITE_WORDS; i++)
		writes[i] = 0;
	for (i = 0; i < count; i++) {
		if (bos[i].flags & ~allowed)
			return POULSBACK_REFUSE(-EINVAL);
		ret = poulsback_bo_resolve(file, bos[i].handle, &job->bos[i], &spans[i].va,
					   &spans[i].size);
		if (ret)
			return ret;
		job->bo_count = i + 1;
		if (!(bos[i].flags & POULSBACK_SUBMIT_BO_WRITE))
			continue;
		/* Nothing a job writes, the query counters included, may be shader code. */
		if (spans[i].va - POULSBACK_VM_CODE_VA <
		    POULSBACK_VM_CODE_WINDOWS * POULSBACK_VM_CODE_BANK)
			return POULSBACK_REFUSE(-EINVAL);
		write_set(writes, i);
	}
	return 0;
}

static atomic_t job_serials;

/* Queues a built job on CTX's entity behind the in-syncobj and the BOs' reservations. On failure
 * nothing is armed and the caller frees the job. */
static int job_push(struct poulsback_engine *engine, struct poulsback_job *job,
		    struct poulsback_exec_ctx *ctx, struct drm_sched_entity *entity,
		    struct drm_file *file, u32 in_syncobj, u32 out_syncobj, const u64 *writes)
{
	struct ww_acquire_ctx acquire;
	struct drm_syncobj *out = NULL;
	struct dma_fence *fence;
	u32 i;
	int ret;
	poulsback_transitions_prepare();
	if (out_syncobj) {
		out = drm_syncobj_find(file, out_syncobj);
		if (!out)
			return POULSBACK_REFUSE(-ENOENT);
	}
	ret = poulsback_sched_job_init(&job->base, entity, file);
	if (ret)
		goto put;
	if (in_syncobj) {
		ret = drm_syncobj_find_fence(file, in_syncobj, 0, 0, &fence);
		if (!ret)
			ret = drm_sched_job_add_dependency(&job->base, fence);
		if (ret)
			goto cleanup;
	}
	/* The one check that each BO is listed once: the ww lock refuses a
	 * reservation this acquire context already holds. */
	ret = drm_gem_lock_reservations(job->bos, job->bo_count, &acquire);
	if (ret == -EALREADY)
		ret = POULSBACK_REFUSE(-EINVAL);
	if (ret)
		goto cleanup;
	for (i = 0; i < job->bo_count && !ret; i++) {
		ret = dma_resv_reserve_fences(job->bos[i]->resv, 1);
		if (!ret)
			ret = poulsback_sched_job_add_resv(&job->base, job->bos[i]->resv,
							   write_test(writes, i));
	}
	if (ret) {
		drm_gem_unlock_reservations(job->bos, job->bo_count, &acquire);
		goto cleanup;
	}
	/* Taken with the reservations held; nothing waits for one under it. */
	poulsback_exec_ctx_lock(ctx);
	drm_sched_job_arm(&job->base);
	fence = dma_fence_get(&job->base.s_fence->finished);
	for (i = 0; i < job->bo_count; i++)
		dma_resv_add_fence(job->bos[i]->resv, fence,
				   write_test(writes, i) ? DMA_RESV_USAGE_WRITE
							 : DMA_RESV_USAGE_READ);
	drm_gem_unlock_reservations(job->bos, job->bo_count, &acquire);
	/* Until its release: the scheduler may free it as soon as it is pushed. */
	poulsback_exec_ctx_job_get(job, ctx);
	poulsback_exec_ctx_track(job, fence);
	if (job->twod)
		poulsback_engine_twod_prepare_push(engine, job, fence);
	else
		poulsback_engine_prepare_push3d(job, fence);
	job->serial = (u32)atomic_inc_return(&job_serials);
	poulsback_transition(job->twod ? POULSBACK_TRANSITION_SUBMIT2D
				       : POULSBACK_TRANSITION_SUBMIT3D,
			     job->serial, poulsback_file_id(file));
	drm_sched_entity_push_job(&job->base);
	poulsback_exec_ctx_unlock(ctx);
	if (out)
		drm_syncobj_replace_fence(out, fence);
	dma_fence_put(fence);
	goto put;
cleanup:
	drm_sched_job_cleanup(&job->base);
put:
	if (out)
		drm_syncobj_put(out);
	return ret;
}

int poulsback_submit_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_submit *args = data;
	struct poulsback_submit_bo *bos = NULL;
	struct sgx535_engine121_scene_binding binding;
	struct sgx535_engine121_raster tail = {0};
	struct sgx535_engine121_scene sizes;
	const struct poulsback_gpu *gpu = poulsback_sgx_gpu(dev);
	const struct poulsback_gpu_programs *programs = gpu->programs;
	const struct poulsback_reg_table *registers = gpu->registers;
	struct poulsback_exec_ctx *ctx;
	struct drm_sched_entity *entity;
	struct poulsback_engine *engine;
	struct poulsback_job *job;
	struct poulsback_bo_span *spans;
	struct poulsback_mk_packer packer;
	u64 writes[SUBMIT_WRITE_WORDS] = {0}, start = ktime_get_ns(), mark = start;
	u64 phase_ns[POULSBACK_SUBMIT_PHASES] = {0};
	struct submit_zls zls = {0};
	size_t built = 0;
	u32 n = 0;
	const bool raster_only = args->flags & POULSBACK_SUBMIT_RASTER_ONLY;
	bool pack;
	int ret, idx;
	if (args->abi != POULSBACK_EXEC_ABI ||
	    (args->flags & ~(POULSBACK_SUBMIT_RASTER_ONLY | POULSBACK_SUBMIT_TA_NO_TEXTURES |
			     POULSBACK_SUBMIT_DRAW_MASK_CUT)) ||
	    !args->context || !args->width || !args->height ||
	    args->width > POULSBACK_SUBMIT_MAX_SIZE || args->height > POULSBACK_SUBMIT_MAX_SIZE ||
	    !args->bo_count || args->bo_count > POULSBACK_SUBMIT_MAX_BOS)
		return POULSBACK_REFUSE(-EINVAL);
	if (raster_only &&
	    ((args->flags & (POULSBACK_SUBMIT_TA_NO_TEXTURES | POULSBACK_SUBMIT_DRAW_MASK_CUT)) ||
	     args->ta_reg_count || args->query_bo || args->query_offset || args->query_mask ||
	     args->continuation || args->mask_bo || args->mask_stencil))
		return POULSBACK_REFUSE(-EINVAL);
	if (programs->scene(args->width, args->height, &sizes))
		return POULSBACK_REFUSE(-EINVAL);
	if (!drm_dev_enter(dev, &idx))
		return POULSBACK_ERRSITE(-ENODEV);
	BUILD_BUG_ON(sizeof(struct sgx535_engine121_action) % sizeof(struct poulsback_mk_quad));
	BUILD_BUG_ON(SGX545_ENGINE_TA_ACTIONS < SGX535_ENGINE121_TA_ACTIONS ||
		     SGX535_ENGINE121_RASTER_ACTIONS < SGX545_ENGINE_RASTER_ACTIONS);
	job = job_begin(dev, file, args->context,
			struct_size(job, programs,
				    POULSBACK_JOB_TA_ACTIONS + POULSBACK_JOB_RASTER_ACTIONS) +
				POULSBACK_MK_JOB_MAX_QUADS * sizeof(struct poulsback_mk_quad),
			true, &engine, &ctx, &entity);
	if (IS_ERR(job)) {
		ret = PTR_ERR(job);
		goto exit;
	}
	phase_ns[POULSBACK_SUBMIT_BEGIN] = submit_lap(&mark);
	pack = !raster_only && poulsback_engine_mk_enabled(engine);
	job->ta = job->programs;
	job->raster = job->programs + POULSBACK_JOB_TA_ACTIONS;
	job->mk_quads =
		pack ? (struct poulsback_mk_quad *)(job->programs + POULSBACK_JOB_TA_ACTIONS +
						    POULSBACK_JOB_RASTER_ACTIONS)
		     : NULL;

	/* One block: the request's list, then the VA and size each BO resolved to. */
	BUILD_BUG_ON(sizeof(*bos) % sizeof(u64));
	bos = kvmalloc_array(args->bo_count, sizeof(*bos) + sizeof(*spans), GFP_KERNEL);
	job->bos = kvcalloc(args->bo_count, sizeof(*job->bos), GFP_KERNEL);
	if (!bos || !job->bos) {
		ret = -ENOMEM;
		goto free;
	}
	spans = (struct poulsback_bo_span *)(bos + args->bo_count);
	if (copy_from_user(bos, u64_to_user_ptr(args->bos), args->bo_count * sizeof(*bos))) {
		ret = -EFAULT;
		goto free;
	}
	ret = job_resolve(job, file, bos, args->bo_count, POULSBACK_SUBMIT_BO_WRITE, spans, writes);
	if (ret)
		goto free;
	if (args->query_bo || args->query_offset || args->query_mask) {
		const u32 q = args->query_bo - 1u;
		if (!args->query_bo || q >= args->bo_count || !args->query_mask ||
		    args->query_mask > 0xffu || (args->query_offset & 3u) ||
		    !(bos[q].flags & POULSBACK_SUBMIT_BO_WRITE) ||
		    (u64)args->query_offset + 32u > spans[q].size ||
		    !poulsback_bo_cpu_wb(job->bos[q])) {
			ret = POULSBACK_REFUSE(-EINVAL);
			goto free;
		}
		job->query = job->bos[q];
		job->query_offset = args->query_offset;
		job->query_mask = args->query_mask;
	}
	phase_ns[POULSBACK_SUBMIT_RESOLVE] = submit_lap(&mark);

	/* without TA_NO_TEXTURES the TA may read what rasters ahead write */
	job->ta_samples = !raster_only && !(args->flags & POULSBACK_SUBMIT_TA_NO_TEXTURES);
	job->region_array = raster_only ? 0 : (u32)atomic_inc_return(&job->scene->arrays) & 1;
	binding = (struct sgx535_engine121_scene_binding){
		.storage = 1,
		.gpu_va_bytes = job->scene->node.start,
		.allocation_bytes = job->scene->node.size,
		.width = args->width,
		.height = args->height,
		.region_array = job->region_array,
		/* Every job has the largest render's layout: two jobs of different sizes may be in flight in one
		 * scene. */
		.layout_width = POULSBACK_SUBMIT_MAX_SIZE,
		.layout_height = POULSBACK_SUBMIT_MAX_SIZE,
	};
	if (raster_only) {
		ret = submit_raster_only(&registers[POULSBACK_REG_RASTER], job, args, bos, spans,
					 &binding);
		goto push;
	}
	ret = poulsback_vm_links_alloc(job->vm);
	if (ret)
		goto free;
	/* A failure of the packer sticks; the last call reports it. */
	if (pack)
		poulsback_mk_packer_init(&packer, job->mk_quads, POULSBACK_MK_JOB_MAX_QUADS);
	ret = submit_regs(&registers[POULSBACK_REG_TA], args, args->ta_regs, args->ta_reg_count,
			  bos, spans, job->ta, &n, &zls, pack ? &packer : NULL, &job->te_psg);
	if (!ret && programs->ta(&binding, job->ta + n, POULSBACK_JOB_TA_ACTIONS - n, &built))
		ret = POULSBACK_REFUSE(-EINVAL);
	job->ta_count = n + built;
	if (!ret && pack) {
		(void)poulsback_mk_packer_ta_finish(&packer, gpu->microkernel, job->ta + n, built);
		job->mk_ta_quads = packer.count;
		(void)poulsback_mk_packer_r3d_begin(&packer, gpu->raster_begin.list,
						    gpu->raster_begin.count, job->query_mask,
						    &job->mk_dpm_word_idx);
	}
	if (!ret)
		ret = submit_regs(&registers[POULSBACK_REG_RASTER], args, args->raster_regs,
				  args->raster_reg_count, bos, spans, job->raster, &n, &zls,
				  pack ? &packer : NULL, NULL);
	job->raster_client = n;
	/* The TA's DPM context stays loaded for the 3D, which frees its pages. The full raster program
	 * would load a state table this TA never stored, and the pages would leak. */
	if (!ret && sgx535_engine121_regions(programs->scene, &binding, &tail))
		ret = POULSBACK_REFUSE(-EINVAL);
	if (!ret) {
		built = programs->raster(&tail, job->raster + n);
		job->raster_count = n + built;
		job->binding = binding;
	}
	if (!ret && pack) {
		if (poulsback_mk_packer_r3d_finish(&packer, gpu->microkernel, job->raster + n,
						   built))
			ret = POULSBACK_REFUSE(-EINVAL);
		job->mk_r3d_quads = packer.count - job->mk_ta_quads;
	}
	if (!ret)
		ret = submit_split(programs, &registers[POULSBACK_REG_RASTER], job, args, spans,
				   &zls);
	if (!ret)
		ret = submit_mask(programs, registers[POULSBACK_REG_RASTER].depth, job, args, bos,
				  spans, &zls);
	job->clear_start = sizes.clear_page_start;
	job->clear_count = sizes.clear_page_count;
push:
	job->submit_ns = start;
	phase_ns[POULSBACK_SUBMIT_BUILD] = submit_lap(&mark);
	if (!ret)
		ret = job_push(engine, job, ctx, entity, file, args->in_syncobj, args->out_syncobj,
			       writes);
	if (!ret) {
		phase_ns[POULSBACK_SUBMIT_PUSH] = submit_lap(&mark);
		poulsback_engine_account_submit(engine, phase_ns, args->bo_count);
		goto exit_arrays;
	}
free:
	poulsback_job_release(job);
exit_arrays:
	kvfree(bos);
	poulsback_exec_ctx_put(ctx);
exit:
	drm_dev_exit(idx);
	return ret;
}

/* The planner checks and encodes the operations here, at the trust boundary; the executor only
 * feeds the words (docs/internals/kernel/engine.md#2d-jobs). */
int poulsback_submit_2d_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_submit_2d *args = data;
	struct poulsback_2d_surface surfaces[POULSBACK_2D_MAX_SURFACES];
	struct poulsback_submit_bo bos[POULSBACK_2D_MAX_BOS];
	struct poulsback_bo_span spans[POULSBACK_2D_MAX_BOS];
	u64 writes[SUBMIT_WRITE_WORDS] = {0};
	struct poulsback_2d_op *ops = NULL;
	struct poulsback_twod_plan plan;
	struct poulsback_exec_ctx *ctx;
	struct drm_sched_entity *entity;
	struct poulsback_engine *engine;
	struct poulsback_job *job;
	u64 start = ktime_get_ns();
	u32 capacity;
	int ret, idx;
	if (!poulsback_sgx_gpu(dev)->twod)
		return POULSBACK_REFUSE(-EOPNOTSUPP);
	if (args->abi != POULSBACK_EXEC_ABI || args->flags || !args->context || !args->bo_count ||
	    args->bo_count > POULSBACK_2D_MAX_BOS || !args->surface_count ||
	    args->surface_count > POULSBACK_2D_MAX_SURFACES || !args->op_count ||
	    args->op_count > POULSBACK_2D_MAX_OPS)
		return POULSBACK_REFUSE(-EINVAL);
	if (!poulsback_reserved_clear(args->reserved, ARRAY_SIZE(args->reserved)))
		return POULSBACK_REFUSE(-EINVAL);
	if (copy_from_user(bos, u64_to_user_ptr(args->bos), args->bo_count * sizeof(*bos)) ||
	    copy_from_user(surfaces, u64_to_user_ptr(args->surfaces),
			   args->surface_count * sizeof(*surfaces)))
		return -EFAULT;
	if (!drm_dev_enter(dev, &idx))
		return POULSBACK_ERRSITE(-ENODEV);
	job = job_begin(dev, file, args->context, sizeof(*job), false, &engine, &ctx, &entity);
	if (IS_ERR(job)) {
		ret = PTR_ERR(job);
		goto exit;
	}
	job->twod = true;
	if (sgx535_debug_on(SGX535_DEBUG_MMU))
		pr_debug("poulsback: %s job=%px file=%px vm=%px\n", __func__, job, file, job->vm);
	capacity = POULSBACK_TWOD_WORDS(args->op_count);
	ops = kvmalloc_array(args->op_count, sizeof(*ops), GFP_KERNEL);
	job->words = kvmalloc_array(capacity, sizeof(*job->words), GFP_KERNEL);
	job->bos = kvcalloc(args->bo_count, sizeof(*job->bos), GFP_KERNEL);
	if (!ops || !job->words || !job->bos) {
		ret = -ENOMEM;
		goto free;
	}
	if (copy_from_user(ops, u64_to_user_ptr(args->ops), args->op_count * sizeof(*ops))) {
		ret = -EFAULT;
		goto free;
	}
	/* Reads and writes come from the operations. */
	ret = job_resolve(job, file, bos, args->bo_count, 0, spans, writes);
	if (ret)
		goto free;
	switch (poulsback_twod_plan(spans, args->bo_count, surfaces, args->surface_count, ops,
				    args->op_count, job->words, capacity, &plan)) {
	case POULSBACK_TWOD_OK:
		break;
	case POULSBACK_TWOD_UNSUPPORTED:
		ret = POULSBACK_REFUSE(-EOPNOTSUPP);
		goto free;
	default:
		ret = POULSBACK_REFUSE(-EINVAL);
		goto free;
	}
	job->count = plan.count;
	job->expected = plan.expected;
	job->submit_ns = start;
	{
		u64 twod_writes[SUBMIT_WRITE_WORDS] = {plan.writes};
		ret = job_push(engine, job, ctx, entity, file, args->in_syncobj, args->out_syncobj,
			       twod_writes);
	}
	if (!ret) {
		poulsback_engine_account_submit_2d(engine, ktime_get_ns() - start);
		goto exit_ops;
	}
free:
	poulsback_job_release(job);
exit_ops:
	kvfree(ops);
	poulsback_exec_ctx_put(ctx);
exit:
	drm_dev_exit(idx);
	return ret;
}
