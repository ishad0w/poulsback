// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU substitutes for the kernel interfaces kernel/video/poulsback_video.c and
 * kernel/video/poulsback_msvdx_hw.c use, for the `video` host suite, over the vm
 * suite's pages, allocations and locks. MMIO goes to the suite's register model
 * (mock_mmio_read/write, defined by the test); the clock moves 1 us per read.
 * The scheduler, fences, GEM objects, files and address spaces are counters the
 * suite reads, and mock_step_fail_in fails one of the calls between a submit's
 * validation and its queueing: nothing here models a device. Every kernel header
 * the two files name resolves to this one. */
#ifndef VIDEO_KERNEL_MOCKS_H
#define VIDEO_KERNEL_MOCKS_H

/* vm_kernel_mocks.h stands in poulsback_video_vm_unmapped for the vm suites;
 * this suite builds the real one. */
#define MOCK_VIDEO_SUITE 1
#include "../vm-mocks/vm_kernel_mocks.h"
#include "poulsback_msvdx_platform.h"

#include <limits.h>
#include <stdarg.h>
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
/* Nothing is mapped in the first page. */
static inline unsigned long copy_from_user(void *to, const void *from, unsigned long n)
{
    if ((uintptr_t)from < PAGE_SIZE)
        return n;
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
static u64 mock_ioremap_phys; /* the last mapping */
static size_t mock_ioremap_size;
static inline void *ioremap(u64 phys, size_t size)
{
    mock_ioremap_phys = phys;
    mock_ioremap_size = size;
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
    unsigned disabled;
};
#define INIT_WORK(w, f) ((w)->func = (f), (w)->pending = false, (w)->disabled = 0)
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

/* Without waiting: a running item goes on. */
static inline bool cancel_delayed_work(struct delayed_work *w)
{
    bool pending = w->work.pending;

    w->work.pending = false;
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
    return mock_fill(kvcalloc(1, size, gfp), size, gfp);
}
static inline void *kvmalloc_array(size_t n, size_t size, unsigned gfp)
{
    return mock_fill(kvcalloc(n, size, gfp), n * size, gfp);
}
static inline void *kmalloc_array(size_t n, size_t size, unsigned gfp)
{
    return mock_fill(calloc(n, size), n * size, gfp);
}
static inline void *kcalloc(size_t n, size_t size, unsigned gfp)
{
    (void)gfp;
    return calloc(n, size);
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
#define list_first_entry_or_null(h, type, member)                                                  \
    (list_empty(h) ? NULL : list_first_entry(h, type, member))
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
struct dentry {
    int unused;
};
struct drm_minor {
    struct dentry *debugfs_root;
};
struct drm_device {
    struct device *dev;
    struct drm_minor *primary;
};
struct drm_file {
    void *driver_priv;
    u64 client_id;
};
/* The errors since a test set mock_drm_errors to 0: the count, the first and the
 * last line. */
static unsigned mock_drm_errors;
static char mock_drm_first_error[512], mock_drm_last_error[512];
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
#define drm_info_once(dev, ...) drm_info(dev, __VA_ARGS__)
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
static unsigned mock_warn_lines;
#define dev_warn_ratelimited(dev, ...)                                                             \
    MOCK_RATELIMITED((mock_warn_lines++, drm_info(dev, __VA_ARGS__)))
#define dev_info_ratelimited(dev, ...) MOCK_RATELIMITED(drm_info(dev, __VA_ARGS__))
#define dev_info(dev, ...) drm_info(dev, __VA_ARGS__)
static bool mock_unplugged;
static unsigned mock_dev_entered;
static inline bool drm_dev_enter(struct drm_device *dev, int *idx)
{
    (void)dev;
    *idx = 0;
    mock_dev_entered += !mock_unplugged;
    return !mock_unplugged;
}
static inline void drm_dev_exit(int idx)
{
    (void)idx;
    mock_dev_entered--;
}

/* PCI: one function. */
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
static inline int pci_read_config_dword(const struct pci_dev *pdev, int where, u32 *value)
{
    (void)pdev;
    (void)where;
    *value = 0;
    return 0;
}
static inline int pci_read_config_byte(const struct pci_dev *pdev, int where, u8 *value)
{
    (void)pdev;
    (void)where;
    *value = 6;
    return 0;
}

/* psb_drv.h: a Poulsbo device; with mock_oaktrail_ops an Oak Trail one. The MSVDX
 * route (psb_msvdx_irq) and the IRQ drain are logged in the suite's order log
 * beside the register writes. */
struct psb_ops {
    const struct poulsback_msvdx_platform *msvdx;
};
static const struct psb_ops mock_poulsbo_ops = {&poulsback_msvdx_poulsbo};
static const struct psb_ops mock_oaktrail_ops = {&poulsback_msvdx_oaktrail};
static const struct psb_ops mock_tunnel_creek_ops = {&poulsback_msvdx_tunnel_creek};
struct drm_psb_private {
    const struct psb_ops *ops;
    u64 vdc_phys_start;
    void *vdc_reg;
    unsigned long ospm_base, apm_base;
    bool irq_enabled;
};
static struct drm_psb_private mock_dev_priv = {.ops = &mock_poulsbo_ops, .irq_enabled = true};
static unsigned mock_power_ons, mock_power_offs;
static int mock_power_on_ret;             /* what the power-on request returns */
static int mock_power_off_ret;            /* what the power-off request returns */
static void (*mock_power_off_hook)(void); /* runs in the power-off request */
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
static inline int psb_msvdx_power(struct drm_device *dev, bool on)
{
    (void)dev;
    if (on) {
        mock_power_ons++;
    } else {
        mock_power_offs++;
        if (mock_power_off_hook)
            mock_power_off_hook();
    }
    return on ? mock_power_on_ret : mock_power_off_ret;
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
/* The display gate, shut while mock_display_off, and the runtime power behind
 * it: who holds them. */
static bool mock_display_off;
static int mock_display_users, mock_power_users;
static unsigned mock_display_gets;
static inline int gma_display_get(struct drm_device *dev)
{
    (void)dev;
    if (mock_display_off)
        return -EBUSY;
    mock_display_users++;
    mock_display_gets++;
    return 0;
}
static inline void gma_display_put(struct drm_device *dev)
{
    (void)dev;
    mock_display_users--;
}
static inline bool gma_power_begin(struct drm_device *dev, bool force)
{
    (void)dev;
    (void)force;
    mock_power_users++;
    return true;
}
static inline void gma_power_end(struct drm_device *dev)
{
    (void)dev;
    mock_power_users--;
}
/* gma500's psb_reg.h and psb_drv.h values. The PUnit's display island word (a
 * bit set: off) and the display controller's clock-gating register, which
 * answers only a holder of the display's power; the others read 0. */
#define PSB_PM_SSS 0x30
#define PSB_APM_STS 0x04
#define PSB_PWRGT_DISPLAY_MASK 0xcU
#define PSB_PWRGT_VID_DEC_MASK 0xcU
#define PSB_MSVDX_CLOCKGATING 0x2064
#define MRST_PERF_MODE 0
static u32 mock_pm_sss, mock_vdc_clockgating;
static inline u32 inl(unsigned long port)
{
    return port == mock_dev_priv.ospm_base + PSB_PM_SSS ? mock_pm_sss : 0;
}
static inline u32 *mock_vdc_reg(u32 reg)
{
    static u32 other;

    if (mock_dev_priv.ops == &mock_oaktrail_ops &&
        (!mock_power_users || (mock_pm_sss & PSB_PWRGT_DISPLAY_MASK)))
        abort(); /* the read would hang the bus */
    other = 0;
    return reg == PSB_MSVDX_CLOCKGATING ? &mock_vdc_clockgating : &other;
}
#define PSB_RVDC32(reg) ((void)dev_priv, *mock_vdc_reg(reg))
#define PSB_WVDC32(value, reg) ((void)dev_priv, (void)(*mock_vdc_reg(reg) = (value)))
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

/* The scheduler (sched_mocks.h): the suite drives run_job, timedout_job and free_job itself. Its
 * timeout work runs only as mock_tdr_inflight (a timeout already running, which a synchronous
 * cancel waits for). */
#include "../engine-mocks/sched_mocks.h"
#if MOCK_SCHED_WQ
static struct workqueue_struct *alloc_ordered_workqueue(const char *fmt, unsigned flags, ...)
{
    struct workqueue_struct *wq = calloc(1, sizeof(*wq));

    (void)fmt;
    if (wq)
        wq->flags = flags;
    return wq;
}
static void destroy_workqueue(struct workqueue_struct *wq)
{
    if (wq->scheds)
        abort(); /* a scheduler that submits here would use the freed queue */
    free(wq);
}
/* The scheduler's items only: they run at once. */
static bool queue_work(struct workqueue_struct *wq, struct work_struct *w)
{
    (void)wq;
    if (w->disabled)
        return false;
    w->func(w);
    return true;
}
#endif
enum drm_sched_priority { DRM_SCHED_PRIORITY_NORMAL = 1 };
/* The job whose scheduler callback (drm_sched_job_done_cb) a case attached
 * to its hardware fence: signalling that fence, once, signals the job's
 * finished fence. */
static struct drm_sched_job *mock_cb_job;
/* One look of the scheduler, where a case sets mock_sched_looks, at each wake: it frees the first
 * pending job once that has finished, else takes the queued job, which drm_sched_job_begin lists
 * before run_job. The real one looks again after each of those steps; a case that needs no further
 * wake after a step stands for the order where that second look came before the change it checks.
 * No timer: a case runs the timeout itself. */
static struct drm_gpu_scheduler *mock_sched_looks;
static struct drm_sched_job *mock_sched_queued;
static void mock_sched_wake(struct drm_gpu_scheduler *s)
{
    struct drm_sched_job *job;

    if (s != mock_sched_looks || mock_sched_parked(s))
        return;
    if (!list_empty(&s->pending_list)) {
        job = list_first_entry(&s->pending_list, struct drm_sched_job, list);
        if (job->s_fence->finished.signaled) {
            list_del_init(&job->list);
            s->ops->free_job(job);
            return;
        }
    }
    if (!mock_sched_queued || (u32)atomic_read(mock_sched_running(s)) >= mock_sched_bound(s))
        return;
    atomic_inc(mock_sched_running(s));
    list_add_tail(&mock_sched_queued->list, &s->pending_list);
    mock_sched_queued = NULL;
}
static void mock_sched_done_cb(struct dma_fence *f)
{
    struct drm_sched_job *job = mock_cb_job;

    if (!job || job->parent != f)
        return;
    mock_cb_job = NULL;
    atomic_dec(mock_sched_running(job->sched));
    dma_fence_signal(&job->s_fence->finished);
    mock_sched_wake(job->sched);
}
static unsigned mock_sched_parks;
static void mock_sched_parking(void)
{
    if (mock_raw_depth)
        abort(); /* never waits under irq_lock */
    mock_sched_parks++;
}
static unsigned mock_sched_cleanups;
static inline int drm_sched_init(struct drm_gpu_scheduler *s,
                                 const struct drm_sched_init_args *args)
{
    mock_sched_setup(s, args);
    spin_lock_init(&s->job_list_lock);
    return 0;
}
static inline void drm_sched_fini(struct drm_gpu_scheduler *s)
{
    if (!list_empty(&s->pending_list))
        abort(); /* it frees no job */
    mock_sched_end(s);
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
    mock_sched_timedout(s, job);
}
static void mock_tdr_cancel_sync(struct delayed_work *w)
{
    if (mock_tdr_inflight && w == &mock_tdr_inflight->work_tdr)
        mock_tdr_run();
}
/* A submit's calls from the scheduler's job to the last BO's dependencies: the
 * Nth from now fails (0: none). */
static unsigned mock_step_fail_in;
static int mock_step(void)
{
    return mock_step_fail_in && !--mock_step_fail_in ? -EINTR : 0;
}
/* A job's finished fence: allocated by its init, live from its arm on, gone
 * with its last reference. */
static unsigned mock_finished_live;
static void mock_finished_free(struct dma_fence *f)
{
    mock_finished_live--;
    free(container_of(f, struct drm_sched_fence, finished));
}
static const struct dma_fence_ops mock_finished_ops = {.release = mock_finished_free};
static int mock_sched_job_init(struct drm_sched_job *job, struct drm_sched_entity *e)
{
    int ret = mock_step();

    if (ret)
        return ret;
    job->sched = e->sched;
    job->entity = e;
    job->s_fence = calloc(1, sizeof(*job->s_fence));
    if (!job->s_fence)
        abort();
    mock_finished_live++;
    return 0;
}
static inline void drm_sched_job_arm(struct drm_sched_job *job)
{
    dma_fence_init(&job->s_fence->finished, &mock_finished_ops, NULL, 0, 0);
}
static inline void drm_sched_job_cleanup(struct drm_sched_job *job)
{
    struct dma_fence *finished = &job->s_fence->finished;

    dma_fence_put(job->dependencies.dep);
    dma_fence_put(job->dependencies.second);
    job->dependencies = (struct xarray){0};
    if (finished->refs)
        dma_fence_put(finished);
    else
        mock_finished_free(finished); /* never armed */
    job->s_fence = NULL;
    mock_sched_cleanups++;
}
static inline int drm_sched_entity_init(struct drm_sched_entity *e, enum drm_sched_priority p,
                                        struct drm_gpu_scheduler **list, unsigned n, void *guilty)
{
    (void)p, (void)n, (void)guilty;
    e->sched = list[0];
    e->fence_context = dma_fence_context_alloc(2);
    return 0;
}
static inline void drm_sched_entity_destroy(struct drm_sched_entity *e)
{
    (void)e;
}
/* The last job pushed; a case runs and frees it. */
static struct drm_sched_job *mock_sched_pushed;
static inline void drm_sched_entity_push_job(struct drm_sched_job *job)
{
    mock_sched_pushed = job;
}
/* Takes the fence's reference, on failure too. */
static inline int drm_sched_job_add_dependency(struct drm_sched_job *job, struct dma_fence *f)
{
    struct xarray *deps = &job->dependencies;
    int ret = mock_step();

    if (ret) {
        dma_fence_put(f);
        return ret;
    }
    if (deps->second)
        abort(); /* room for two */
    *(deps->dep ? &deps->second : &deps->dep) = f;
    return 0;
}

/* Reservations: whose lock is held (the slots and the dependencies are taken
 * under it), the slots reserved, the last fence added (its job's
 * reference) with its usage, and one held before. */
enum dma_resv_usage { DMA_RESV_USAGE_WRITE, DMA_RESV_USAGE_READ };
struct dma_resv {
    bool locked;
    unsigned slots;
    const struct dma_fence *fence;
    enum dma_resv_usage usage;
    struct dma_fence *held; /* the suite's: one left before the job's */
    enum dma_resv_usage held_usage;
};
struct ww_acquire_ctx {
    int unused;
};
struct drm_gem_object {
    struct dma_resv *resv, _resv;
    int refs;        /* the suite's: one per job holding it */
    const u8 *bytes; /* the suite's: what a read returns (NULL: it fails) */
};
static unsigned mock_resv_locked;
static inline int drm_gem_lock_reservations(struct drm_gem_object **objs, int count,
                                            struct ww_acquire_ctx *ctx)
{
    int i, ret = mock_step();

    (void)ctx;
    for (i = 0; !ret && i < count; i++) {
        if (objs[i]->resv->locked)
            abort(); /* an object listed twice */
        objs[i]->resv->locked = true;
        mock_resv_locked++;
    }
    return ret;
}
static inline void drm_gem_unlock_reservations(struct drm_gem_object **objs, int count,
                                               struct ww_acquire_ctx *ctx)
{
    (void)ctx;
    while (count--) {
        if (!objs[count]->resv->locked)
            abort();
        objs[count]->resv->locked = false;
        objs[count]->resv->slots = 0;
        mock_resv_locked--;
    }
}
static inline int dma_resv_reserve_fences(struct dma_resv *r, unsigned n)
{
    int ret = mock_step();

    if (!r->locked)
        abort();
    if (!ret)
        r->slots += n;
    return ret;
}
static inline void dma_resv_add_fence(struct dma_resv *r, struct dma_fence *f,
                                      enum dma_resv_usage u)
{
    if (!r->locked || !r->slots--)
        abort();
    r->fence = f;
    r->usage = u;
}
/* 6.1's rule: a read waits for the WRITE fences, a write for every fence. */
static inline enum dma_resv_usage dma_resv_usage_rw(bool write)
{
    return write ? DMA_RESV_USAGE_READ : DMA_RESV_USAGE_WRITE;
}
struct dma_resv_iter {
    int unused;
};
static inline struct dma_fence *mock_resv_held(const struct dma_resv *r, enum dma_resv_usage usage)
{
    if (!r->locked)
        abort();
    return r->held && r->held_usage <= usage ? r->held : NULL;
}
#define dma_resv_for_each_fence(cursor, resv, usage, fence)                                        \
    for ((void)(cursor), (fence) = mock_resv_held(resv, usage); (fence) != NULL; (fence) = NULL)

/* Syncobjs 1 and 2. */
struct drm_syncobj {
    struct dma_fence *fence;
    int refs;
};
static struct drm_syncobj mock_syncobjs[2];
static inline struct drm_syncobj *drm_syncobj_find(struct drm_file *file, u32 handle)
{
    (void)file;
    if (!handle || handle > ARRAY_SIZE(mock_syncobjs))
        return NULL;
    mock_syncobjs[handle - 1].refs++;
    return &mock_syncobjs[handle - 1];
}
static inline void drm_syncobj_put(struct drm_syncobj *s)
{
    s->refs--;
}
static inline int drm_syncobj_find_fence(struct drm_file *file, u32 handle, u64 point, u64 flags,
                                         struct dma_fence **fence)
{
    struct drm_syncobj *s = drm_syncobj_find(file, handle);

    (void)point, (void)flags;
    if (!s)
        return -ENOENT;
    *fence = dma_fence_get(s->fence);
    drm_syncobj_put(s);
    return *fence ? 0 : -EINVAL;
}
static inline void drm_syncobj_replace_fence(struct drm_syncobj *s, struct dma_fence *f)
{
    dma_fence_get(f);
    dma_fence_put(s->fence);
    s->fence = f;
}

/* debugfs and seq_file: the one file created, whose open names the show that
 * prints into the seq_file's buffer. */
struct seq_file {
    void *private;
    size_t len;
    char buf[2048];
};
struct inode {
    void *i_private;
};
struct file {
    int (*show)(struct seq_file *m, void *unused);
};
struct file_operations {
    int (*open)(struct inode *inode, struct file *file);
};
static inline void seq_printf(struct seq_file *m, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    m->len += (size_t)vsnprintf(m->buf + m->len, sizeof(m->buf) - m->len, fmt, ap);
    va_end(ap);
    if (m->len >= sizeof(m->buf))
        abort();
}
#define seq_puts(m, s) seq_printf((m), "%s", (s))
#define DEFINE_SHOW_ATTRIBUTE(name)                                                                \
    static int name##_open(struct inode *inode, struct file *file)                                 \
    {                                                                                              \
        (void)inode;                                                                               \
        file->show = name##_show;                                                                  \
        return 0;                                                                                  \
    }                                                                                              \
    static const struct file_operations name##_fops = {.open = name##_open}
static const char *mock_debugfs_name;
static const struct file_operations *mock_debugfs_fops;
static inline struct dentry *debugfs_create_file(const char *name, unsigned mode,
                                                 struct dentry *parent, void *data,
                                                 const struct file_operations *fops)
{
    (void)mode, (void)parent, (void)data;
    mock_debugfs_name = name;
    mock_debugfs_fops = fops;
    return NULL;
}

#endif
