// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_compat.h"
#include "poulsback_engine.h"
#include "poulsback_errsite.h"
#include "poulsback_debug.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_job.h"
#include "poulsback_file.h"
#include "poulsback_gpu.h"
#include "poulsback_vm.h"

#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_syncobj.h>
#include <drm/gpu_scheduler.h>
#include <linux/dma-fence-array.h>
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>

#define FILE_CONTEXTS 64U

/* A file's execution contexts, each with a 3D and a 2D entity on separate schedulers. Only the
 * buffers' reservations order a context's 3D jobs against its 2D jobs. */
struct poulsback_exec_file {
	struct mutex lock;
	struct idr contexts;
	u32 count;
};

/* `ref`: the file's table and each submission from lookup to push; the last user lets the scene go.
 * `entities`: one count for all users and one for each pushed job until its release, so both
 * entities outlive every job pushed to them: the scheduler still uses an entity after it pops the
 * entity's last job, until that job's run_job returns, and drm_sched_entity_fini need not wait for
 * that once the queue is empty (6.1). `push` is held from arming a job to pushing it: the entities
 * get their jobs in the order of the jobs' fences (drm_sched_entity_push_job). */
struct poulsback_exec_ctx {
	struct kref ref, entities;
	struct mutex push;
	spinlock_t snapshot_lock;
	struct list_head snapshot_jobs;
	struct dma_fence *snapshot_error;
	size_t snapshot_count;
	u64 tracked[2]; /* the jobs pushed so far, 3D and 2D */
	struct drm_sched_entity entity, entity2d;
	struct poulsback_scene *scene;
	struct rcu_head rcu;
};

/* The scene is built on the first 3D submit outside exec->lock (the budget may wait for released
 * jobs) and published under it; of two racing builds the first published is the context's. */
int poulsback_exec_context(struct drm_device *dev, struct drm_file *file, u32 handle,
			   struct poulsback_exec_ctx **held, struct drm_sched_entity **entity,
			   struct poulsback_scene **scene)
{
	struct poulsback_exec_file *exec = poulsback_file_exec(file);
	struct poulsback_scene *built = NULL;
	struct poulsback_exec_ctx *ctx;
	if (!exec)
		return POULSBACK_ERRSITE(-ENODEV);
	mutex_lock(&exec->lock);
	ctx = idr_find(&exec->contexts, handle);
	if (ctx)
		kref_get(&ctx->ref);
	if (ctx && scene && !ctx->scene) {
		mutex_unlock(&exec->lock);
		built = poulsback_scene_create(poulsback_file_vm(file),
					       poulsback_sgx_gpu(dev)->programs);
		if (IS_ERR(built)) {
			poulsback_exec_ctx_put(ctx);
			return PTR_ERR(built);
		}
		mutex_lock(&exec->lock);
		if (!ctx->scene) {
			ctx->scene = built;
			built = NULL;
		}
	}
	if (ctx && scene) {
		kref_get(&ctx->scene->ref);
		*scene = ctx->scene;
	}
	mutex_unlock(&exec->lock);
	poulsback_scene_put(built);
	if (!ctx)
		return POULSBACK_REFUSE(-ENOENT);
	*held = ctx;
	*entity = scene ? &ctx->entity : &ctx->entity2d;
	return 0;
}

void poulsback_exec_ctx_lock(struct poulsback_exec_ctx *ctx)
{
	mutex_lock(&ctx->push);
}

void poulsback_exec_ctx_unlock(struct poulsback_exec_ctx *ctx)
{
	mutex_unlock(&ctx->push);
}

struct poulsback_exec_file *poulsback_exec_file_create(void)
{
	struct poulsback_exec_file *exec = kzalloc(sizeof(*exec), GFP_KERNEL);
	if (!exec)
		return NULL;
	mutex_init(&exec->lock);
	idr_init(&exec->contexts);
	return exec;
}

/* RCU, not kfree: a dependency fence's callback (drm_sched_entity_wakeup) may still read an entity
 * under the fence lock. The module reference goes last, in a callback psb_exit's rcu_barrier()
 * waits for, never in a function that returns into module text after it. */
static void context_free_rcu(struct rcu_head *rcu)
{
	kfree(container_of(rcu, struct poulsback_exec_ctx, rcu));
	module_put(THIS_MODULE);
}

