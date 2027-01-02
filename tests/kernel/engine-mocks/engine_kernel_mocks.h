// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU stand-ins for the `engine` host suite (test_poulsback_engine.c), over
 * the GEM suite's (module reference, RCU, lists, kmap) and the vm suite's
 * (pages, locks, references): the SGX's MMIO as calls into the suite's
 * register model, a fake clock that every wait and delay advances, the DRM
 * scheduler with its run/timeout/free calls driven by the suite, dma-fences
 * with their ops, work items the suite runs, kthread parking, the CPU
 * latency request, debugfs and a seq_file that prints into a buffer, gma500's
 * private (psb_drv.h), and the SGX source epoch and IRQ route the engine
 * binds. Nothing sleeps; nothing models more device than the suite asks. */
#ifndef ENGINE_KERNEL_MOCKS_H
#define ENGINE_KERNEL_MOCKS_H

struct dma_fence;
struct dma_fence_cb {
    struct dma_fence_cb *next;
    void (*fn)(struct dma_fence *, struct dma_fence_cb *);
};

/* The real engine defines poulsback_engine_vm_unmapped, and the engine's
 * device, seq_file and printing replace the GEM suite's: theirs take other
 * names. */
#define poulsback_engine_vm_unmapped vm_mocks_engine_vm_unmapped
#define drm_device gem_mocks_drm_device
#define poulsback_prime_import gem_mocks_prime_import
#define seq_file gem_mocks_seq_file
#define seq_printf gem_mocks_seq_printf
#include <linux/version.h>
#include "gem_kernel_mocks.h"
#undef poulsback_engine_vm_unmapped
#undef drm_device
#undef poulsback_prime_import
#undef seq_file
#undef seq_printf
#undef seq_puts

/* The suite links no BO code, but DRM's fd_to_handle (gem_kernel_mocks.h)
 * names the import hook, and an -O0 build (make coverage) keeps it. */
struct drm_gem_object *gem_mocks_prime_import(struct gem_mocks_drm_device *dev, struct dma_buf *buf)
{
    (void)dev;
    (void)buf;
    return ERR_PTR(-EOPNOTSUPP);
}

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>

typedef uint8_t u8;
typedef long long s64;
typedef int64_t ktime_t;

#define __iomem
#define noinline __attribute__((noinline))
#define typeof __typeof__
#define static_assert(expr) _Static_assert(expr, #expr)
#define min(a, b)                                                                                  \
    __extension__({                                                                                \
        __typeof__(a) a_ = (a);                                                                    \
        __typeof__(b) b_ = (b);                                                                    \
        a_ < b_ ? a_ : b_;                                                                         \
    })
#define min3(a, b, c)                                                                              \
    __extension__({                                                                                \
        __typeof__(a) x3_ = (a);                                                                   \
        __typeof__(b) y3_ = (b);                                                                   \
        __typeof__(c) z3_ = (c);                                                                   \
        x3_ < y3_ ? (x3_ < z3_ ? x3_ : z3_) : (y3_ < z3_ ? y3_ : z3_);                             \
    })
#define NSEC_PER_MSEC 1000000ULL
#define NSEC_PER_USEC 1000ULL
#define mb() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define wmb() mb()
#define rmb() mb()
/* A wait queue counts its wake-ups (in place of the GEM suite's common count). */
typedef struct {
    unsigned wakes;
} wait_queue_head_t;
#define init_waitqueue_head(wq) ((void)((wq)->wakes = 0))
#undef wake_up_all
#define wake_up_all(wq) ((void)(wq)->wakes++)
/* A wait with a timeout: one condition check. A suite may run mock_wait_hook once just
 * before it (an interrupt on another CPU while the waiter sleeps); a false condition is
 * a timeout, counted. */
static void (*mock_wait_hook)(void);
static unsigned mock_wait_timeouts;
static void mock_wait_hook_run(void)
{
    void (*hook)(void) = mock_wait_hook;
    mock_wait_hook = NULL;
    if (hook)
        hook();
}
#define wait_event_timeout(wq, cond, timeout)                                                      \
    ((void)(wq), (void)(timeout), mock_wait_hook_run(), (cond) ? 1L : (mock_wait_timeouts++, 0L))
/* A wait the kernel would block in (an unbounded wait whose condition stays false or whose queue
 * nobody wakes, a flush of a queue whose item runs): the suite's caller, which set
 * mock_block_jmp, gets control back there, as when that thread sleeps. Without one nothing would
 * ever end the wait. */
