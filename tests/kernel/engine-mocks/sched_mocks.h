// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The GPU scheduler of the kernel series LINUX_VERSION_CODE names, as
 * kernel/compat/poulsback_sched_compat.h uses it, for the `engine` and `video` suites: before 6.12
 * a thread and a bound that may change, from then on two work items of one ordered queue and a
 * fixed bound. It runs no job: each suite calls run_job, timedout_job and free_job itself. The
 * includer has the lists, locks, fences and work items (with their `disabled` count) and defines
 * the three hooks below. */
#ifndef SCHED_MOCKS_H
#define SCHED_MOCKS_H

#include <linux/version.h>

#define MOCK_SCHED_WQ (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0))
/* The core puts a job that is not lost back; before, timedout_job does. */
#define MOCK_SCHED_NO_HANG (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0))

#if MOCK_SCHED_NO_HANG
enum drm_gpu_sched_stat {
    DRM_GPU_SCHED_STAT_NONE,
    DRM_GPU_SCHED_STAT_RESET,
    DRM_GPU_SCHED_STAT_ENODEV,
    DRM_GPU_SCHED_STAT_NO_HANG
};
#else
enum drm_gpu_sched_stat { DRM_GPU_SCHED_STAT_NONE, DRM_GPU_SCHED_STAT_NOMINAL };
#endif
struct drm_sched_job;
struct drm_sched_entity;
struct drm_sched_backend_ops {
    struct dma_fence *(*run_job)(struct drm_sched_job *job);
    enum drm_gpu_sched_stat (*timedout_job)(struct drm_sched_job *job);
    void (*free_job)(struct drm_sched_job *job);
};

#define WQ_HIGHPRI 1U
#define WQ_MEM_RECLAIM 2U
struct workqueue_struct {
    const char *name;
    unsigned flags;
    unsigned scheds; /* the schedulers that submit to it */
};
struct task_struct {
    bool parked;
};
struct drm_gpu_scheduler {
    const struct drm_sched_backend_ops *ops;
    long timeout, resumed;
    struct delayed_work work_tdr;
    const char *name;
#if MOCK_SCHED_WQ
    u32 credit_limit;
    atomic_t credit_count;
    struct workqueue_struct *submit_wq;
    struct work_struct work_run_job, work_free_job;
    bool asleep; /* a park dropped its work items: only a start or a push runs them again */
#else
    unsigned hw_submission_limit;
    atomic_t hw_rq_count;
    struct task_struct *thread, thread_state;
#endif
    struct list_head pending_list, queue;
    spinlock_t job_list_lock;
    wait_queue_head_t wake_up_worker;
    bool ready;
};
struct drm_sched_entity {
    struct drm_gpu_scheduler *sched;
    u64 fence_context; /* its jobs' scheduled fences; + 1: the finished ones */
};
struct drm_sched_fence {
    struct dma_fence finished;
};
struct xarray {
    struct dma_fence *dep, *second; /* the engine suite uses only the first */
};
struct drm_sched_job {
    struct drm_gpu_scheduler *sched;
    struct drm_sched_entity *entity;
    struct drm_sched_fence *s_fence;
    struct dma_fence *parent; /* run_job's */
    struct xarray dependencies;
    struct list_head list, queued;
};
struct drm_sched_init_args {
    const struct drm_sched_backend_ops *ops;
    struct workqueue_struct *timeout_wq;
#if MOCK_SCHED_WQ
    struct workqueue_struct *submit_wq;
    u32 num_rqs;
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0) && !MOCK_SCHED_WQ
    u32 hw_submission;
#else
    u32 credit_limit;
#endif
    unsigned int hang_limit;
    long timeout;
    atomic_t *score;
    const char *name;
    struct device *dev;
};

/* The suite's: a park begins, which may sleep; S, unless it is parked, looks for a job to free or
 * run; what drm_sched_job_init does in every series. */
static void mock_sched_parking(void);
static void mock_sched_wake(struct drm_gpu_scheduler *s);
static int mock_sched_job_init(struct drm_sched_job *job, struct drm_sched_entity *entity);

