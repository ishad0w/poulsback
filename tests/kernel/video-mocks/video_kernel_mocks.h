// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU substitutes for the kernel interfaces kernel/video/poulsback_video.c and
 * kernel/video/poulsback_msvdx_hw.c use, for the `video` host suite, over the vm
 * suite's pages, allocations and locks. MMIO goes to the suite's register model
 * (mock_mmio_read/write, defined by the test); the clock moves 1 us per read.
 * The scheduler, fences, GEM objects, files and address spaces are counters the
 * suite reads: nothing here models a device. Every kernel header the two files
 * name resolves to this one. */
#ifndef VIDEO_KERNEL_MOCKS_H
#define VIDEO_KERNEL_MOCKS_H

/* vm_kernel_mocks.h stands in poulsback_video_vm_unmapped for the vm suites;
 * this suite builds the real one. */
#define MOCK_VIDEO_SUITE 1
#include "../vm-mocks/vm_kernel_mocks.h"

#include <limits.h>
#include <stdio.h>

typedef uint8_t u8;
typedef long long s64;
typedef long long ktime_t;
typedef int64_t loff_t;

#define __iomem
#define __user
#define __rcu
#define __always_unused
#define U32_MAX UINT32_MAX
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define min_t(type, a, b) ((type)(a) < (type)(b) ? (type)(a) : (type)(b))
#define BUILD_BUG_ON(c) _Static_assert(!(c), #c)
#define NSEC_PER_SEC 1000000000ULL
#define NSEC_PER_MSEC 1000000ULL
#define NSEC_PER_USEC 1000ULL
#define cpu_relax() ((void)0)
#define wmb() ((void)0)
#define lockdep_is_held(l) ((void)(l), 1)
#define u64_to_user_ptr(x) ((void *)(uintptr_t)(x))
#define clamp_t(type, v, lo, hi)                                                                   \
    min_t(type, (type)(hi), ((type)(v) < (type)(lo) ? (type)(lo) : (type)(v)))

static inline u64 div_u64(u64 a, u32 b)
{
    return a / b;
}
static inline void *memchr_inv(const void *p, int c, size_t n)
{
    const unsigned char *b = p;
    size_t i;
    for (i = 0; i < n; i++)
        if (b[i] != (unsigned char)c)
            return (void *)(b + i);
    return NULL;
}
static inline unsigned long copy_from_user(void *to, const void *from, unsigned long n)
{
    memcpy(to, from, n);
    return 0;
}

/* The register model: an offset into the unit's MMIO window. */
static u32 mock_mmio_read(u32 offset);
static void mock_mmio_write(u32 offset, u32 value);
static unsigned char mock_mmio_window[0x10000];
static u64 mock_now_ns;

static inline u32 mock_mmio_offset(const volatile void *addr)
{
    return (u32)((const volatile unsigned char *)addr - mock_mmio_window);
}
static inline u32 readl(const volatile void *addr)
{
    mock_now_ns += 1000;
    return mock_mmio_read(mock_mmio_offset(addr));
}
static inline void writel(u32 value, volatile void *addr)
{
    mock_mmio_write(mock_mmio_offset(addr), value);
}
static inline void *ioremap(u64 phys, size_t size)
{
    (void)phys;
    return size <= sizeof(mock_mmio_window) ? mock_mmio_window : NULL;
}
static inline void iounmap(volatile void *addr)
{
    (void)addr;
}
static inline ktime_t ktime_get(void)
{
    return (ktime_t)mock_now_ns;
}
static inline u64 ktime_get_ns(void)
{
    return mock_now_ns;
}
static inline s64 ktime_us_delta(ktime_t later, ktime_t earlier)
{
    return (later - earlier) / 1000;
}
static inline void udelay(unsigned long us)
{
    mock_now_ns += (u64)us * 1000;
}
/* Run at each sleep: what the suite lets happen meanwhile (an interrupt). */
static void (*mock_on_sleep)(void);
static inline void usleep_range(unsigned long min, unsigned long max)
{
    (void)max;
    if (mock_raw_depth)
        abort(); /* never sleeps under irq_lock */
    udelay(min);
    if (mock_on_sleep)
        mock_on_sleep();
}
#define read_poll_timeout(op, val, cond, sleep_us, timeout_us, sleep_before_read, ...)             \
    __extension__({                                                                                \
        u64 timeout_ = ktime_get_ns() + (u64)(timeout_us) * 1000;                                  \
        for (;;) {                                                                                 \
            (val) = op(__VA_ARGS__);                                                               \
            if (cond)                                                                              \
                break;                                                                             \
            if (ktime_get_ns() > timeout_) {                                                       \
                (val) = op(__VA_ARGS__);                                                           \
                break;                                                                             \
            }                                                                                      \
            udelay(sleep_us);                                                                      \
        }                                                                                          \
        (cond) ? 0 : -ETIMEDOUT;                                                                   \
    })