static jmp_buf *mock_block_jmp;
static unsigned mock_blocks;
static void mock_block(void)
{
    jmp_buf *jmp = mock_block_jmp;
    mock_blocks++;
    mock_block_jmp = NULL;
    if (jmp)
        longjmp(*jmp, 1);
    fprintf(stderr, "engine: a wait or a flush that nothing ends\n");
    abort();
}
/* An unbounded wait. With its condition false it sleeps: mock_wait_hook, then the work another CPU
 * runs meanwhile (system_dfl_wq). Only a wake-up of its queue makes it look again. */
#define wait_event(wq, cond)                                                                       \
    do {                                                                                           \
        const unsigned wakes_ = (wq).wakes;                                                        \
        if (cond)                                                                                  \
            break;                                                                                 \
        mock_wait_hook_run();                                                                      \
        engine_run_work(system_dfl_wq);                                                            \
        if ((wq).wakes == wakes_ || !(cond))                                                       \
            mock_block();                                                                          \
    } while (0)
#define __user
#define copy_from_user(to, from, n) (memcpy((to), (from), (n)), 0UL)
#define clear_page(p) memset((p), 0, PAGE_SIZE)
#define div_u64(n, d) ((u64)(n) / (u64)(d))
#define ktime_to_ns(t) ((u64)(t))

/* Logs are counted, not printed. */
static unsigned engine_pr_errs, engine_drm_infos, engine_drm_warns;
static void engine_note(unsigned *count, const char *fmt, ...)
{
    (void)fmt;
    (*count)++;
}
#define pr_err(...) engine_note(&engine_pr_errs, __VA_ARGS__)
#define drm_info(dev, ...) ((void)(dev), engine_note(&engine_drm_infos, __VA_ARGS__))
#define drm_warn(dev, ...) ((void)(dev), engine_note(&engine_drm_warns, __VA_ARGS__))
#define KERN_ERR ""
#define DUMP_PREFIX_OFFSET 0
#define print_hex_dump(...) ((void)0)
static int scnprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n < 0 ? 0 : (size_t)n >= size ? (int)size - 1 : n;
}

static bool test_bit(unsigned nr, const unsigned long *addr)
{
    return (*addr >> nr) & 1UL;
}

/* The clock: every read moves it 1 us, every delay by its length. */
static u64 engine_clock_ns;
static unsigned engine_sleeps;
static void (*engine_sleep_hook)(void);
static u64 ktime_get_ns(void)
{
    return engine_clock_ns += 1000;
}
static void udelay(unsigned long us)
{
    engine_clock_ns += (u64)us * 1000;
}
static unsigned engine_relaxes;
static void cpu_relax(void)
{
    engine_relaxes++;
}
static void usleep_range(unsigned long min_us, unsigned long max_us)
{
    (void)max_us;
    if (mock_in_irq)
        abort(); /* a sleep under the engine IRQ lock */
    engine_sleeps++;
    if (engine_sleep_hook)
        engine_sleep_hook();
    engine_clock_ns += (u64)min_us * 1000;
}
static void msleep(unsigned int ms)
{
    usleep_range(ms * 1000UL, ms * 1000UL);
}

/* MMIO: an offset from the register window, read from and written to the
 * suite's model (engine_model_read/engine_model_write). */
#define ENGINE_MMIO_BYTES 0x8000U
static char engine_mmio[ENGINE_MMIO_BYTES];
static u32 engine_model_read(u32 offset);
static void engine_model_write(u32 offset, u32 value);
static u32 engine_mmio_offset(const volatile void *addr)
{
    ptrdiff_t at = (const volatile char *)addr - engine_mmio;
    if (at < 0 || at >= (ptrdiff_t)ENGINE_MMIO_BYTES || (at & 3))
        abort();
    return (u32)at;
}
static u32 readl(const volatile void *addr)
{
    return engine_model_read(engine_mmio_offset(addr));
}
static void writel(u32 value, volatile void *addr)
{
    engine_model_write(engine_mmio_offset(addr), value);
}

/* The DRM device and gma500's private around it (psb_drv.h). */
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
    struct drm_minor *primary;
    struct device *dev;
};
struct poulsback_gpu;
struct psb_ops {
    const struct poulsback_gpu *gpu;
};
struct drm_psb_private {
    struct drm_device dev;
    const struct psb_ops *ops;
    void __iomem *sgx_reg;
    struct {
        u32 gatt_pages;
        u64 stolen_size;
    } gtt;
    u32 bif_reset_fault_clears;
};
#define to_drm_psb_private(d) container_of(d, struct drm_psb_private, dev)

