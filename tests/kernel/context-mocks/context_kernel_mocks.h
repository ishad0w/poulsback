// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU substitutes for the kernel interfaces kernel/engine/poulsback_context.c
 * uses beyond the vm suite's (vm-mocks/), for the `context` host suite: the
 * device and file, an id table, scheduler entities that count their
 * initialisations and destructions (the Nth init from now fails, 0: none),
 * the module reference and RCU callbacks, which wait until the test ends a
 * grace period. Nothing here models a device or a scheduler's queue. */
#ifndef CONTEXT_KERNEL_MOCKS_H
#define CONTEXT_KERNEL_MOCKS_H

#include "vm_kernel_mocks.h"

#define U32_MAX UINT32_MAX
typedef raw_spinlock_t spinlock_t;
#define spin_lock_init raw_spin_lock_init
#define spin_lock_irqsave raw_spin_lock_irqsave
#define spin_unlock_irqrestore raw_spin_unlock_irqrestore
struct list_head {
    struct list_head *next, *prev;
};
static void INIT_LIST_HEAD(struct list_head *p)
{
    p->next = p->prev = p;
}
static void list_add_tail(struct list_head *p, struct list_head *head)
{
    p->prev = head->prev;
    p->next = head;
    head->prev->next = p;
    head->prev = p;
}
static void list_del_init(struct list_head *p)
{
    p->prev->next = p->next;
    p->next->prev = p->prev;
    INIT_LIST_HEAD(p);
}
#define list_for_each_entry(pos, head, member)                                                     \
    for (pos = container_of((head)->next, __typeof__(*pos), member); &pos->member != (head);       \
         pos = container_of(pos->member.next, __typeof__(*pos), member))

#define DMA_FENCE_FLAG_SIGNALED_BIT 0
#define smp_rmb() __atomic_thread_fence(__ATOMIC_ACQUIRE)
static bool test_bit(unsigned bit, const unsigned long *flags)
{
    return *flags >> bit & 1u;
}
struct dma_fence;
struct dma_fence_cb {
    void (*fn)(struct dma_fence *, struct dma_fence_cb *);
};
struct dma_fence {
    unsigned refs;
    int error;
    unsigned long flags; /* the signalled bit */
    bool array, enabled;
    struct dma_fence_cb *cb;
    spinlock_t lock_storage, *lock;
};
struct dma_fence_array {
    struct dma_fence base;
    unsigned count;
    struct dma_fence **fences;
};
static bool mock_array_alloc_fail, mock_snapshot_alloc_fail;
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
    if (f)
        f->refs++;
    return f;
}
static void dma_fence_put(struct dma_fence *f)
{
    unsigned i;
    if (!f || --f->refs)
        return;
    if (f->array) {
        struct dma_fence_array *a = container_of(f, struct dma_fence_array, base);
        for (i = 0; i < a->count; i++)
            dma_fence_put(a->fences[i]);
        kfree(a->fences);
    }
    kfree(f);
}
static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
                                  void (*fn)(struct dma_fence *, struct dma_fence_cb *))
{
    if (test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &f->flags))
        return -ENOENT;
    cb->fn = fn;
    f->cb = cb;
    return 0;
}
static bool dma_fence_remove_callback(struct dma_fence *f, struct dma_fence_cb *cb)
{
    if (f->cb != cb)
        return false;
    f->cb = NULL;
    return true;
}
static void dma_fence_set_error(struct dma_fence *f, int error)
{
    f->error = error;
}
/* The signal's two steps, between which another CPU may look. */
static void mock_fence_mark(struct dma_fence *f)
{
    f->flags |= 1UL << DMA_FENCE_FLAG_SIGNALED_BIT;
}
static int dma_fence_signal(struct dma_fence *f)
{
    struct dma_fence_cb *cb = f->cb;
    mock_fence_mark(f);
    f->cb = NULL;
    if (cb)
        cb->fn(f, cb);
    return 0;
}
static struct dma_fence *dma_fence_get_stub(void)
{
    struct dma_fence *f = kzalloc(sizeof(*f), GFP_KERNEL);
    if (!f)
        abort();
    f->refs = 1;
    mock_fence_mark(f);
    return f;
}
static u64 dma_fence_context_alloc(unsigned n)
{
    (void)n;
    return 1;
}
static struct dma_fence_array *dma_fence_array_create(int n, struct dma_fence **fences, u64 context,
                                                      u64 seqno)
{
    struct dma_fence_array *a = kzalloc(sizeof(*a), GFP_KERNEL);
    (void)context;
    (void)seqno;
    if (mock_array_alloc_fail) {
        kfree(a);
        return NULL;
    }
    if (!a)
        return NULL;
    a->base.refs = 1;
    a->base.array = true;
    a->count = (unsigned)n;
    a->fences = fences;
    return a;
}
static void dma_fence_enable_signaling(struct dma_fence *f)
{
    f->enabled = true;
}
static int mock_fence_status(struct dma_fence *f)
{
    int error = 0, status;
    unsigned i;
    if (!f->array)
        return test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &f->flags) ? (f->error ? f->error : 1) : 0;
    struct dma_fence_array *a = container_of(f, struct dma_fence_array, base);
    for (i = 0; i < a->count; i++) {
        status = mock_fence_status(a->fences[i]);
        if (!status)
            return 0;
        if (status < 0)
            error = status;
    }
    return f->enabled && error ? error : 1;
}
static void (*mock_snapshot_alloc_hook)(void);
static void *kcalloc(size_t n, size_t size, unsigned gfp)
{
    if (size && n > SIZE_MAX / size)
        return NULL;
    if (mock_snapshot_alloc_fail)
        return NULL;
    if (mock_snapshot_alloc_hook) {
        void (*hook)(void) = mock_snapshot_alloc_hook;
        mock_snapshot_alloc_hook = NULL;
        hook();
    }
    return kzalloc(n * size, gfp);
}
struct drm_syncobj {
    struct dma_fence *fence;
};
struct drm_file;
static struct drm_syncobj mock_syncobj;
static struct drm_syncobj *drm_syncobj_find(struct drm_file *file, u32 handle)
{
    (void)file;
    return handle == 1 ? &mock_syncobj : NULL;
}
static void drm_syncobj_replace_fence(struct drm_syncobj *s, struct dma_fence *f)
{
    dma_fence_put(s->fence);
    s->fence = dma_fence_get(f);
}
static void drm_syncobj_put(struct drm_syncobj *s)
{
    (void)s;
}

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