#define readl_poll_timeout(addr, val, cond, delay_us, timeout_us)                                  \
    read_poll_timeout(readl, val, cond, delay_us, timeout_us, false, addr)
#define readl_poll_timeout_atomic(addr, val, cond, delay_us, timeout_us)                           \
    read_poll_timeout(readl, val, cond, delay_us, timeout_us, false, addr)

/* The work queue: schedule_work only marks the item; flush_work runs it at
 * once, outside any lock, as the suite or the quiesce asks. */
struct work_struct {
    void (*func)(struct work_struct *work);
    bool pending;
};
#define INIT_WORK(w, f) ((w)->func = (f), (w)->pending = false)
static unsigned mock_works_scheduled;
static inline bool schedule_work(struct work_struct *w)
{
    if (w->pending)
        return false;
    w->pending = true;
    mock_works_scheduled++;
    return true;
}
static inline bool flush_work(struct work_struct *w)
{
    if (mock_raw_depth)
        abort(); /* never waits under irq_lock */
    if (!w->pending)
        return false;
    w->pending = false;
    w->func(w);
    return true;
}

/* A delayed item: the delay is recorded; flush_work(&dw->work) runs it. */
struct delayed_work {
    struct work_struct work;
    unsigned long delay;
};
#define INIT_DELAYED_WORK(w, f) (INIT_WORK(&(w)->work, (f)), (w)->delay = 0)
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
static inline bool schedule_delayed_work(struct delayed_work *w, unsigned long delay)
{
    w->delay = delay;
    return schedule_work(&w->work);
}
/* Items a cancel found pending. */
static unsigned mock_delayed_cancelled;
static void mock_tdr_cancel_sync(struct delayed_work *w);
static inline bool cancel_delayed_work_sync(struct delayed_work *w)
{
    bool pending;

    if (mock_raw_depth)
        abort(); /* never waits under irq_lock */
    /* A running item finishes before the cancel returns. */
    mock_tdr_cancel_sync(w);
    pending = w->work.pending;
    w->work.pending = false;
    mock_delayed_cancelled += pending;
    return pending;
}

/* jiffies: 1 ms each, from the same clock. */
#define jiffies ((unsigned long)(mock_now_ns / 1000000ULL))
static inline unsigned long msecs_to_jiffies(unsigned int ms)
{
    return ms;
}
#define time_before(a, b) ((long)((a) - (b)) < 0)

static inline u32 get_unaligned_le32(const void *p)
{
    const unsigned char *b = p;
    return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}
static inline void put_unaligned_le32(u32 value, void *p)
{
    unsigned char *b = p;
    b[0] = (unsigned char)value;
    b[1] = (unsigned char)(value >> 8);
    b[2] = (unsigned char)(value >> 16);
    b[3] = (unsigned char)(value >> 24);
}