/* seq_file into a buffer; debugfs records the one file it is asked for. */
struct seq_file {
    char buf[32768];
    size_t len;
    void *private;
};
static void seq_printf(struct seq_file *m, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(m->buf + m->len, sizeof(m->buf) - m->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(m->buf) - m->len)
        abort();
    m->len += (size_t)n;
}
#define seq_puts(m, s) seq_printf((m), "%s", (s))
struct inode {
    void *i_private;
};
typedef long long loff_t;
typedef long ssize_t;
struct file_operations {
    void *owner;
    int (*open)(struct inode *inode, struct file *file);
    ssize_t (*read)(struct file *file, char __user *buf, size_t len, loff_t *ppos);
    ssize_t (*write)(struct file *file, const char __user *buf, size_t len, loff_t *ppos);
    loff_t (*llseek)(struct file *file, loff_t off, int whence);
    int (*release)(struct inode *inode, struct file *file);
};
static ssize_t seq_read(struct file *f, char __user *b, size_t n, loff_t *p)
{
    (void)f, (void)b, (void)n, (void)p;
    return 0;
}
static loff_t seq_lseek(struct file *f, loff_t o, int w)
{
    (void)f, (void)o, (void)w;
    return 0;
}
static int single_release(struct inode *i, struct file *f)
{
    (void)i, (void)f;
    return 0;
}
/* single_open: the file's seq_file prints into a buffer through `show`. */
static struct seq_file engine_seq;
static int (*engine_seq_show)(struct seq_file *m, void *unused);
static int single_open(struct file *file, int (*show)(struct seq_file *, void *), void *data)
{
    memset(&engine_seq, 0, sizeof(engine_seq));
    engine_seq.private = data;
    engine_seq_show = show;
    file->private_data = &engine_seq;
    return 0;
}
/* As linux/seq_file.h: name_open hands name_show and the inode's data to single_open. */
#define DEFINE_SHOW_ATTRIBUTE(name)                                                                \
    static int name##_open(struct inode *inode, struct file *file)                                 \
    {                                                                                              \
        return single_open(file, name##_show, inode->i_private);                                   \
    }                                                                                              \
    static const struct file_operations name##_fops = {.open = name##_open}
static const struct file_operations *engine_debugfs_fops;
static void *engine_debugfs_data;
static const struct file_operations *mk_debugfs_fops;
static void *mk_debugfs_data;
static struct dentry *debugfs_create_file(const char *name, unsigned mode, struct dentry *parent,
                                          void *data, const struct file_operations *fops)
{
    (void)mode, (void)parent;
    if (name && !strcmp(name, "poulsback_mk")) {
        mk_debugfs_fops = fops;
        mk_debugfs_data = data;
    } else {
        engine_debugfs_fops = fops;
        engine_debugfs_data = data;
    }
    return NULL;
}

/* Module parameters: plain variables the suite sets. */
#define module_param(name, type, perm) extern int engine_mock_param_##name
#define MODULE_PARM_DESC(name, desc) extern int engine_mock_desc_##name

/* The SGX's idle power-down (poulsback_engine_power.c): the suite's hook plays
 * the island and the probe state; whether the chip cuts an island. */
static int (*engine_sgx_power_hook)(bool on);
static bool engine_sgx_island;
static int psb_sgx_power(struct drm_device *dev, bool on)
{
    (void)dev;
    return engine_sgx_power_hook ? engine_sgx_power_hook(on) : -EOPNOTSUPP;
}
/* The wake path's restore (psb_sgx_power's on half): the suite's hook plays it. */
static int psb_sgx_restore(struct drm_device *dev)
{
    return psb_sgx_power(dev, true);
}
static bool psb_sgx_has_island(struct drm_device *dev)
{
    (void)dev;
    return engine_sgx_island;
}
/* psb_sgx_island: the island alone, counted per direction; the hook may fail it. */
static unsigned engine_island_ons, engine_island_offs;
static int engine_island_error;
static int psb_sgx_island(struct drm_device *dev, bool on)
{
    (void)dev;
    if (engine_island_error)
        return engine_island_error;
    if (on)
        engine_island_ons++;
    else
        engine_island_offs++;
    return 0;
}

/* CPU hotplug: one dynamic state the suite drives by hand (its callbacks run
 * as the hotplug core would run them); the system sleep target and whether
 * tasks are frozen are plain variables. */
#define NR_CPUS 8
#define nr_cpu_ids NR_CPUS
#define BITS_PER_LONG_MOCK (8 * sizeof(unsigned long))
#define DECLARE_BITMAP(name, bits)                                                                 \
    unsigned long name[((bits) + BITS_PER_LONG_MOCK - 1) / BITS_PER_LONG_MOCK]
static inline void set_bit(unsigned nr, unsigned long *map)
{
    map[nr / BITS_PER_LONG_MOCK] |= 1UL << (nr % BITS_PER_LONG_MOCK);
}
static inline bool test_and_clear_bit(unsigned nr, unsigned long *map)
{
    unsigned long bit = 1UL << (nr % BITS_PER_LONG_MOCK);
    bool was = map[nr / BITS_PER_LONG_MOCK] & bit;
    map[nr / BITS_PER_LONG_MOCK] &= ~bit;
    return was;
}
static unsigned long engine_cpus_present[1] = {0x3}, engine_cpus_online[1] = {0x3};
#define cpu_present_mask engine_cpus_present
#define cpu_online_mask engine_cpus_online
#define cpumask_bits(mask) (mask)
static unsigned engine_cpus_locks;
static inline void cpus_read_lock(void)
{
    engine_cpus_locks++;
}
static inline void cpus_read_unlock(void)
{
    engine_cpus_locks--;
}
static inline void bitmap_andnot(unsigned long *dst, const unsigned long *a, const unsigned long *b,
                                 unsigned bits)
{
    for (unsigned i = 0; i < (bits + BITS_PER_LONG_MOCK - 1) / BITS_PER_LONG_MOCK; i++)
        dst[i] = a[i] & ~b[i];
}
static inline void bitmap_zero(unsigned long *map, unsigned bits)
{
    for (unsigned i = 0; i < (bits + BITS_PER_LONG_MOCK - 1) / BITS_PER_LONG_MOCK; i++)
        map[i] = 0;
}
static inline bool bitmap_empty(const unsigned long *map, unsigned bits)
{
    for (unsigned i = 0; i < (bits + BITS_PER_LONG_MOCK - 1) / BITS_PER_LONG_MOCK; i++)
        if (map[i])
            return false;
    return true;
}
enum { CPUHP_AP_ONLINE_DYN = 100 };
typedef int suspend_state_t;
enum { PM_SUSPEND_ON = 0, PM_SUSPEND_TO_IDLE = 1, PM_SUSPEND_MEM = 3 };
static suspend_state_t pm_suspend_target_state;
static bool cpuhp_tasks_frozen;
static int (*engine_hp_startup)(unsigned int cpu), (*engine_hp_teardown)(unsigned int cpu);
static int engine_hp_setup_error, engine_hp_states;
static int cpuhp_setup_state_nocalls_cpuslocked(int state, const char *name,
                                                int (*startup)(unsigned int),
                                                int (*teardown)(unsigned int))
{
    if (!engine_cpus_locks)
        return -EDEADLK; /* the suite catches a registration outside the hotplug lock */
    (void)state;
    (void)name;
    if (engine_hp_setup_error)
        return engine_hp_setup_error;
    engine_hp_startup = startup;
    engine_hp_teardown = teardown;
    engine_hp_states++;
    return CPUHP_AP_ONLINE_DYN + 1;
}
static void cpuhp_remove_state_nocalls(int state)
{
    (void)state;
    engine_hp_startup = engine_hp_teardown = NULL;
    engine_hp_states--;
}

/* The module reference the hardware fences and a wedge hold. */
static void __module_get(struct module *m)
{
    m->refs++;
}
static void rcu_barrier(void)
{
    gem_rcu_grace();
}
#define spin_lock_init(l) ((void)(l))

/* dma-fences: a reference count, the ops' release at the last put, the
 * signal (with its timestamp) and the error. */
#define DMA_FENCE_FLAG_SIGNALED_BIT 0
#define DMA_FENCE_FLAG_TIMESTAMP_BIT 1
struct dma_fence;
struct dma_fence_ops {
    const char *(*get_driver_name)(struct dma_fence *fence);
    const char *(*get_timeline_name)(struct dma_fence *fence);
    void (*release)(struct dma_fence *fence);
};
struct dma_fence {
    const struct dma_fence_ops *ops;
    spinlock_t *lock;
    u64 context, seqno;
    unsigned long flags;
    int error;
    ktime_t timestamp;
    struct kref refcount;
    struct rcu_head rcu;
    struct dma_fence_cb *cbs;
};
static unsigned engine_fence_signals, engine_fence_resignals;
static u64 engine_fence_contexts = 1;
static u64 dma_fence_context_alloc(unsigned n)
{
    u64 first = engine_fence_contexts;
    engine_fence_contexts += n;
    return first;
}
static void dma_fence_init(struct dma_fence *f, const struct dma_fence_ops *ops, spinlock_t *lock,
                           u64 context, u64 seqno)
{
    f->ops = ops;
    f->lock = lock;
    f->context = context;
    f->seqno = seqno;
    f->flags = 0;
    f->error = 0;
    f->cbs = NULL;
    kref_init(&f->refcount);
}
/* After each signal: a suite's stand-in for what another CPU may do once the
 * fence signalled (the scheduler's cleanup freeing the job). */
static void (*mock_fence_signal_hook)(struct dma_fence *f);
static bool dma_fence_is_signaled(struct dma_fence *f)
{
    return test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &f->flags);
}
static int dma_fence_signal(struct dma_fence *f)
{
    if (dma_fence_is_signaled(f)) {
        engine_fence_resignals++;
        return -EINVAL;
    }
    f->timestamp = (ktime_t)ktime_get_ns();
    f->flags |= 1UL << DMA_FENCE_FLAG_SIGNALED_BIT | 1UL << DMA_FENCE_FLAG_TIMESTAMP_BIT;
    engine_fence_signals++;
    /* Callbacks in the order added, under the fence's lock as in the core. */
    while (f->cbs) {
        struct dma_fence_cb *cb = f->cbs;
        f->cbs = cb->next;
        cb->fn(f, cb);
    }
    if (mock_fence_signal_hook)
        mock_fence_signal_hook(f);
    return 0;
}
#define dma_fence_signal_locked(f) dma_fence_signal(f)
/* -ENOENT once signalled; else FN runs at the signal. */
static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
                                  void (*fn)(struct dma_fence *, struct dma_fence_cb *))
{
    struct dma_fence_cb **tail = &f->cbs;
    if (dma_fence_is_signaled(f))
        return -ENOENT;
    while (*tail)
        tail = &(*tail)->next;
    cb->next = NULL;
    cb->fn = fn;
    *tail = cb;
    return 0;
}
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
/* NULL once the last reference went (its release runs). */
static struct dma_fence *dma_fence_get_rcu(struct dma_fence *f)
{
    if (!f->refcount.refcount)
        return NULL;
    f->refcount.refcount++;
    return f;
}
static void dma_fence_set_error(struct dma_fence *f, int error)
{
    (void)WARN_ON(dma_fence_is_signaled(f));
    f->error = error;
}
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
    if (f)
        kref_get(&f->refcount);
    return f;
}
static void engine_fence_last_put(struct kref *ref)
{
    struct dma_fence *f = container_of(ref, struct dma_fence, refcount);
    if (!f->ops->release)
        abort();
    f->ops->release(f);
}
static void dma_fence_put(struct dma_fence *f)
{
    if (f)
        kref_put(&f->refcount, engine_fence_last_put);
}