#if MOCK_SCHED_WQ
#define DRM_SCHED_PRIORITY_COUNT 4
#define mock_sched_parked(s) ((s)->work_run_job.disabled && (s)->work_free_job.disabled)
#define mock_sched_running(s) (&(s)->credit_count)
#define mock_sched_bound(s) ((s)->credit_limit)
static void mock_sched_run_work(struct work_struct *w)
{
    (void)w;
    abort();
}
static void mock_sched_free_work(struct work_struct *w)
{
    mock_sched_wake(container_of(w, struct drm_gpu_scheduler, work_free_job));
}
static bool disable_work_sync(struct work_struct *w)
{
    /* a park's first of two */
    if (w->func == mock_sched_run_work) {
        mock_sched_parking();
        container_of(w, struct drm_gpu_scheduler, work_run_job)->asleep = true;
    }
    w->disabled++;
    return false;
}
static bool enable_work(struct work_struct *w)
{
    if (!w->disabled)
        abort();
    return !--w->disabled;
}
static void drm_sched_wqueue_start(struct drm_gpu_scheduler *s)
{
    if (s->work_run_job.disabled || s->work_free_job.disabled)
        abort();
    s->asleep = false;
    mock_sched_wake(s);
}
#else
#define mock_sched_parked(s) ((s)->thread->parked)
#define mock_sched_running(s) (&(s)->hw_rq_count)
#define mock_sched_bound(s) ((s)->hw_submission_limit)
#define wake_up_interruptible(wq)                                                                  \
    mock_sched_wake(container_of(wq, struct drm_gpu_scheduler, wake_up_worker))
static void kthread_park(struct task_struct *t)
{
    if (t->parked)
        abort(); /* a second park WARNs in the kernel */
    mock_sched_parking();
    t->parked = true;
}
static void kthread_unpark(struct task_struct *t)
{
    t->parked = false;
    mock_sched_wake(container_of(t, struct drm_gpu_scheduler, thread_state));
}
#endif

/* The part of drm_sched_init that the series differ in, and its end in drm_sched_fini, before
 * which no submit queue may go (destroy_workqueue). */
static void mock_sched_setup(struct drm_gpu_scheduler *s, const struct drm_sched_init_args *args)
{
    s->ops = args->ops;
#if MOCK_SCHED_WQ
    if (!args->submit_wq || !(args->submit_wq->flags & WQ_HIGHPRI) ||
        args->num_rqs != DRM_SCHED_PRIORITY_COUNT)
        abort();
    s->submit_wq = args->submit_wq;
    s->submit_wq->scheds++;
    s->credit_limit = args->credit_limit;
    INIT_WORK(&s->work_run_job, mock_sched_run_work);
    INIT_WORK(&s->work_free_job, mock_sched_free_work);
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
    s->hw_submission_limit = args->hw_submission;
#else
    s->hw_submission_limit = args->credit_limit;
#endif
    s->thread = &s->thread_state;
#endif
    INIT_LIST_HEAD(&s->pending_list);
}
static void mock_sched_end(struct drm_gpu_scheduler *s)
{
#if MOCK_SCHED_WQ
    s->submit_wq->scheds--;
#else
    (void)s;
#endif
}

#if MOCK_SCHED_WQ
static int drm_sched_job_init(struct drm_sched_job *job, struct drm_sched_entity *entity,
                              u32 credits, void *owner, u64 client_id)
{
    (void)owner, (void)client_id;
    /* the bound counts jobs */
    if (credits != 1)
        abort();
    return mock_sched_job_init(job, entity);
}
#else
static int drm_sched_job_init(struct drm_sched_job *job, struct drm_sched_entity *entity,
                              void *owner)
{
    (void)owner;
    return mock_sched_job_init(job, entity);
}
#endif

/* drm_sched_job_timedout with JOB off the list. */
static void mock_sched_timedout(struct drm_gpu_scheduler *s, struct drm_sched_job *job)
{
    enum drm_gpu_sched_stat stat = s->ops->timedout_job(job);

#if MOCK_SCHED_NO_HANG
    if (stat == DRM_GPU_SCHED_STAT_NO_HANG) {
        list_add(&job->list, &s->pending_list);
        mock_sched_wake(s);
    }
#else
    (void)stat;
#endif
}

#endif