/* At the last user's put or the last job's release. A job's release runs in free_job: in a later
 * pass of its scheduler than its run_job, or in the engine's drain with both parked. So no
 * scheduler uses either entity any more; both queues are empty (each queued job holds a count), so
 * neither destroy waits. */
static void context_free(struct kref *ref)
{
	struct poulsback_exec_ctx *ctx = container_of(ref, struct poulsback_exec_ctx, entities);
	drm_sched_entity_destroy(&ctx->entity);
	drm_sched_entity_destroy(&ctx->entity2d);
	dma_fence_put(ctx->snapshot_error);
	mutex_destroy(&ctx->push);
	if (poulsback_debug_on(POULSBACK_DEBUG_MMU))
		pr_debug("poulsback: %s ctx=%px\n", __func__, ctx);
	call_rcu(&ctx->rcu, context_free_rcu);
}

static void context_release(struct kref *ref)
{
	struct poulsback_exec_ctx *ctx = container_of(ref, struct poulsback_exec_ctx, ref);
	poulsback_scene_put_context(ctx->scene);
	kref_put(&ctx->entities, context_free);
}

void poulsback_exec_ctx_put(struct poulsback_exec_ctx *ctx)
{
	if (ctx)
		kref_put(&ctx->ref, context_release);
}

void poulsback_exec_ctx_job_get(struct poulsback_job *job, struct poulsback_exec_ctx *ctx)
{
	kref_get(&ctx->entities);
	job->ctx = ctx;
}

/* May run on either scheduler; keeps the first error. poulsback_exec_ctx_job_put synchronizes with
 * it before freeing the list entry. */
static void snapshot_done(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct poulsback_job *job = container_of(cb, struct poulsback_job, snapshot_cb);
	struct poulsback_exec_ctx *ctx = job->ctx;
	unsigned long flags;

	spin_lock_irqsave(&ctx->snapshot_lock, flags);
	if (fence->error && !ctx->snapshot_error)
		ctx->snapshot_error = dma_fence_get(fence);
	list_del_init(&job->snapshot_link);
	ctx->snapshot_count--;
	spin_unlock_irqrestore(&ctx->snapshot_lock, flags);
}

/* Called with ctx->push held before the scheduler can signal the job. */
void poulsback_exec_ctx_track(struct poulsback_job *job, struct dma_fence *fence)
{
	struct poulsback_exec_ctx *ctx = job->ctx;
	unsigned long flags;

	job->snapshot_fence = dma_fence_get(fence);
	spin_lock_irqsave(&ctx->snapshot_lock, flags);
	job->number = ++ctx->tracked[job->twod];
	list_add_tail(&job->snapshot_link, &ctx->snapshot_jobs);
	ctx->snapshot_count++;
	spin_unlock_irqrestore(&ctx->snapshot_lock, flags);
	if (dma_fence_add_callback(fence, &job->snapshot_cb, snapshot_done))
		snapshot_done(fence, &job->snapshot_cb);
}

void poulsback_exec_ctx_job_put(struct poulsback_job *job)
{
	if (job->ctx) {
		/* free_job can see the signal bit while the callback still runs: this takes the fence lock and
		 * so waits for it. */
		if (job->snapshot_fence)
			dma_fence_remove_callback(job->snapshot_fence, &job->snapshot_cb);
		dma_fence_put(job->snapshot_fence);
		kref_put(&job->ctx->entities, context_free);
	}
}

/* ctx->push excludes new publications. Completions may remove entries while the allocation sleeps:
 * the second lock captures the remaining fences and any error latched meanwhile. */
static struct dma_fence *context_snapshot(struct poulsback_exec_ctx *ctx)
{
	struct dma_fence_array *array;
	struct dma_fence **fences, *result;
	struct poulsback_job *job;
	unsigned long flags;
	size_t count;
	int n = 0;