/* Work items: one FIFO of queued items that the suite runs; delayed work
 * waits armed until the suite fires it. */
struct work_struct {
    void (*func)(struct work_struct *work);
    struct workqueue_struct *wq;
    struct work_struct *next;
    bool pending;
    unsigned disabled;
};
struct delayed_work {
    struct work_struct work;
    unsigned long delay;
    bool armed;
};
#define INIT_WORK(w, f) ((w)->func = (f), (w)->pending = false, (w)->next = NULL, (w)->disabled = 0)
#define INIT_DELAYED_WORK(d, f) (INIT_WORK(&(d)->work, f), (d)->armed = false)
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
#include "sched_mocks.h"
static struct workqueue_struct engine_system_wq = {.name = "system"};
#define system_percpu_wq (&engine_system_wq)
static struct workqueue_struct engine_system_unbound_wq = {.name = "system_unbound"};
#define system_dfl_wq (&engine_system_unbound_wq)
static struct work_struct *engine_work_head;
/* The items running now, outermost first (a flush of their queue would block). */
static struct work_struct *mock_work_running[16];
static unsigned mock_work_depth;
static void mock_work_call(struct work_struct *w)
{
    if (mock_work_depth == 16)
        abort();
    mock_work_running[mock_work_depth++] = w;
    w->func(w);
    mock_work_depth--;
}
static unsigned engine_wqs_live, engine_works_run;
/* Each asks the scheduler to run free_job again. */
static unsigned engine_sched_wakes;
static bool engine_wq_fail;
#define alloc_ordered_workqueue(...) engine_alloc_wq(__VA_ARGS__)
static struct workqueue_struct *engine_alloc_wq(const char *name, unsigned flags, ...)
{
    struct workqueue_struct *wq = engine_wq_fail ? NULL : calloc(1, sizeof(*wq));
    if (wq) {
        wq->name = name;
        wq->flags = flags;
        engine_wqs_live++;
    }
    return wq;
}
static bool queue_work(struct workqueue_struct *wq, struct work_struct *w)
{
    struct work_struct **tail = &engine_work_head;
    if (w->pending || w->disabled)
        return false;
#if MOCK_SCHED_WQ
    /* the suite frees the jobs itself: only a wake */
    if (w->func == mock_sched_free_work) {
        w->func(w);
        return true;
    }
#endif
    while (*tail)
        tail = &(*tail)->next;
    w->pending = true;
    w->wq = wq;
    w->next = NULL;
    *tail = w;
    return true;
}
static bool engine_unqueue(struct work_struct *w)
{
    for (struct work_struct **at = &engine_work_head; *at; at = &(*at)->next)
        if (*at == w) {
            *at = w->next;
            w->pending = false;
            return true;
        }
    return false;
}
static unsigned engine_queued(const struct workqueue_struct *wq)
{
    unsigned n = 0;
    for (const struct work_struct *w = engine_work_head; w; w = w->next)
        n += !wq || w->wq == wq;
    return n;
}
static bool cancel_work_sync(struct work_struct *w)
{
    if (mock_in_irq)
        abort();
    return engine_unqueue(w);
}
static bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *d,
                             unsigned long delay)
{
    bool was = d->armed;
    d->work.wq = wq;
    d->delay = delay;
    d->armed = true;
    return was;
}
static bool cancel_delayed_work(struct delayed_work *d)
{
    bool was = d->armed || engine_unqueue(&d->work);
    d->armed = false;
    return was;
}
/* The work of WAITED running on another CPU: a cancel that waits for it lets it end. */
static struct delayed_work *cancel_sync_waited;
static void (*cancel_sync_hook)(void);
static bool cancel_delayed_work_sync(struct delayed_work *d)
{
    if (cancel_sync_hook && d == cancel_sync_waited) {
        void (*hook)(void) = cancel_sync_hook;
        cancel_sync_hook = NULL;
        hook();
    }
    if (!d->work.func || mock_in_irq)
        abort();
    return cancel_delayed_work(d);
}
static void destroy_workqueue(struct workqueue_struct *wq)
{
    /* a queued item, or a scheduler that submits here, would use the freed queue */
    if (engine_queued(wq) || wq->scheds)
        abort();
    engine_wqs_live--;
    free(wq);
}
/* Runs the queued items of WQ (NULL: all) in order, those they queue too. */
static unsigned engine_run_work(const struct workqueue_struct *wq)
{
    unsigned ran = 0;
    for (;;) {
        struct work_struct *w = engine_work_head;
        while (w && wq && w->wq != wq)
            w = w->next;
        if (!w)
            return ran;
        engine_unqueue(w);
        mock_work_call(w);
        engine_works_run++;
        if (++ran > 10000)
            abort();
    }
}
static void flush_workqueue(struct workqueue_struct *wq)
{
    if (mock_in_irq)
        abort();
    for (unsigned i = 0; i < mock_work_depth; i++)
        if (mock_work_running[i]->wq == wq)
            mock_block();
    engine_run_work(wq);
}
/* A queued item runs now; a finished or idle one returns at once. */
static bool flush_work(struct work_struct *w)
{
    if (mock_in_irq)
        abort();
    if (!engine_unqueue(w))
        return false;
    mock_work_call(w);
    engine_works_run++;
    return true;
}