/* Allocations beside the vm suite's. */
static inline void *kvmalloc(size_t size, unsigned gfp)
{
    return kvcalloc(1, size, gfp);
}
static inline void *kvmalloc_array(size_t n, size_t size, unsigned gfp)
{
    return kvcalloc(n, size, gfp);
}
static inline void *kmalloc_array(size_t n, size_t size, unsigned gfp)
{
    (void)gfp;
    return calloc(n, size);
}
static inline void *kcalloc(size_t n, size_t size, unsigned gfp)
{
    return kmalloc_array(n, size, gfp);
}
/* Page references: the suite's state pages (the vm suite's alloc_page). */
#define MOCK_PAGE_REFS 1024 /* two sets of 128 shadow command pages and the state pages */
static struct {
    const struct page *page;
    int refs;
} mock_page_refs[MOCK_PAGE_REFS];
static int *mock_page_ref(const struct page *page)
{
    unsigned i, free_slot = MOCK_PAGE_REFS;
    for (i = 0; i < MOCK_PAGE_REFS; i++) {
        if (mock_page_refs[i].page == page)
            return &mock_page_refs[i].refs;
        if (!mock_page_refs[i].page && free_slot == MOCK_PAGE_REFS)
            free_slot = i;
    }
    if (free_slot == MOCK_PAGE_REFS)
        abort();
    mock_page_refs[free_slot].page = page;
    mock_page_refs[free_slot].refs = 1;
    return &mock_page_refs[free_slot].refs;
}
static inline void get_page(struct page *page)
{
    ++*mock_page_ref(page);
}
static inline void put_page(struct page *page)
{
    int *refs = mock_page_ref(page);
    if (mock_raw_depth)
        abort();
    if (--*refs == 0) {
        unsigned i;
        for (i = 0; i < MOCK_PAGE_REFS; i++)
            if (mock_page_refs[i].page == page)
                mock_page_refs[i].page = NULL;
        __free_page(page);
    }
}

/* Locks over the vm suite's raw lock: sleeping or freeing pages under one aborts. */
typedef struct {
    raw_spinlock_t raw;
    unsigned long raw_flags;
} spinlock_t;
#define spin_lock_init(l) raw_spin_lock_init(&(l)->raw)
#define spin_lock_irqsave(l, flags) mock_raw_lock(&(l)->raw, &(flags))
#define spin_unlock_irqrestore(l, flags) mock_raw_unlock(&(l)->raw, (flags))
#define spin_lock(l)                                                                               \
    do {                                                                                           \
        unsigned long mock_f_;                                                                     \
        mock_raw_lock(&(l)->raw, &mock_f_);                                                        \
        (l)->raw_flags = mock_f_;                                                                  \
    } while (0)
#define spin_unlock(l) mock_raw_unlock(&(l)->raw, (l)->raw_flags)
#define DEFINE_MUTEX(name) struct mutex name = {0}

/* Wait queues: a wake is counted; a wait whose condition is false calls the
 * suite's hook, which stands for what happens while it sleeps (a job's
 * release, a signal, a HOLD) and returns the wait's result (0: timed out). */
#define ERESTARTSYS 512
typedef struct {
    int unused;
} wait_queue_head_t;
#define init_waitqueue_head(w) ((void)(w))
static unsigned mock_wakeups;
#define wake_up(w) ((void)(w), mock_wakeups++)
static long (*mock_wait_hook)(void);
#define wait_event_interruptible_timeout(wq, cond, t)                                              \
    ((void)(t), (cond) ? 1L : (mock_wait_hook ? mock_wait_hook() : (abort(), 0L)))

struct list_head {
    struct list_head *next, *prev;
};
static inline void INIT_LIST_HEAD(struct list_head *l)
{
    l->next = l->prev = l;
}
static inline void list_add_tail(struct list_head *n, struct list_head *h)
{
    n->prev = h->prev;
    n->next = h;
    h->prev->next = n;
    h->prev = n;
}
static inline void list_add(struct list_head *n, struct list_head *h)
{
    n->next = h->next;
    n->prev = h;
    h->next->prev = n;
    h->next = n;
}
static inline void list_del_init(struct list_head *n)
{
    n->prev->next = n->next;
    n->next->prev = n->prev;
    INIT_LIST_HEAD(n);
}
static inline int list_empty(const struct list_head *h)
{
    return h->next == h;
}
#define list_entry(p, type, member) container_of(p, type, member)
#define list_first_entry(h, type, member) list_entry((h)->next, type, member)
#define list_for_each_entry(pos, h, member)                                                        \
    for (pos = list_entry((h)->next, __typeof__(*pos), member); &pos->member != (h);               \
         pos = list_entry(pos->member.next, __typeof__(*pos), member))

