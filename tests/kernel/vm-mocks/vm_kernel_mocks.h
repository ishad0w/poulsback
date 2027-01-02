// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU substitutes for the kernel interfaces kernel/memory/poulsback_vm.c and
 * kernel/engine/poulsback_scene.c use, for the `vm` and `scene` host suites.
 * Every kernel header the files include names this one. Pages carry a fake
 * physical address, below 4 GiB only with __GFP_DMA32 as on a 64-bit kernel
 * with that much memory, and count their allocations, which can fail on
 * demand; drm_mm is a first-fit list. Nothing here models a device. */
#ifndef VM_KERNEL_MOCKS_H
#define VM_KERNEL_MOCKS_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef unsigned long long u64;
typedef unsigned int gfp_t;
/* Normal VM/scene suites use the product's default disabled diagnostics
 * (mock_debug_mask 0); a suite sets a category to reach its prints. Actual
 * enabled release arguments/order have a separate source-body fixture. */
static u32 mock_debug_mask;
static inline bool poulsback_debug_on(u32 categories)
{
    return (mock_debug_mask & categories) != 0;
}
#define pr_debug(...) ((void)0)
/* Host fixtures keep the driver's self-checks (the module builds with 0). */
#define POULSBACK_SELFCHECK 1

/* The engine's part of an unmap (poulsback_engine.c): counts the calls; a
 * suite's hook sees the address space at the call and picks the result. */
struct poulsback_vm;
int poulsback_engine_vm_unmapped(struct poulsback_vm *vm);
static unsigned mock_invalidations;
static int (*mock_invalidate_hook)(struct poulsback_vm *vm);
int poulsback_engine_vm_unmapped(struct poulsback_vm *vm)
{
    mock_invalidations++;
    return mock_invalidate_hook ? mock_invalidate_hook(vm) : 0;
}
#ifndef MOCK_VIDEO_SUITE /* the video suite builds the real one */
int poulsback_video_vm_unmapped(struct poulsback_vm *vm);
static unsigned mock_video_unmaps; /* the calls */
int poulsback_video_vm_unmapped(struct poulsback_vm *vm)
{
    (void)vm;
    mock_video_unmaps++;
    return 0;
}
#endif
/* The UAPI headers' types (include/uapi/poulsback, libdrm's drm.h). */
typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef unsigned long long __u64;
typedef int32_t __s32;
typedef long long __s64;
/* linux/types.h: uint64_t is u64, where C99 has `long` on x86_64. */
#define uint64_t u64
typedef size_t __kernel_size_t;

#define PAGE_SHIFT 12
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define GFP_KERNEL 0U
#define __GFP_ZERO 1U
#define __GFP_DMA32 2U

#define container_of(ptr, type, member) ((type *)(void *)((char *)(ptr) - offsetof(type, member)))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define READ_ONCE(x) (x)
#define cmpxchg(ptr, old, new) __sync_val_compare_and_swap(ptr, old, new)
#define WRITE_ONCE(x, v) ((x) = (v))
#define smp_store_release(p, v) (*(p) = (v))
#define smp_load_acquire(p) (*(p))

/* A real CPU lock: snapshot tests run the actual VM source on two threads.
 * Depth checks reject sleeping/allocation/cache flush/free in the IRQ lock. */
typedef struct {
    atomic_bool held;
} raw_spinlock_t;
static _Thread_local unsigned mock_raw_depth, mock_irq_depth;
static _Thread_local bool mock_in_irq;
static void (*mock_before_raw_lock)(void);
#define DEFINE_RAW_SPINLOCK(name) raw_spinlock_t name = {false}
static inline void raw_spin_lock_init(raw_spinlock_t *lock)
{
    atomic_init(&lock->held, false);
}
static inline void mock_raw_lock(raw_spinlock_t *lock, unsigned long *flags)
{
    *flags = mock_irq_depth++;
    if (mock_before_raw_lock)
        mock_before_raw_lock();
    while (atomic_exchange_explicit(&lock->held, true, memory_order_acquire))
        ;
    mock_raw_depth++;
}
static inline void mock_raw_unlock(raw_spinlock_t *lock, unsigned long flags)
{
    if (!mock_raw_depth || !mock_irq_depth)
        abort();
    mock_raw_depth--;
    atomic_store_explicit(&lock->held, false, memory_order_release);
    mock_irq_depth = (unsigned)flags;
}
#define raw_spin_lock_irqsave(lock, flags) mock_raw_lock((lock), &(flags))
#define raw_spin_unlock_irqrestore(lock, flags) mock_raw_unlock((lock), (flags))