/* The timer of a delayed work expires. */
static bool engine_fire(struct delayed_work *d)
{
    if (!d->armed)
        return false;
    d->armed = false;
    d->work.func(&d->work);
    return true;
}

/* The CPU latency request. */
#define PM_QOS_DEFAULT_VALUE (-1)
struct pm_qos_request {
    s32 value;
    bool added;
    unsigned updates;
};
static unsigned engine_qos_live;
static void cpu_latency_qos_add_request(struct pm_qos_request *r, s32 value)
{
    engine_qos_live++;
    r->added = true;
    r->value = value;
}
static void cpu_latency_qos_update_request(struct pm_qos_request *r, s32 value)
{
    if (!r->added)
        abort();
    r->value = value;
    r->updates++;
}
static void cpu_latency_qos_remove_request(struct pm_qos_request *r)
{
    engine_qos_live -= r->added;
    r->added = false;
}

#define list_first_entry_or_null(head, type, member)                                               \
    (list_empty(head) ? NULL : container_of((head)->next, type, member))
static void list_del_init(struct list_head *n)
{
    list_del(n);
    INIT_LIST_HEAD(n);
}

/* The DRM scheduler: jobs pushed to an entity wait in its scheduler's queue;
 * engine_sched_run calls run_job up to the credits, engine_sched_done finishes
 * and frees the jobs whose hardware fence signalled (or whose run failed),
 * engine_sched_timeout takes the oldest pending job off the list for
 * timedout_job. The finished fence does not inherit the hardware fence's error
 * (6.1's rule: a later scheduler passes it on). sched_mocks.h has what the
 * kernel series differ in. */