static inline void atomic_dec(atomic_t *v)
{
    v->counter--;
}

/* RCU: one CPU; a grace period has nothing to wait for. */
struct rcu_head {
    void (*func)(struct rcu_head *);
};
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
#define rcu_dereference(p) (p)
#define rcu_dereference_protected(p, c) ((void)(c), (p))
#define rcu_assign_pointer(p, v) ((p) = (v))
static inline void synchronize_rcu(void)
{
}
static inline void rcu_barrier(void)
{
}
static inline void call_rcu(struct rcu_head *head, void (*func)(struct rcu_head *))
{
    func(head);
}

/* Module references: the suite reads the count (a HOLD pins one). */
static int mock_module_refs;
#define THIS_MODULE NULL
#define __module_get(m) ((void)(m), mock_module_refs++)
/* A module parameter is a plain variable the test sets. */
#define module_param(name, type, perm) extern int video_mock_param_##name
/* Host fixtures keep the driver's self-checks (the product module builds with 0). */
#define POULSBACK_SELFCHECK 1
#define MODULE_PARM_DESC(name, desc) _Static_assert(sizeof(desc) > 1, #name)
#define module_put(m) ((void)(m), mock_module_refs--)

/* drm_print and dev_* messages: errors are counted, the last one kept. */
struct device {
    int unused;
};
struct dentry;
struct drm_minor {
    struct dentry *debugfs_root;
};
struct drm_device {
    struct device *dev;
    struct drm_minor *primary;
};
struct drm_file {
    void *driver_priv;
};
/* The errors since a test set mock_drm_errors to 0: the count, the first and the
 * last line. */
static unsigned mock_drm_errors;
static char mock_drm_first_error[256], mock_drm_last_error[256];
static char mock_drm_line[256];
#define drm_info(dev, ...)                                                                         \
    ((void)(dev), (void)snprintf(mock_drm_line, sizeof(mock_drm_line), __VA_ARGS__))
#define drm_warn(dev, ...) drm_info(dev, __VA_ARGS__)
#define drm_err(dev, ...)                                                                          \
    ((void)(dev), (void)snprintf(mock_drm_last_error, sizeof(mock_drm_last_error), __VA_ARGS__),   \
     (void)(mock_drm_errors++ ? 0                                                                  \
                              : snprintf(mock_drm_first_error, sizeof(mock_drm_first_error), "%s", \
                                         mock_drm_last_error)))
#define drm_err_once(dev, ...) drm_err(dev, __VA_ARGS__)
/* <linux/ratelimit.h> within one interval: each call site (or state) prints its
 * first mock_ratelimit_burst lines, then none. A test sets the burst and moves to
 * a new interval with mock_ratelimit_reset(); by default nothing is limited. */
struct ratelimit_state {
    unsigned epoch, printed;
};
static unsigned mock_ratelimit_epoch = 1, mock_ratelimit_burst = UINT_MAX,
                mock_ratelimit_suppressed;
static inline void mock_ratelimit_reset(unsigned burst)
{
    mock_ratelimit_epoch++;
    mock_ratelimit_burst = burst;
    mock_ratelimit_suppressed = 0;
}
static inline bool mock_ratelimit(struct ratelimit_state *rs)
{
    if (rs->epoch != mock_ratelimit_epoch) {
        rs->epoch = mock_ratelimit_epoch;
        rs->printed = 0;
    }
    if (rs->printed < mock_ratelimit_burst) {
        rs->printed++;
        return true;
    }
    mock_ratelimit_suppressed++;
    return false;
}
#define DEFAULT_RATELIMIT_INTERVAL 5
#define DEFAULT_RATELIMIT_BURST 10
#define DEFINE_RATELIMIT_STATE(name, interval, burst) struct ratelimit_state name = {0, 0}
#define __ratelimit(rs) mock_ratelimit(rs)
#define MOCK_RATELIMITED(print)                                                                    \
    do {                                                                                           \
        static struct ratelimit_state mock_rs_;                                                    \
        if (mock_ratelimit(&mock_rs_))                                                             \
            print;                                                                                 \
    } while (0)