	mutex_lock(&ctx->push);
	spin_lock_irqsave(&ctx->snapshot_lock, flags);
	count = ctx->snapshot_count;
	spin_unlock_irqrestore(&ctx->snapshot_lock, flags);
	if (count >= INT_MAX) {
		result = ERR_PTR(-ENOMEM);
		goto unlock;
	}
	fences = kcalloc(count + 1, sizeof(*fences), GFP_KERNEL);
	if (!fences) {
		result = ERR_PTR(-ENOMEM);
		goto unlock;
	}
	spin_lock_irqsave(&ctx->snapshot_lock, flags);
	if (ctx->snapshot_error)
		fences[n++] = dma_fence_get(ctx->snapshot_error);
	list_for_each_entry(job, &ctx->snapshot_jobs, snapshot_link) fences[n++] =
		dma_fence_get(job->snapshot_fence);
	spin_unlock_irqrestore(&ctx->snapshot_lock, flags);
	if (!n) {
		kfree(fences);
		result = dma_fence_get_stub();
	} else if (n == 1) {
		result = fences[0];
		kfree(fences);
	} else {
		array = dma_fence_array_create(n, fences, dma_fence_context_alloc(1), 1);
		if (!array) {
			while (n)
				dma_fence_put(fences[--n]);
			kfree(fences);
			result = ERR_PTR(-ENOMEM);
			goto unlock;
		}
		result = &array->base;
		/* The array's fast path for signalled fences does not collect child errors: enable the callbacks
		 * before exposing the array. */
		dma_fence_enable_signaling(result);
	}
unlock:
	mutex_unlock(&ctx->push);
	return result;
}

int poulsback_context_fence_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_context_fence *args = data;
	struct poulsback_exec_ctx *ctx;
	struct drm_sched_entity *entity;
	struct drm_syncobj *out;
	struct dma_fence *fence;
	int ret;

	if (args->abi != POULSBACK_EXEC_ABI || args->flags ||
	    !poulsback_reserved_clear(args->reserved, ARRAY_SIZE(args->reserved)))
		return POULSBACK_REFUSE(-EINVAL);
	out = drm_syncobj_find(file, args->out_syncobj);
	if (!out)
		return POULSBACK_REFUSE(-ENOENT);
	ret = poulsback_exec_context(dev, file, args->context, &ctx, &entity, NULL);
	if (ret)
		goto out;
	fence = context_snapshot(ctx);
	if (IS_ERR(fence))
		ret = PTR_ERR(fence);
	else {
		drm_syncobj_replace_fence(out, fence);
		dma_fence_put(fence);
	}
	poulsback_exec_ctx_put(ctx);
out:
	drm_syncobj_put(out);
	return ret;
}

/* A fence is marked signalled before its callback takes the job off the list, so a client whose wait
 * has just returned may find the job here: each fence is looked at. Only its bit is, since
 * snapshot_done takes snapshot_lock under the fence's lock. */
int poulsback_context_status_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_context_status *args = data;
	struct poulsback_exec_ctx *ctx;
	struct drm_sched_entity *entity;
	struct poulsback_job *job;
	bool running[2] = {false, false};
	unsigned long flags;
	u64 done[2];
	int ret;

	if (args->abi != POULSBACK_EXEC_ABI || args->error || args->reserved || args->done_3d ||
	    args->done_2d)
		return POULSBACK_REFUSE(-EINVAL);
	ret = poulsback_exec_context(dev, file, args->context, &ctx, &entity, NULL);
	if (ret)
		return ret;
	spin_lock_irqsave(&ctx->snapshot_lock, flags);
	args->error = ctx->snapshot_error ? ctx->snapshot_error->error : 0;
	done[0] = ctx->tracked[0];
	done[1] = ctx->tracked[1];
	list_for_each_entry(job, &ctx->snapshot_jobs, snapshot_link)
	{
		if (test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &job->snapshot_fence->flags)) {
			smp_rmb(); /* the error is set before the bit */
			if (!args->error)
				args->error = job->snapshot_fence->error;
		} else if (!running[job->twod]) {
			running[job->twod] = true;
			done[job->twod] = job->number - 1;
		}
	}
	spin_unlock_irqrestore(&ctx->snapshot_lock, flags);
	args->done_3d = done[0];
	args->done_2d = done[1];
	poulsback_exec_ctx_put(ctx);
	return 0;
}

void poulsback_exec_file_queued(struct poulsback_exec_file *exec, u32 *queued3d, u32 *queued2d)
{
	struct poulsback_exec_ctx *ctx;
	int id;
	*queued3d = 0;
	*queued2d = 0;
	mutex_lock(&exec->lock);
	idr_for_each_entry(&exec->contexts, ctx, id)
	{
		*queued3d += spsc_queue_count(&ctx->entity.job_queue);
		*queued2d += spsc_queue_count(&ctx->entity2d.job_queue);
	}
	mutex_unlock(&exec->lock);
}