#define xa_for_each(xa, idx, entry)                                                                \
    for ((idx) = 0, (entry) = (xa)->dep; (idx) == 0 && (entry) != NULL; (idx)++)
static unsigned engine_parks;
static void (*engine_park_hook)(void);
static void mock_sched_parking(void)
{
    if (mock_in_irq)
        abort();
    engine_parks++;
    if (engine_park_hook)
        engine_park_hook();
}
static void mock_sched_wake(struct drm_gpu_scheduler *s)
{
    (void)s;
    engine_sched_wakes++;
}
static unsigned engine_sched_fences_live, engine_sched_fail, engine_fini_left;
/* The suite times a job out through the ops, never through this work item. */
static void mock_sched_tdr_run(struct work_struct *work)
{
    (void)work;
    abort();
}
static int drm_sched_init(struct drm_gpu_scheduler *s, const struct drm_sched_init_args *args)
{
    if (engine_sched_fail && !--engine_sched_fail)
        return -ENOMEM;
    mock_sched_setup(s, args);
    s->timeout = args->timeout;
    s->name = args->name;
    INIT_LIST_HEAD(&s->queue);
    INIT_DELAYED_WORK(&s->work_tdr, mock_sched_tdr_run);
    s->ready = true;
    return 0;
}
static void drm_sched_fini(struct drm_gpu_scheduler *s)
{
    /* the module pins while a job lives: none is left */
    engine_fini_left += !list_empty(&s->queue) + !list_empty(&s->pending_list);
    mock_sched_end(s);
    s->ready = false;
}
/* Runs once in engine_start2d's first call, before the 2D job is the running
 * one: another scheduler thread in that window. */