#define drm_err_ratelimited(dev, ...) MOCK_RATELIMITED(drm_err(dev, __VA_ARGS__))
#define dev_warn(dev, ...) drm_info(dev, __VA_ARGS__)
#define dev_warn_ratelimited(dev, ...) MOCK_RATELIMITED(drm_info(dev, __VA_ARGS__))
#define dev_info_ratelimited(dev, ...) MOCK_RATELIMITED(drm_info(dev, __VA_ARGS__))
#define dev_info(dev, ...) drm_info(dev, __VA_ARGS__)
static inline bool drm_dev_enter(struct drm_device *dev, int *idx)
{
    (void)dev;
    *idx = 0;
    return true;
}
static inline void drm_dev_exit(int idx)
{
    (void)idx;
}

/* PCI: one Poulsbo function. */
struct pci_dev {
    u16 device;
    int irq;
};
static struct pci_dev mock_pdev = {.device = 0x8108, .irq = 16};
#define PCI_REVISION_ID 0x08
static inline struct pci_dev *to_pci_dev(struct device *dev)
{
    (void)dev;
    return &mock_pdev;
}
static inline int pci_read_config_byte(const struct pci_dev *pdev, int where, u8 *value)
{
    (void)pdev;
    (void)where;
    *value = 6;
    return 0;
}

/* psb_drv.h: a Poulsbo device. The MSVDX route (psb_msvdx_irq) and the IRQ
 * drain are logged in the suite's order log beside the register writes. */
struct drm_psb_private {
    u64 vdc_phys_start;
    void *vdc_reg;
    unsigned long ospm_base, apm_base;
    bool irq_enabled;
};
static struct drm_psb_private mock_dev_priv = {.irq_enabled = true};
static unsigned mock_power_ons, mock_power_offs;
static bool mock_route_open;
static void mock_order(u32 event);
#define MOCK_ORDER_ROUTE_OFF 0xF0000001U
#define MOCK_ORDER_ROUTE_ON 0xF0000002U
#define MOCK_ORDER_SYNC_IRQ 0xF0000003U
static inline struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    (void)dev;
    return &mock_dev_priv;
}
#define IS_PSB(dev) ((void)(dev), 1)
#define IS_MRST(dev) ((void)(dev), 0)
#define IS_TNC(dev) ((void)(dev), 0)
static inline int psb_msvdx_power(struct drm_device *dev, bool on)
{
    (void)dev;
    if (on)
        mock_power_ons++;
    else
        mock_power_offs++;
    return 0;
}
/* An MSVDX event raised after the unit's interrupt enable and before the
 * route opens (the suite's hook): no edge latches, so no handler runs. */
