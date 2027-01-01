// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU stand-ins for the `submit` host suite (test_poulsback_submit.c): the DRM
 * device, file, GEM, syncobj, reservation and scheduler calls SUBMIT and
 * SUBMIT_2D make, over the vm suite's allocator, locks and references. Each
 * stand-in counts what it hands out so the suite can check that a refused
 * request returns everything, and a fault knob makes the nth call fail. */
#ifndef SUBMIT_KERNEL_MOCKS_H
#define SUBMIT_KERNEL_MOCKS_H

struct dma_fence_cb {
    int unused;
};
struct list_head {
    struct list_head *next, *prev;
};

#include "vm_kernel_mocks.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define U64_MAX UINT64_MAX
#define min(a, b) ((a) < (b) ? (a) : (b))
#define struct_size(p, member, n) (sizeof(*(p)) + (size_t)(n) * sizeof((p)->member[0]))
#define __user
#define u64_to_user_ptr(x) ((const void *)(uintptr_t)(x))

/* A call that fails when its countdown reaches zero (0: never). */
struct mock_fault {
    unsigned in;
    int error;
};
static int mock_fail(struct mock_fault *f)
{
    return f->in && !--f->in ? f->error : 0;
}

static struct mock_fault mock_copy_fault, mock_kv_fault, mock_job_init_fault, mock_dep_fault,
    mock_lock_fault, mock_reserve_fault;
static unsigned long mock_copy_from_user(void *to, const void *from, unsigned long n)
{
    if (!from || mock_fail(&mock_copy_fault))
        return n ? n : 1;
    memcpy(to, from, n);
    return 0;
}
#define copy_from_user(to, from, n) mock_copy_from_user((to), (from), (n))

static inline void *kvmalloc_array(size_t n, size_t size, unsigned gfp)
{
    if (mock_fail(&mock_kv_fault))
        return NULL;
    return mock_fill(kvcalloc(n, size, gfp), n * size, gfp);
}

static int atomic_inc_return(atomic_t *v)
{
    atomic_inc(v);
    return atomic_read(v);
}

/* The clock: each read is MOCK_CLOCK_STEP ns after the last. */
#define MOCK_CLOCK_STEP 1000U
static u64 mock_clock;
static u64 ktime_get_ns(void)
{
    return mock_clock += MOCK_CLOCK_STEP;
}

struct drm_device {
    int unused;
};
struct drm_file {
    int unused;
};
static bool mock_unplugged;
static unsigned mock_dev_entered;
static bool drm_dev_enter(struct drm_device *dev, int *idx)
{
    (void)dev;
    *idx = 0;
    if (mock_unplugged)
        return false;
    mock_dev_entered++;
    return true;
}
static void drm_dev_exit(int idx)
{
    (void)idx;
    mock_dev_entered--;
}

/* Fences: the scheduler's finished fence of each job and syncobj fences. */
struct dma_fence {
    struct kref ref;
    u64 context, seqno;
    bool signaled;
};
static unsigned mock_fences_live;
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
    if (f)
        kref_get(&f->ref);
    return f;
}
static void mock_fence_free(struct kref *ref)
{
    kfree(container_of(ref, struct dma_fence, ref));
    mock_fences_live--;
}
static void dma_fence_put(struct dma_fence *f)
{
    if (f)
        kref_put(&f->ref, mock_fence_free);
}
static struct dma_fence *mock_fence(void)
{
    struct dma_fence *f = kzalloc(sizeof(*f), GFP_KERNEL);
    if (!f)
        abort();
    kref_init(&f->ref);
    mock_fences_live++;
    return f;
}

/* Reservations: one fence slot reserved per BO and lock, then the job's.
 * `held` are the fences left on the BO before (the test's, whose own
 * references the mocks never put). */
enum dma_resv_usage { DMA_RESV_USAGE_KERNEL, DMA_RESV_USAGE_WRITE, DMA_RESV_USAGE_READ };
struct dma_resv {
    bool locked;
    unsigned reserved, fences;
    enum dma_resv_usage last_usage;
    struct dma_fence *held[2];
    enum dma_resv_usage held_usage[2];
    unsigned held_count;
};
static int dma_resv_reserve_fences(struct dma_resv *resv, unsigned n)
{
    int ret = mock_fail(&mock_reserve_fault);
    if (!resv->locked)
        abort();
    if (!ret)
        resv->reserved += n;
    return ret;
}
static void dma_resv_add_fence(struct dma_resv *resv, struct dma_fence *f, enum dma_resv_usage u)
{
    (void)f;
    if (!resv->locked || !resv->reserved)
        abort();
    resv->reserved--;
    resv->fences++;
    resv->last_usage = u;
}
/* 6.1's rule: a read waits for the WRITE fences, a write for every fence. */
static enum dma_resv_usage dma_resv_usage_rw(bool write)
{
    return write ? DMA_RESV_USAGE_READ : DMA_RESV_USAGE_WRITE;
}
/* The held fences of the usage and the ones before it. */
struct dma_resv_iter {
    unsigned next;
};
static struct dma_fence *mock_resv_next(struct dma_resv_iter *cursor, const struct dma_resv *resv,
                                        enum dma_resv_usage usage)
{
    if (!resv->locked)
        abort();
    while (cursor->next < resv->held_count)
        if (resv->held_usage[cursor->next++] <= usage)
            return resv->held[cursor->next - 1];
    return NULL;
}
#define dma_resv_for_each_fence(cursor, resv, usage, fence)                                        \
    for ((cursor)->next = 0; ((fence) = mock_resv_next(cursor, resv, usage)) != NULL;)