struct drm_device {
    int unused;
};
struct drm_file {
    int unused;
};
static bool drm_dev_enter(struct drm_device *dev, int *idx)
{
    (void)dev;
    *idx = 0;
    return true;
}
static void drm_dev_exit(int idx)
{
    (void)idx;
}

enum drm_sched_priority { DRM_SCHED_PRIORITY_NORMAL };
struct drm_gpu_scheduler {
    int unused;
};
struct drm_sched_entity {
    unsigned job_queue;
    int live;
};
struct drm_sched_job {
    struct drm_sched_entity *entity;
};
#define spsc_queue_count(queue) (*(queue))
static unsigned mock_entities_live, mock_entity_fail_in;
static int drm_sched_entity_init(struct drm_sched_entity *entity, enum drm_sched_priority priority,
                                 struct drm_gpu_scheduler **list, unsigned count, void *guilty)
{
    (void)priority, (void)list, (void)count, (void)guilty;
    if (mock_entity_fail_in && !--mock_entity_fail_in)
        return -ENOMEM;
    entity->live = 1;
    mock_entities_live++;
    return 0;
}
static void drm_sched_entity_destroy(struct drm_sched_entity *entity)
{
    if (!entity->live)
        abort();
    entity->live = 0;
    mock_entities_live--;
}

struct module {
    int refs;
};
static struct module mock_module;
#define THIS_MODULE (&mock_module)
static void __module_get(struct module *m)
{
    m->refs++;
}
static void module_put(struct module *m)
{
    if (--m->refs < 0)
        abort();
}

struct rcu_head {
    struct rcu_head *next;
    void (*func)(struct rcu_head *);
};
static struct rcu_head *mock_rcu_pending;
static void call_rcu(struct rcu_head *head, void (*func)(struct rcu_head *))
{
    head->func = func;
    head->next = mock_rcu_pending;
    mock_rcu_pending = head;
}
static void mock_rcu_grace(void)
{
    while (mock_rcu_pending) {
        struct rcu_head *head = mock_rcu_pending;
        mock_rcu_pending = head->next;
        head->func(head);
    }
}

#define MOCK_IDR_IDS 128
struct idr {
    void *slot[MOCK_IDR_IDS];
};
static void idr_init(struct idr *idr)
{
    memset(idr, 0, sizeof(*idr));
}
static void idr_destroy(struct idr *idr)
{
    (void)idr;
}
static int idr_alloc(struct idr *idr, void *p, int start, int end, unsigned gfp)
{
    (void)gfp;
    for (int id = start; id < (end > 0 ? end : MOCK_IDR_IDS) && id < MOCK_IDR_IDS; id++)
        if (!idr->slot[id]) {
            idr->slot[id] = p;
            return id;
        }
    return -ENOSPC;
}
static void *idr_find(struct idr *idr, unsigned long id)
{
    return id < MOCK_IDR_IDS ? idr->slot[id] : NULL;
}
static void *idr_remove(struct idr *idr, unsigned long id)
{
    void *p = idr_find(idr, id);
    if (p)
        idr->slot[id] = NULL;
    return p;
}
#define idr_for_each_entry(idr, entry, id)                                                         \
    for ((id) = 0; (id) < MOCK_IDR_IDS; (id)++)                                                    \
        if (((entry) = (idr)->slot[id]) != NULL)
#endif