static void (*mock_route_on_hook)(void);
static inline void psb_msvdx_irq(struct drm_psb_private *dev_priv, bool on)
{
    (void)dev_priv;
    if (on && mock_route_on_hook)
        mock_route_on_hook();
    mock_route_open = on;
    mock_order(on ? MOCK_ORDER_ROUTE_ON : MOCK_ORDER_ROUTE_OFF);
}
/* A handler still in flight when the drain starts (the suite's hook). */
static void (*mock_sync_irq_hook)(void);
static inline void synchronize_irq(int irq)
{
    (void)irq;
    if (mock_raw_depth)
        abort();
    if (mock_sync_irq_hook)
        mock_sync_irq_hook();
    mock_order(MOCK_ORDER_SYNC_IRQ);
}
static inline bool gma_display_get(struct drm_device *dev)
{
    (void)dev;
    return true;
}
static inline void gma_display_put(struct drm_device *dev)
{
    (void)dev;
}
static inline bool gma_power_begin(struct drm_device *dev, bool force)
{
    (void)dev;
    (void)force;
    return true;
}
static inline void gma_power_end(struct drm_device *dev)
{
    (void)dev;
}
static inline bool oaktrail_sleep_supported(struct drm_device *dev)
{
    (void)dev;
    return false;
}
/* Reached only on Lincroft (Oak Trail), which this suite does not model. */
#define PSB_PM_SSS 0
#define PSB_APM_STS 0
#define PSB_PWRGT_DISPLAY_MASK 0U
#define PSB_PWRGT_VID_DEC_MASK 0U
#define PSB_MSVDX_CLOCKGATING 0
#define MRST_PERF_MODE 0
#define inl(port) ((void)(port), 0U)
#define PSB_RVDC32(reg) ((void)dev_priv, (void)(reg), 0U)
#define PSB_WVDC32(value, reg) ((void)(value), (void)(reg))
#define PSB_INT_IDENTITY_R 0x20A4
#define PSB_INT_MASK_R 0x20A8
#define PSB_INT_ENABLE_R 0x20A0

/* Fences: refcounted, signalled once, freed through their ops. */
struct dma_fence;
struct dma_fence_ops {
    const char *(*get_driver_name)(struct dma_fence *);
    const char *(*get_timeline_name)(struct dma_fence *);
    void (*release)(struct dma_fence *);
};
struct dma_fence {
    const struct dma_fence_ops *ops;
    struct rcu_head rcu;
    int refs, error;
    bool signaled;
    u64 context, seqno;
};
static unsigned mock_fence_contexts;
static inline u64 dma_fence_context_alloc(unsigned n)
{
    u64 c = mock_fence_contexts + 1U;
    mock_fence_contexts += n;
    return c;
}
static inline void dma_fence_init(struct dma_fence *f, const struct dma_fence_ops *ops,
                                  spinlock_t *lock, u64 context, u64 seqno)
{
    (void)lock;
    memset(f, 0, sizeof(*f));
    f->ops = ops;
    f->refs = 1;
    f->context = context;
    f->seqno = seqno;
}
static inline struct dma_fence *dma_fence_get(struct dma_fence *f)
{
    if (f)
        f->refs++;
    return f;
}
static inline void dma_fence_put(struct dma_fence *f)
{
    if (f && --f->refs == 0) {
        if (f->ops && f->ops->release)
            f->ops->release(f);
    }
}
static inline bool dma_fence_is_signaled(struct dma_fence *f)
{
    return f->signaled;
}
static inline void dma_fence_set_error(struct dma_fence *f, int error)
{
    f->error = error;
}
static void mock_sched_done_cb(struct dma_fence *f);
static inline int dma_fence_signal(struct dma_fence *f)
{
    f->signaled = true;
    mock_sched_done_cb(f);
    return 0;
}

/* The scheduler: the suite drives run_job, timedout_job and free_job itself.
 * Its thread is a park flag; its timeout work runs only as mock_tdr_inflight
 * (a timeout already running, which a synchronous cancel waits for). */
struct task_struct {
    bool parked;
    unsigned parks, unparks;
};
static inline void kthread_park(struct task_struct *t)
{
    if (t->parked)
        abort(); /* a second park WARNs in the kernel */
    t->parked = true;
    t->parks++;
}
static inline void kthread_unpark(struct task_struct *t)
{
    t->parked = false;
    t->unparks++;
}
struct drm_sched_backend_ops;
struct drm_gpu_scheduler {
    const struct drm_sched_backend_ops *ops;
    spinlock_t job_list_lock;
    struct list_head pending_list;
    struct task_struct *thread, mock_thread;
    struct delayed_work work_tdr;
    wait_queue_head_t wake_up_worker;
};
struct drm_sched_fence {
    struct dma_fence finished;
};
struct drm_sched_entity {
    struct drm_gpu_scheduler *sched;
};
/* mock_parent and mock_cb: the hardware fence run_job returned and whether the
 * scheduler's callback on it (which signals finished) is still attached; a
 * case that lists a job sets them. */
