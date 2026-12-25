/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_SCHED_COMPAT_H
#define POULSBACK_SCHED_COMPAT_H

/* The GPU scheduler of the kernel series (poulsback_compat.h). Before 6.12 a SCHED_FIFO thread per
 * scheduler runs run_job and free_job, from 6.12 on two work items of one ordered queue: in both,
 * no two of them run at once. timedout_job runs beside them, and so does free_job for the jobs
 * still queued in a destroyed entity (drm_sched_entity_kill). */

#include <drm/drm_file.h>
#include <drm/gpu_scheduler.h>
#include <linux/atomic.h>
#include <linux/kthread.h>
#include <linux/version.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
#define DRM_GPU_SCHED_STAT_RESET DRM_GPU_SCHED_STAT_NOMINAL
#endif

/* JOBS: how many jobs may run at once; each takes one credit. */
static inline int poulsback_sched_init(struct drm_gpu_scheduler *sched,
				       const struct drm_sched_backend_ops *ops, u32 jobs,
				       long timeout, const char *name, struct device *dev)
{
	struct drm_sched_init_args args = {
		.ops = ops,
		.timeout = timeout,
		.name = name,
		.dev = dev,
	};
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	int ret;

	/* The scheduler's own queue would run at normal priority. */
	args.submit_wq = alloc_ordered_workqueue("%s", WQ_HIGHPRI | WQ_MEM_RECLAIM, name);
	if (!args.submit_wq)
		return -ENOMEM;
	args.num_rqs = DRM_SCHED_PRIORITY_COUNT;
	args.credit_limit = jobs;
	ret = drm_sched_init(sched, &args);
	if (ret)
		destroy_workqueue(args.submit_wq);
	return ret;
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	args.hw_submission = jobs;
#else
	args.credit_limit = jobs;
#endif
	return drm_sched_init(sched, &args);
#endif
}

/* Parked, no job starts and none that ran is freed; the timeout still runs, and the queued jobs of
 * a destroyed entity still go. Returns once the callback that runs has. */
static inline void poulsback_sched_park(struct drm_gpu_scheduler *sched)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	/* Disabled, not drm_sched_wqueue_stop: a wake-up that read the scheduler as running queues its
	 * work after the stop, and from 6.18 on that work runs. */
	disable_work_sync(&sched->work_run_job);
	disable_work_sync(&sched->work_free_job);
#else
	kthread_park(sched->thread);
#endif
}

static inline void poulsback_sched_unpark(struct drm_gpu_scheduler *sched)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	enable_work(&sched->work_run_job);
	enable_work(&sched->work_free_job);
	drm_sched_wqueue_start(sched);
#else
	kthread_unpark(sched->thread);
#endif
}

/* With SCHED parked, which frees none itself: frees the finished jobs at the head of its pending
 * list. Whether one went. */
static inline bool poulsback_sched_reap(struct drm_gpu_scheduler *sched)
{
	struct drm_sched_job *job;
	bool freed = false;

	for (;;) {
		spin_lock(&sched->job_list_lock);
		job = list_first_entry_or_null(&sched->pending_list, struct drm_sched_job, list);
		if (job && !dma_fence_is_signaled(&job->s_fence->finished))
			job = NULL;
		if (job) {
			list_del_init(&job->list);
			/* its timer must not expire on the next job */
			cancel_delayed_work(&sched->work_tdr);
		}
		spin_unlock(&sched->job_list_lock);
		if (!job)
			return freed;
		sched->ops->free_job(job);
		freed = true;
	}
}

/* No callback runs after it. RELEASE: no job runs and the owner frees the scheduler. Otherwise a job
 * may still wait in an entity for a fence, whose callback reads the scheduler: its memory stays,
 * which drm_sched_fini frees in part from 6.12 on. */
static inline void poulsback_sched_fini(struct drm_gpu_scheduler *sched, bool release)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	if (!release) {
		poulsback_sched_park(sched);
		cancel_delayed_work_sync(&sched->work_tdr);
		return;
	}
	drm_sched_fini(sched);
	destroy_workqueue(sched->submit_wq);
#else
	drm_sched_fini(sched);
#endif
}

static inline int poulsback_sched_job_init(struct drm_sched_job *job,
					   struct drm_sched_entity *entity, struct drm_file *file)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	return drm_sched_job_init(job, entity, 1, file, file->client_id);
#else
	return drm_sched_job_init(job, entity, file);
#endif
}

/* Another bound on the running jobs. From 6.12 on it stays as poulsback_sched_init set it: the
 * scheduler subtracts the running jobs from it, so one lowered below them would admit every job. */
static inline void poulsback_sched_bound(struct drm_gpu_scheduler *sched, u32 jobs)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
	WRITE_ONCE(sched->hw_submission_limit, jobs);
#endif
}

/* The jobs between run_job and their done fence. */
static inline u32 poulsback_sched_running(const struct drm_gpu_scheduler *sched)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	return atomic_read(&sched->credit_count);
#else
	return atomic_read(&sched->hw_rq_count);
#endif
}

/* What timedout_job returns for a job that is not lost. The timeout work took it off the pending
 * list: it goes back to the head, so that the timer runs again or free_job runs. */
static inline enum drm_gpu_sched_stat poulsback_sched_requeue(struct drm_sched_job *job)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
	return DRM_GPU_SCHED_STAT_NO_HANG;
#else
	struct drm_gpu_scheduler *sched = job->sched;

	spin_lock(&sched->job_list_lock);
	list_add(&job->list, &sched->pending_list);
	spin_unlock(&sched->job_list_lock);
	/* its done fence may have asked for free_job while it was off the list */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	queue_work(sched->submit_wq, &sched->work_free_job);
#else
	wake_up_interruptible(&sched->wake_up_worker);
#endif
	return DRM_GPU_SCHED_STAT_NOMINAL;
#endif
}
#endif