static unsigned mock_warnings;
static int mock_warn(int condition)
{
    mock_warnings += condition != 0;
    return condition;
}
#define WARN_ON(x) mock_warn(!!(x))
#define WARN_ON_ONCE(x) mock_warn(!!(x))

/* Pages: live count, a fake physical address per page, and an optional
 * failure of the Nth allocation from now (0: none). */
struct page {
    void *data;
    u64 phys;
    unsigned gfp; /* the allocation's flags, for tests that pin them */
};
static void (*mock_page_address_hook)(const struct page *page);
static void (*mock_flush_hook)(void *address);
static unsigned mock_pages_live, mock_page_serial, mock_page_fail_in;

/* P as an allocator gives it: old memory unless the caller asks for a clear one. */
static inline void *mock_fill(void *p, size_t size, unsigned gfp)
{
    return p ? memset(p, gfp & __GFP_ZERO ? 0 : 0xa5, size) : NULL;
}

static struct page *alloc_page(unsigned gfp)
{
    struct page *page;
    if (mock_raw_depth || mock_in_irq)
        abort();
    if (mock_page_fail_in && !--mock_page_fail_in)
        return NULL;
    page = calloc(1, sizeof(*page));
    if (!page)
        abort();
    page->data = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    if (!page->data)
        abort();
    mock_fill(page->data, PAGE_SIZE, gfp);
    page->phys = 0x10000000ULL + (u64)++mock_page_serial * PAGE_SIZE;
    if (!(gfp & __GFP_DMA32))
        page->phys += 1ULL << 32;
    page->gfp = gfp;
    mock_pages_live++;
    return page;
}

static void __free_page(struct page *page)
{
    if (mock_raw_depth || mock_in_irq)
        abort();
    free(page->data);
    free(page);
    mock_pages_live--;
}

static void *page_address(const struct page *page)
{
    if (mock_page_address_hook)
        mock_page_address_hook(page);
    return page->data;
}

static u64 page_to_phys(const struct page *page)
{
    return page->phys;
}

static unsigned mock_flushes;
static u64 mock_flush_bytes;
static void clflush_cache_range(void *address, unsigned int size)
{
    /* Multi-line/page flushes stay outside raw_spinlock and IRQ lock; a single
     * 64-byte cache-line clflush (MK ring head + kicker) is atomic and IRQ-safe. */
    if (mock_raw_depth || (mock_in_irq && size > 64U))
        abort();
    mock_flushes++;
    mock_flush_bytes += size;
    if (mock_flush_hook)
        mock_flush_hook(address);
}

/* kvcalloc fails while mock_kvcalloc_fail is set; kvfree takes NULL. */
static bool mock_kvcalloc_fail;
static unsigned mock_kv_live;

static void *kzalloc(size_t size, unsigned gfp)
{
    (void)gfp;
    return calloc(1, size);
}

static inline void *kmalloc(size_t size, unsigned gfp)
{
    return mock_fill(malloc(size), size, gfp);
}

static void kfree(const void *p)
{
    free((void *)p);
}

static inline void *kvcalloc(size_t n, size_t size, unsigned gfp)
{
    void *p;
    (void)gfp;
    if (mock_kvcalloc_fail)
        return NULL;
    p = calloc(n, size);
    if (!p)
        abort();
    mock_kv_live++;
    return p;
}

static inline void kvfree(const void *p)
{
    if (p)
        mock_kv_live--;
    free((void *)p);
}

struct mutex {
    int held;
};
static void mutex_init(struct mutex *m)
{
    m->held = 0;
}
/* Runs before each mutex_lock takes M: another thread just ahead of it. */
static void (*mock_mutex_hook)(struct mutex *m);
static void mutex_lock(struct mutex *m)
{
    if (mock_mutex_hook)
        mock_mutex_hook(m);
    if (mock_raw_depth || mock_in_irq)
        abort();
    if (m->held++)
        abort();
}
static bool mock_mutex_signal; /* the next interruptible lock is interrupted */
static inline int mutex_lock_interruptible(struct mutex *m)
{
    if (mock_mutex_signal) {
        mock_mutex_signal = false;
        return -EINTR;
    }
    mutex_lock(m);
    return 0;
}
static void mutex_unlock(struct mutex *m)
{
    if (!m->held--)
        abort();
}
static void mutex_destroy(struct mutex *m)
{
    if (m->held)
        abort();
}