static void (*resume_timeout_hook)(void);
static void drm_sched_resume_timeout(struct drm_gpu_scheduler *s, long remaining)
{
    void (*hook)(void) = resume_timeout_hook;
    resume_timeout_hook = NULL;
    if (hook)
        hook();
    s->resumed = remaining;
}
static void engine_sched_fence_release(struct dma_fence *f)
{
    engine_sched_fences_live--;
    free(container_of(f, struct drm_sched_fence, finished));
}
static const struct dma_fence_ops engine_sched_fence_ops = {.release = engine_sched_fence_release};
static int mock_sched_job_init(struct drm_sched_job *job, struct drm_sched_entity *entity)
{
    job->entity = entity;
    job->s_fence = calloc(1, sizeof(*job->s_fence));
    if (!job->s_fence)
        abort();
    dma_fence_init(&job->s_fence->finished, &engine_sched_fence_ops, NULL, 0, 0);
    engine_sched_fences_live++;
    return 0;
}
static void drm_sched_job_arm(struct drm_sched_job *job)
{
    job->sched = job->entity->sched;
}
static void drm_sched_entity_push_job(struct drm_sched_job *job)
{
#if MOCK_SCHED_WQ
    /* only the first job of an entity's queue wakes the scheduler */
    struct list_head *at = job->sched->queue.next;
    while (at != &job->sched->queue &&
           container_of(at, struct drm_sched_job, queued)->entity != job->entity)
        at = at->next;
    if (at == &job->sched->queue && !mock_sched_parked(job->sched))
        job->sched->asleep = false;
#endif
    list_add(&job->queued, job->sched->queue.prev);
}
static void drm_sched_job_cleanup(struct drm_sched_job *job)
{
    dma_fence_put(job->parent);
    job->parent = NULL;
    dma_fence_put(&job->s_fence->finished);
    job->s_fence = NULL;
}
static void engine_sched_finish(struct drm_sched_job *job)
{
    atomic_dec(mock_sched_running(job->sched));
    if (!dma_fence_is_signaled(&job->s_fence->finished))
        dma_fence_signal(&job->s_fence->finished);
}
/* run_job for queued jobs while credits remain. */
static unsigned engine_sched_run(struct drm_gpu_scheduler *s)
{
    unsigned ran = 0;
#if MOCK_SCHED_WQ
    if (s->asleep)
        return 0;
#endif
    while (!mock_sched_parked(s) && !list_empty(&s->queue) &&
           (unsigned)atomic_read(mock_sched_running(s)) < mock_sched_bound(s)) {
        struct drm_sched_job *job = container_of(s->queue.next, struct drm_sched_job, queued);
        struct dma_fence *fence;
        list_del(&job->queued);
        atomic_inc(mock_sched_running(s));
        list_add(&job->list, s->pending_list.prev);
#if MOCK_SCHED_WQ
        mod_delayed_work(system_percpu_wq, &s->work_tdr, s->timeout);
#endif
        fence = s->ops->run_job(job);
        ran++;
        if (IS_ERR(fence)) {
            dma_fence_set_error(&job->s_fence->finished, PTR_ERR(fence));
            engine_sched_finish(job);
        } else {
            job->parent = fence;
        }
    }
    return ran;
}
/* The done callbacks and free_job of every pending job whose run ended. */
static unsigned engine_sched_done(struct drm_gpu_scheduler *s)
{
    unsigned freed = 0;
    struct list_head *at = s->pending_list.next;
    while (at != &s->pending_list) {
        struct drm_sched_job *job = container_of(at, struct drm_sched_job, list);
        at = at->next;
        if (job->parent && !dma_fence_is_signaled(job->parent))
            continue;
        if (job->parent && !dma_fence_is_signaled(&job->s_fence->finished))
            engine_sched_finish(job);
        list_del(&job->list);
        s->ops->free_job(job);
        freed++;
    }
    return freed;
}
/* The oldest pending job's timeout. */
static struct drm_sched_job *engine_sched_timeout(struct drm_gpu_scheduler *s)
{
    struct drm_sched_job *job;
    if (list_empty(&s->pending_list))
        return NULL;
    job = container_of(s->pending_list.next, struct drm_sched_job, list);
    list_del(&job->list);
    mock_sched_timedout(s, job);
    return job;
}
/* drm_sched_entity_destroy of a file's context: its jobs that never ran
 * end with -ESRCH and are freed; those that ran stay with the engine. */