static bool dma_fence_is_signaled(const struct dma_fence *f)
{
    return f->signaled;
}

struct drm_gem_object {
    struct dma_resv *resv;
    struct dma_resv _resv;
};
struct ww_acquire_ctx {
    int unused;
};
static unsigned mock_locked_sets, mock_lock_already;
static int drm_gem_lock_reservations(struct drm_gem_object **objs, int count,
                                     struct ww_acquire_ctx *ctx)
{
    int ret = mock_fail(&mock_lock_fault);
    (void)ctx;
    if (ret)
        return ret;
    for (int i = 0; i < count; i++) {
        /* The ww lock of a reservation this context holds: -EALREADY, all unlocked (the
         * suite pushes one job at a time, so no other context ever holds one). */
        if (objs[i]->resv->locked) {
            while (i--)
                objs[i]->resv->locked = false;
            mock_lock_already++;
            return -EALREADY;
        }
        objs[i]->resv->locked = true;
    }
    mock_locked_sets++;
    return 0;
}
static void drm_gem_unlock_reservations(struct drm_gem_object **objs, int count,
                                        struct ww_acquire_ctx *ctx)
{
    (void)ctx;
    for (int i = 0; i < count; i++) {
        objs[i]->resv->locked = false;
        objs[i]->resv->reserved = 0;
    }
    mock_locked_sets--;
}

/* The scheduler: init/cleanup and arm/push pairs, the finished fence. */
struct drm_sched_entity {
    u64 fence_context; /* its jobs' scheduled fences; + 1: the finished ones */
    unsigned pushed;
};
/* `finished` first: its last put frees the whole scheduler fence. */
struct drm_sched_fence {
    struct dma_fence finished;
};
struct drm_sched_job {
    struct drm_sched_entity *entity;
    struct drm_sched_fence *s_fence;
    unsigned dependencies;
    struct dma_fence *dependency; /* the last one: compared, never followed */
    bool armed;
};
static unsigned mock_jobs_inited, mock_jobs_pushed;
static struct drm_sched_job *mock_last_pushed;
static int drm_sched_job_init(struct drm_sched_job *job, struct drm_sched_entity *entity,
                              void *owner)
{
    int ret = mock_fail(&mock_job_init_fault);
    (void)owner;
    if (ret)
        return ret;
    job->entity = entity;
    job->s_fence = kzalloc(sizeof(*job->s_fence), GFP_KERNEL);
    if (!job->s_fence)
        abort();
    kref_init(&job->s_fence->finished.ref);
    mock_fences_live++;
    mock_jobs_inited++;
    return 0;
}
static void drm_sched_job_cleanup(struct drm_sched_job *job)
{
    if (!job->s_fence)
        abort();
    dma_fence_put(&job->s_fence->finished);
    job->s_fence = NULL;
    mock_jobs_inited--;
}
/* The fences the last calls made jobs wait for, in order; the test resets the count. */
static const struct dma_fence *mock_waits[8];
static unsigned mock_wait_count;
static int drm_sched_job_add_dependency(struct drm_sched_job *job, struct dma_fence *f)
{
    int ret = mock_fail(&mock_dep_fault);
    dma_fence_put(f); /* consumed on success and failure */
    if (!ret) {
        job->dependencies++;
        job->dependency = f;
        mock_waits[mock_wait_count++ % ARRAY_SIZE(mock_waits)] = f;
    }
    return ret;
}
static void drm_sched_job_arm(struct drm_sched_job *job)
{
    job->armed = true;
}
/* The test's check that a job may reach its entity now (NULL: none). */
static bool (*mock_push_ready)(struct drm_sched_job *job);
static void drm_sched_entity_push_job(struct drm_sched_job *job)
{
    if (!job->armed || (mock_push_ready && !mock_push_ready(job)))
        abort();
    job->entity->pushed++;
    mock_jobs_pushed++;
    mock_last_pushed = job;
}

/* Syncobjs: handle 1 holds a fence, handle 2 is empty, others do not exist. */
struct drm_syncobj {
    struct kref ref;
    struct dma_fence *fence;
};
static struct drm_syncobj mock_syncobjs[3];
static unsigned mock_syncobj_refs, mock_syncobj_replaced;
static struct drm_syncobj *drm_syncobj_find(struct drm_file *file, u32 handle)
{
    (void)file;
    if (handle < 1 || handle > 2)
        return NULL;
    mock_syncobj_refs++;
    return &mock_syncobjs[handle];
}
static void drm_syncobj_put(struct drm_syncobj *s)
{
    (void)s;
    mock_syncobj_refs--;
}
static int drm_syncobj_find_fence(struct drm_file *file, u32 handle, u64 point, u64 flags,
                                  struct dma_fence **fence)
{
    (void)file, (void)point, (void)flags;
    if (handle < 1 || handle > 2)
        return -ENOENT;
    if (!mock_syncobjs[handle].fence)
        return -EINVAL;
    *fence = dma_fence_get(mock_syncobjs[handle].fence);
    return 0;
}
static void drm_syncobj_replace_fence(struct drm_syncobj *s, struct dma_fence *f)
{
    dma_fence_put(s->fence);
    s->fence = dma_fence_get(f);
    mock_syncobj_replaced++;
}
#endif