void poulsback_exec_file_destroy(struct poulsback_exec_file *exec)
{
	struct poulsback_exec_ctx *ctx;
	int id;
	if (!exec)
		return;
	idr_for_each_entry(&exec->contexts, ctx, id) poulsback_exec_ctx_put(ctx);
	idr_destroy(&exec->contexts);
	mutex_destroy(&exec->lock);
	kfree(exec);
}

int poulsback_context_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_context_create *args = data;
	struct poulsback_exec_file *exec = poulsback_file_exec(file);
	struct drm_gpu_scheduler *sched;
	struct poulsback_engine *engine;
	struct poulsback_exec_ctx *ctx;
	int ret, idx;
	if (args->abi != POULSBACK_EXEC_ABI || args->flags || args->handle)
		return POULSBACK_REFUSE(-EINVAL);
	if (!poulsback_reserved_clear(args->reserved, ARRAY_SIZE(args->reserved)))
		return POULSBACK_REFUSE(-EINVAL);
	if (!exec || !poulsback_file_vm(file))
		return POULSBACK_ERRSITE(-ENODEV);
	if (!drm_dev_enter(dev, &idx))
		return POULSBACK_ERRSITE(-ENODEV);
	engine = poulsback_engine_get(dev);
	if (IS_ERR(engine)) {
		ret = PTR_ERR(engine);
		goto exit;
	}
	poulsback_engine_link_vm(engine, poulsback_file_vm(file));
	poulsback_file_note_client(file);
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		ret = -ENOMEM;
		goto exit;
	}
	kref_init(&ctx->ref);
	kref_init(&ctx->entities);
	mutex_init(&ctx->push);
	spin_lock_init(&ctx->snapshot_lock);
	INIT_LIST_HEAD(&ctx->snapshot_jobs);
	sched = poulsback_engine_scheduler(engine, false);
	ret = drm_sched_entity_init(&ctx->entity, DRM_SCHED_PRIORITY_NORMAL, &sched, 1, NULL);
	if (ret) {
		mutex_destroy(&ctx->push);
		kfree(ctx);
		goto exit;
	}
	sched = poulsback_engine_scheduler(engine, true);
	ret = drm_sched_entity_init(&ctx->entity2d, DRM_SCHED_PRIORITY_NORMAL, &sched, 1, NULL);
	if (ret) {
		drm_sched_entity_destroy(&ctx->entity);
		mutex_destroy(&ctx->push);
		kfree(ctx);
		goto exit;
	}
	/* Until context_free_rcu; the open file pins the module meanwhile. */
	__module_get(THIS_MODULE);
	mutex_lock(&exec->lock);
	ret = exec->count < FILE_CONTEXTS ? idr_alloc(&exec->contexts, ctx, 1, 0, GFP_KERNEL)
					  : POULSBACK_REFUSE(-ENOSPC);
	if (ret > 0) {
		exec->count++;
		args->handle = ret;
		if (poulsback_debug_on(POULSBACK_DEBUG_MMU))
			pr_debug("poulsback: %s ctx=%px file=%px handle=%u\n", __func__, ctx, file,
				 args->handle);
		ret = 0;
	}
	mutex_unlock(&exec->lock);
	if (ret)
		poulsback_exec_ctx_put(ctx);
exit:
	drm_dev_exit(idx);
	return ret;
}

int poulsback_context_destroy_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_context_destroy *args = data;
	struct poulsback_exec_file *exec = poulsback_file_exec(file);
	struct poulsback_exec_ctx *ctx;
	if (args->abi != POULSBACK_EXEC_ABI || args->reserved[0] || args->reserved[1] || !exec)
		return POULSBACK_REFUSE(-EINVAL);
	mutex_lock(&exec->lock);
	ctx = idr_remove(&exec->contexts, args->handle);
	if (ctx)
		exec->count--;
	mutex_unlock(&exec->lock);
	if (!ctx)
		return POULSBACK_REFUSE(-ENOENT);
	/* The table's reference; a submission still holding it frees it. */
	poulsback_exec_ctx_put(ctx);
	return 0;
}