struct drm_sched_job {
    struct drm_sched_fence *s_fence;
    struct drm_gpu_scheduler *sched;
    struct list_head list;
    struct dma_fence *mock_parent;
    bool mock_cb;
};
enum drm_gpu_sched_stat { DRM_GPU_SCHED_STAT_NONE, DRM_GPU_SCHED_STAT_NOMINAL };
enum drm_sched_priority { DRM_SCHED_PRIORITY_NORMAL = 1 };
struct drm_sched_backend_ops {
    struct dma_fence *(*run_job)(struct drm_sched_job *);
    enum drm_gpu_sched_stat (*timedout_job)(struct drm_sched_job *);
    void (*free_job)(struct drm_sched_job *);
};
/* The job whose scheduler callback (drm_sched_job_done_cb) a case attached
 * to its hardware fence: signalling that fence signals the job's finished
 * fence while the callback is still attached. */
static struct drm_sched_job *mock_cb_job;
/* One look of the scheduler's thread (drm_sched_main), where a case sets mock_sched_thread, at each
 * wake: it frees the first pending job once that has finished, else takes the queued job, which
 * drm_sched_job_begin lists before run_job. The real thread looks again after each of those steps;
 * a case that needs no further wake after a step stands for the order where that second look came
 * before the change it checks. No timer: a case runs the timeout itself. */
static struct drm_gpu_scheduler *mock_sched_thread;
static struct drm_sched_job *mock_sched_queued;
static void mock_sched_look(void);
#define wake_up_interruptible(w) ((void)(w), mock_sched_look())
static void mock_sched_done_cb(struct dma_fence *f)
{
    if (mock_cb_job && mock_cb_job->mock_cb && mock_cb_job->mock_parent == f) {
        dma_fence_signal(&mock_cb_job->s_fence->finished);
        mock_sched_look();
    }
}
static void mock_sched_look(void)
{
    struct drm_gpu_scheduler *s = mock_sched_thread;
    struct drm_sched_job *job;

    if (!s)
        return;
    if (!list_empty(&s->pending_list)) {
        job = list_first_entry(&s->pending_list, struct drm_sched_job, list);
        if (job->s_fence->finished.signaled) {
            list_del_init(&job->list);
            s->ops->free_job(job);
            return;
        }
    }
    if (mock_sched_queued)
        list_add_tail(&mock_sched_queued->list, &s->pending_list);
    mock_sched_queued = NULL;
}
static unsigned mock_sched_cleanups;
struct drm_sched_init_args {
    const struct drm_sched_backend_ops *ops;
    struct workqueue_struct *timeout_wq;
    u32 credit_limit;
    unsigned int hang_limit;
    long timeout;
    atomic_t *score;
    const char *name;
    struct device *dev;
};
static inline int drm_sched_init(struct drm_gpu_scheduler *s,
                                 const struct drm_sched_init_args *args)
{
    s->ops = args->ops;
    spin_lock_init(&s->job_list_lock);
    INIT_LIST_HEAD(&s->pending_list);
    s->thread = &s->mock_thread;
    return 0;
}
static inline void drm_sched_fini(struct drm_gpu_scheduler *s)
{
    (void)s;
}

/* A timeout already running on system_wq when the case starts: it takes the
 * first pending job off the list and calls timedout_job, as
 * drm_sched_job_timedout (Linux 6.1 sched_main.c:315-357). */