typedef struct {
    int counter;
} atomic_t;
static int atomic_read(const atomic_t *v)
{
    return v->counter;
}
static void atomic_inc(atomic_t *v)
{
    v->counter++;
}
static void atomic_add(u32 i, atomic_t *v)
{
    v->counter += (int)i;
}
typedef struct {
    long long counter;
} atomic64_t;
#define ATOMIC64_INIT(i) {(i)}
static unsigned atomic64_sets;
static inline void atomic64_set(atomic64_t *v, long long i)
{
    v->counter = i;
    atomic64_sets++;
}

struct kref {
    int refcount;
};
static void kref_init(struct kref *k)
{
    k->refcount = 1;
}
static void kref_get(struct kref *k)
{
    k->refcount++;
}
static inline unsigned int kref_read(const struct kref *k)
{
    return (unsigned int)k->refcount;
}
static int kref_put(struct kref *k, void (*release)(struct kref *))
{
    if (--k->refcount)
        return 0;
    release(k);
    return 1;
}

#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define ERR_CAST(p) ((void *)(p))

/* drm_mm: up to MOCK_MM_NODES nodes, first fit. */
#define MOCK_MM_NODES 80 /* the scratch page and all 64 scene slots, with room */
enum drm_mm_insert_mode { DRM_MM_INSERT_BEST, DRM_MM_INSERT_LOW };
struct drm_mm;
struct drm_mm_node {
    u64 start, size;
    bool allocated;
    struct drm_mm *mm;
};
struct drm_mm {
    u64 start, size;
    struct drm_mm_node *nodes[MOCK_MM_NODES];
};

static void drm_mm_init(struct drm_mm *mm, u64 start, u64 size)
{
    memset(mm, 0, sizeof(*mm));
    mm->start = start;
    mm->size = size;
}

static bool drm_mm_node_allocated(const struct drm_mm_node *node)
{
    return node->allocated;
}

static bool drm_mm_clean(const struct drm_mm *mm)
{
    for (unsigned i = 0; i < MOCK_MM_NODES; i++)
        if (mm->nodes[i])
            return false;
    return true;
}

static void drm_mm_takedown(struct drm_mm *mm)
{
    if (!drm_mm_clean(mm))
        abort();
}

static bool mock_mm_free(const struct drm_mm *mm, u64 start, u64 size)
{
    if (start < mm->start || start + size > mm->start + mm->size)
        return false;
    for (unsigned i = 0; i < MOCK_MM_NODES; i++) {
        const struct drm_mm_node *n = mm->nodes[i];
        if (n && start < n->start + n->size && n->start < start + size)
            return false;
    }
    return true;
}

static int mock_mm_add(struct drm_mm *mm, struct drm_mm_node *node)
{
    for (unsigned i = 0; i < MOCK_MM_NODES; i++)
        if (!mm->nodes[i]) {
            mm->nodes[i] = node;
            node->allocated = true;
            node->mm = mm;
            return 0;
        }
    return -ENOSPC;
}

static int drm_mm_reserve_node(struct drm_mm *mm, struct drm_mm_node *node)
{
    return mock_mm_free(mm, node->start, node->size) ? mock_mm_add(mm, node) : -ENOSPC;
}

static int drm_mm_insert_node_in_range(struct drm_mm *mm, struct drm_mm_node *node, u64 size,
                                       u64 alignment, unsigned long color, u64 start, u64 end,
                                       enum drm_mm_insert_mode mode)
{
    (void)color;
    (void)mode;
    for (u64 va = start; va + size <= end; va += alignment ? alignment : PAGE_SIZE)
        if (mock_mm_free(mm, va, size)) {
            node->start = va;
            node->size = size;
            return mock_mm_add(mm, node);
        }
    return -ENOSPC;
}

static void drm_mm_remove_node(struct drm_mm_node *node)
{
    for (unsigned i = 0; i < MOCK_MM_NODES; i++)
        if (node->mm->nodes[i] == node)
            node->mm->nodes[i] = NULL;
    node->allocated = false;
}
#endif