static unsigned engine_sched_kill(struct drm_sched_entity *entity)
{
    struct drm_gpu_scheduler *s = entity->sched;
    unsigned killed = 0;
    struct list_head *at = s->queue.next;
    while (at != &s->queue) {
        struct drm_sched_job *job = container_of(at, struct drm_sched_job, queued);
        at = at->next;
        if (job->entity != entity)
            continue;
        list_del(&job->queued);
        dma_fence_set_error(&job->s_fence->finished, -ESRCH);
        dma_fence_signal(&job->s_fence->finished);
        s->ops->free_job(job);
        killed++;
    }
    return killed;
}

/* The SGX source epoch's executor claim and the IRQ route (another file). */
static int engine_claim_error;
static unsigned engine_claims, engine_releases;
int poulsback_epoch_executor_claim(struct drm_device *dev)
{
    (void)dev;
    if (engine_claim_error)
        return engine_claim_error;
    engine_claims++;
    return 0;
}
void poulsback_epoch_executor_release(struct drm_device *dev)
{
    (void)dev;
    engine_releases++;
}
/* The engine IRQ lock: a spinlock with interrupts off, never nested; under
 * it nothing sleeps, allocates or frees (vm-mocks' mock_in_irq). */
static unsigned engine_irq_depth, engine_irq_locks;
static bool engine_irq_pending;
static u32 engine_irq_pending1, engine_irq_pending2;
static bool engine_interrupt(u32 status1, u32 status2);
/* A suite's interrupt on another CPU, run once just before the Nth next
 * acquisition (mock_irq_lock_hook_at counts down to it). */
static void (*mock_irq_lock_hook)(void);
static unsigned mock_irq_lock_hook_at;
unsigned long poulsback_engine_irq_lock(void)
{
    if (mock_irq_lock_hook && !engine_irq_depth && !--mock_irq_lock_hook_at) {
        void (*hook)(void) = mock_irq_lock_hook;
        mock_irq_lock_hook = NULL;
        hook();
    }
    if (engine_irq_depth++)
        abort();
    engine_irq_locks++;
    mock_in_irq = true;
    return 0;
}
void poulsback_engine_irq_unlock(unsigned long flags)
{
    (void)flags;
    if (!engine_irq_depth--)
        abort();
    mock_in_irq = false;
    while (!engine_irq_depth && engine_irq_pending) {
        u32 s1 = engine_irq_pending1, s2 = engine_irq_pending2;
        engine_irq_pending = false;
        engine_irq_pending1 = engine_irq_pending2 = 0;
        engine_interrupt(s1, s2);
    }
}
static struct drm_device *engine_irq_dev;
static void (*engine_irq_handler)(struct drm_device *dev, u32 status1, u32 status2);
int poulsback_engine_irq_bind_executor_locked(struct drm_device *dev,
                                              void (*handler)(struct drm_device *, u32, u32))
{
    if (!engine_irq_depth || engine_irq_dev)
        abort();
    engine_irq_dev = dev;
    engine_irq_handler = handler;
    return 0;
}
void poulsback_engine_irq_unbind_executor_locked(struct drm_device *dev)
{
    if (!engine_irq_depth)
        abort();
    if (engine_irq_dev == dev) {
        engine_irq_dev = NULL;
        engine_irq_handler = NULL;
    }
}
/* The SGX's interrupt, as the route delivers it: the bound handler under the
 * lock, with the statuses the dispatcher read. When raised while local IRQs
 * are masked (engine_irq_depth > 0), latch and deliver on unlock as x86 does. */
static bool engine_interrupt(u32 status1, u32 status2)
{
    unsigned long flags;
    bool routed;
    if (engine_irq_depth) {
        engine_irq_pending = true;
        engine_irq_pending1 |= status1;
        engine_irq_pending2 |= status2;
        return engine_irq_handler != NULL;
    }
    flags = poulsback_engine_irq_lock();
    routed = engine_irq_handler != NULL;
    if (routed)
        engine_irq_handler(engine_irq_dev, status1, status2);
    poulsback_engine_irq_unlock(flags);
    return routed;
}
#endif