static struct drm_gpu_scheduler *mock_tdr_inflight;
static unsigned mock_tdr_runs;
static void mock_tdr_run(void)
{
    struct drm_gpu_scheduler *s = mock_tdr_inflight;
    struct drm_sched_job *job;

    mock_tdr_inflight = NULL;
    if (!s || list_empty(&s->pending_list))
        return;
    mock_tdr_runs++;
    job = list_first_entry(&s->pending_list, struct drm_sched_job, list);
    list_del_init(&job->list);
    s->ops->timedout_job(job);
}
static void mock_tdr_cancel_sync(struct delayed_work *w)
{
    if (mock_tdr_inflight && w == &mock_tdr_inflight->work_tdr)
        mock_tdr_run();
}
static inline void drm_sched_job_cleanup(struct drm_sched_job *job)
{
    (void)job;
    mock_sched_cleanups++;
}
static inline int drm_sched_entity_init(struct drm_sched_entity *e, enum drm_sched_priority p,
                                        struct drm_gpu_scheduler **list, unsigned n, void *guilty)
{
    (void)p, (void)n, (void)guilty;
    e->sched = list[0];
    return 0;
}
static inline void drm_sched_entity_destroy(struct drm_sched_entity *e)
{
    (void)e;
}
static inline int drm_sched_job_init(struct drm_sched_job *job, struct drm_sched_entity *e,
                                     void *owner)
{
    (void)owner;
    job->sched = e->sched;
    return 0;
}
static inline void drm_sched_job_arm(struct drm_sched_job *job)
{
    (void)job;
}
static inline void drm_sched_entity_push_job(struct drm_sched_job *job)
{
    (void)job;
}
static inline int drm_sched_job_add_dependency(struct drm_sched_job *job, struct dma_fence *f)
{
    (void)job;
    dma_fence_put(f);
    return 0;
}
struct drm_gem_object;
static inline int drm_sched_job_add_implicit_dependencies(struct drm_sched_job *job,
                                                          struct drm_gem_object *obj, bool write)
{
    (void)job, (void)obj, (void)write;
    return 0;
}

/* GEM objects, reservations and syncobjs: the submit path, unused by the suite. */
struct dma_resv {
    int unused;
};
enum dma_resv_usage { DMA_RESV_USAGE_WRITE, DMA_RESV_USAGE_READ };
struct ww_acquire_ctx {
    int unused;
};
struct drm_gem_object {
    struct dma_resv *resv;
    int refs; /* the suite's: one per job holding it */
};
static inline int drm_gem_lock_reservations(struct drm_gem_object **objs, int count,
                                            struct ww_acquire_ctx *ctx)
{
    (void)objs, (void)count, (void)ctx;
    return 0;
}
static inline void drm_gem_unlock_reservations(struct drm_gem_object **objs, int count,
                                               struct ww_acquire_ctx *ctx)
{
    (void)objs, (void)count, (void)ctx;
}
static inline int dma_resv_reserve_fences(struct dma_resv *r, unsigned n)
{
    (void)r, (void)n;
    return 0;
}
static inline void dma_resv_add_fence(struct dma_resv *r, struct dma_fence *f,
                                      enum dma_resv_usage u)
{
    (void)r, (void)f, (void)u;
}
struct drm_syncobj {
    int unused;
};
static inline struct drm_syncobj *drm_syncobj_find(struct drm_file *file, u32 handle)
{
    (void)file, (void)handle;
    return NULL;
}
static inline int drm_syncobj_find_fence(struct drm_file *file, u32 handle, u64 point, u64 flags,
                                         struct dma_fence **fence)
{
    (void)file, (void)handle, (void)point, (void)flags;
    *fence = NULL;
    return -ENOENT;
}
static inline void drm_syncobj_replace_fence(struct drm_syncobj *s, struct dma_fence *f)
{
    (void)s, (void)f;
}
static inline void drm_syncobj_put(struct drm_syncobj *s)
{
    (void)s;
}

/* debugfs and seq_file: present, never shown by the suite. */
struct seq_file {
    void *private;
};
struct inode;
struct file;
#define seq_printf(m, ...)                                                                         \
    ((void)(m), (void)snprintf(mock_drm_line, sizeof(mock_drm_line), __VA_ARGS__))
#define seq_puts(m, s) ((void)(m), (void)(s))
#define DEFINE_SHOW_ATTRIBUTE(name) static const int name##_fops __attribute__((unused)) = 0
static inline struct dentry *debugfs_create_file(const char *name, unsigned mode,
                                                 struct dentry *parent, void *data, const int *fops)
{
    (void)name, (void)mode, (void)parent, (void)data, (void)fops;
    return NULL;
}

#endif
