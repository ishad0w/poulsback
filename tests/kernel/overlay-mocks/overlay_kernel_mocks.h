// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `overlay` host suite's CPU stand-ins for the kernel and DRM calls of
 * poulsback_overlay.c and poulsback_island.c. The display registers are a model of the overlay's
 * OVADD/DOVSTA pair: an OVADD write starts a load that completes after
 * mock_load_reads more DOVSTA reads (never with mock_load_stuck), and the
 * completed load copies the register page into mock_loaded (what the engine
 * would hold). A load latches at a vblank of the pipe the engine is bound to
 * (the last loaded image's OCONFIG pipe bit) or, with that pipe stopped, of
 * the pipe its new image names (the park after the bound pipe stopped);
 * with neither running it never completes. Time is a counter that
 * usleep_range advances; locks are flags that refuse to be taken twice; the
 * suite's display entry marks the SGX source's admission, outside which no
 * register is accessed and inside which nothing sleeps; queued work is
 * recorded for the suite to run. Every name follows the kernel's. The errsite and SGX epoch headers are
 * the real ones (plain values outside Kbuild; the suite defines the snapshot). */
#ifndef OVERLAY_KERNEL_MOCKS_H
#define OVERLAY_KERNEL_MOCKS_H
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64;
typedef long long s64;
typedef uint64_t resource_size_t;
typedef uint64_t phys_addr_t;

#define __iomem
#define BIT(n) (1u << (n))
#define GENMASK(h, l) (((~0u) >> (31 - (h))) & ~((1u << (l)) - 1))
#define U32_MAX UINT32_MAX
#define PAGE_SIZE 4096u
#define PAGE_SHIFT 12
#define SZ_64K 0x10000u
#define SZ_256K 0x40000u
#define SZ_32M 0x2000000u
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define wmb() mock_wmb()
#define GFP_KERNEL 0
#define __GFP_DMA32 0
#define __GFP_ZERO 0

/* WARN_ON counts what it saw: the suite expects none. */
static int mock_warnings;
#define WARN_ON(x) ((x) ? (mock_warnings++, 1) : 0)

/* Error and warning lines are counted, debug lines dropped (their arguments still evaluated). */
static int mock_errors, mock_warn_lines, mock_info_lines;
static char mock_logged[1024]; /* the last counted line */
static inline void mock_log(const void *dev, int *count, const char *fmt, ...)
{
    va_list args;

    (void)dev;
    if (!count)
        return;
    (*count)++;
    va_start(args, fmt);
    vsnprintf(mock_logged, sizeof(mock_logged), fmt, args);
    va_end(args);
}
#define drm_err(dev, ...) mock_log(dev, &mock_errors, __VA_ARGS__)
#define drm_warn(dev, ...) mock_log(dev, &mock_warn_lines, __VA_ARGS__)
#define drm_info(dev, ...) mock_log(dev, &mock_info_lines, __VA_ARGS__)
#define drm_dbg_kms(dev, ...) mock_log(dev, NULL, __VA_ARGS__)

static inline bool IS_ERR(const void *p)
{
    return (uintptr_t)p >= (uintptr_t)-4095;
}
static inline long PTR_ERR(const void *p)
{
    return (long)(intptr_t)p;
}
static inline long PTR_ERR_OR_ZERO(const void *p)
{
    return IS_ERR(p) ? PTR_ERR(p) : 0;
}

/* Module references held (one per overlay session); a case can refuse one
 * (a module unload under way). */
static int mock_module_refs;
static bool mock_module_going;
#define THIS_MODULE ((struct module *)0)
#define try_module_get(module) ((void)(module), !mock_module_going && ++mock_module_refs)
#define module_put(module) ((void)(module), mock_module_refs--)
#define __module_get(module) ((void)(module), mock_module_refs++)

/* A lock taken twice by one thread is a deadlock in the kernel: counted. */
struct mutex {
    bool held;
};
struct spinlock {
    bool held;
};
#define spin_lock_irqsave(l, f)                                                                    \
    ((void)(f), (l)->held ? (void)mock_deadlocks++ : (void)0, (l)->held = true)
#define spin_unlock_irqrestore(l, f)                                                               \
    ((void)(f), (l)->held ? (void)0 : (void)mock_unbalanced++, (l)->held = false)
static int mock_deadlocks, mock_unbalanced;
static inline void mutex_init(struct mutex *m)
{
    m->held = false;
}
static inline void mutex_destroy(struct mutex *m)
{
    if (m->held)
        mock_unbalanced++;
}
static inline void mutex_lock(struct mutex *m)
{
    if (m->held)
        mock_deadlocks++;
    m->held = true;
}
static inline void mutex_unlock(struct mutex *m)
{
    if (!m->held)
        mock_unbalanced++;
    m->held = false;
}

struct resource {
    resource_size_t start, end;
    const char *name;
    struct resource *parent;
};
static int mock_released;
static inline int release_resource(struct resource *r)
{
    if (!r->parent)
        mock_unbalanced++;
    r->parent = NULL;
    mock_released++;
    return 0;
}

/* Allocation fails on request; live allocations are counted. */
static bool mock_alloc_fail;
static int mock_allocs;
static inline void *kzalloc(size_t size, int gfp)
{
    (void)gfp;
    if (mock_alloc_fail)
        return NULL;
    mock_allocs++;
    return calloc(1, size);
}
static inline void *kmemdup(const void *p, size_t size, int gfp)
{
    void *q = kzalloc(size, gfp);
    if (q)
        memcpy(q, p, size);
    return q;
}
static inline void kfree(const void *p)
{
    if (p)
        mock_allocs--;
    free((void *)p);
}

struct kref {
    int refcount;
};
static inline void kref_init(struct kref *k)
{
    k->refcount = 1;
}
static inline void kref_get(struct kref *k)
{
    k->refcount++;
}
static inline int kref_put(struct kref *k, void (*release)(struct kref *))
{
    if (--k->refcount)
        return 0;
    release(k);
    return 1;
}

/* One page: its bytes and the physical address the suite gives it. */
struct page {
    unsigned char bytes[4096];
    phys_addr_t phys;
    bool uc;
};
static int mock_pages;
#define MOCK_PAGE_PHYS 0x1f3a5000u
static inline struct page *alloc_page(int gfp)
{
    struct page *p = kzalloc(sizeof(*p), gfp);
    if (p) {
        p->phys = MOCK_PAGE_PHYS;
        mock_pages++;
    }
    return p;
}
static inline void __free_page(struct page *p)
{
    mock_pages--;
    kfree(p);
}
static inline void *page_address(struct page *p)
{
    return p->bytes;
}
#define page_to_pfn(p) ((u32)(page_to_phys(p) >> 12))
static inline phys_addr_t page_to_phys(struct page *p)
{
    return p->phys;
}
static inline int set_memory_uc(unsigned long addr, int pages)
{
    (void)pages;
    ((struct page *)addr)->uc = true;
    return 0;
}
static inline int set_memory_wb(unsigned long addr, int pages)
{
    (void)pages;
    ((struct page *)addr)->uc = false;
    return 0;
}

/* Time in nanoseconds; only sleeping moves it. */
typedef s64 ktime_t;
static ktime_t mock_now;
static inline ktime_t ktime_get(void)
{
    return mock_now;
}
static inline ktime_t ktime_add_us(ktime_t t, u64 us)
{
    return t + (ktime_t)(us * 1000);
}
static inline s64 ktime_us_delta(ktime_t later, ktime_t earlier)
{
    return (later - earlier) / 1000;
}
static inline bool ktime_after(ktime_t a, ktime_t b)
{
    return a > b;
}
/* The SGX source's admission (poulsback_display_enter); a sleep or a
 * register access breaking the rules above is counted. */
static int mock_admitted, mock_admitted_sleeps, mock_unadmitted_io;
/* Run at every sleep when a case sets it (the island cycle's panel waits). */
static void (*mock_sleep_hook)(void);
static inline void usleep_range(unsigned long min, unsigned long max)
{
    (void)max;
    if (mock_admitted)
        mock_admitted_sleeps++;
    if (mock_sleep_hook)
        mock_sleep_hook();
    mock_now += (ktime_t)min * 1000;
}

/* The display registers. OVADD's write starts a load; DOVSTA bit 31 reads 0
 * while it is pending. mock_page is the register page the engine loads from. */
#define MOCK_OVADD 0x30000u
#define MOCK_DOVSTA 0x30008u
static u32 mock_regs[0x71100 / 4];
/* The GTT's entries stand in the same block, where no register is used. Set: OVADD holds a GTT
 * offset; a write that names an entry without the register page is counted, and so is an entry
 * taken away while a load is pending. */
#define MOCK_GTT 0x40000u
static bool mock_ovadd_in_gtt;
static unsigned mock_ovadd_unmapped;
static struct page *mock_page;
static unsigned char mock_loaded[0x700];
/* The register page as of the last write barrier: an OVADD write or a load that finds another one met
 * a page not yet written, or one that changes under a pending load. */
static unsigned char mock_ordered[0x700];
static unsigned mock_page_unordered;
static inline void mock_wmb(void)
{
    memcpy(mock_ordered, mock_page->bytes, sizeof(mock_ordered));
}
static inline void mock_check_page(void)
{
    mock_page_unordered += memcmp(mock_ordered, mock_page->bytes, sizeof(mock_ordered)) != 0;
}
static bool mock_pending, mock_load_stuck, mock_write_lost;
/* OVADD writes still to be lost: their load never latches (the next write's may). */
static unsigned mock_lost_writes;
/* DOVSTA bits 21:20 report the loaded image's buffer (OCMD bits 3:2) unless
 * stuck at 0 (the Q550's broken state); with mock_frame_ticks every frame
 * counter read (PIPEnFRAMEPIXEL) after the first returns the next frame. */
static bool mock_ocbuf_stuck, mock_frame_ticks;
/* Reads of a pipe register other than PIPECONF while PIPECONF's enable bit is clear. */
static unsigned mock_disabled_pipe_reads;
static unsigned mock_load_reads = 1, mock_reads_left, mock_ovadd_writes, mock_loads;
/* The pipes that run (the suite stops and starts them between the commit
 * tail's off and on steps), and the pipe the engine is bound to. */
static bool mock_pipe_running[2] = {true, true};
static unsigned mock_bound_pipe;
/* OCMD and OCONFIG of every completed load, and the pipe whose vblank latched it, in order. */
static u32 mock_history[64][2];
static unsigned mock_latch[64];
static inline unsigned mock_image_pipe(const unsigned char *image)
{
    u32 oconfig;
    memcpy(&oconfig, image + 0x64, 4);
    return oconfig & (1u << 18) ? 1 : 0;
}
static inline void mock_vblank(void)
{
    unsigned latch = mock_bound_pipe;
    if (!mock_pending || mock_load_stuck || mock_write_lost)
        return;
    if (!mock_pipe_running[latch])
        latch = mock_image_pipe(mock_page->bytes);
    if (!mock_pipe_running[latch])
        return;
    mock_pending = false;
    mock_check_page();
    memcpy(mock_loaded, mock_page->bytes, sizeof(mock_loaded));
    mock_bound_pipe = mock_image_pipe(mock_loaded);
    if (mock_loads < 64) {
        memcpy(&mock_history[mock_loads][0], mock_loaded + 0x68, 4);
        memcpy(&mock_history[mock_loads][1], mock_loaded + 0x64, 4);
        mock_latch[mock_loads] = latch;
    }
    mock_loads++;
}
static inline u32 ioread32(const void *addr)
{
    const u32 off = (u32)((const char *)addr - (const char *)mock_regs);
    if (!mock_admitted)
        mock_unadmitted_io++;
    if (off >= 0x70000 && (off & 0xfff) != 0x008 &&
        !(mock_regs[((off & ~0xfffu) | 0x008) / 4] >> 31))
        mock_disabled_pipe_reads++;
    if (off == MOCK_DOVSTA && mock_pending && !mock_reads_left--)
        mock_vblank();
    if (off == MOCK_DOVSTA) {
        u32 ocmd;
        memcpy(&ocmd, mock_loaded + 0x68, 4);
        return (mock_pending ? 0 : 0x80000000u) | (mock_ocbuf_stuck ? 0 : ((ocmd >> 2) & 3) << 20);
    }
    if (mock_frame_ticks && (off & 0xffffefff) == 0x70044) {
        const u32 v = mock_regs[off / 4];
        mock_regs[off / 4] += 1u << 24;
        return v;
    }
    return mock_regs[off / 4];
}
static inline void iowrite32(u32 value, void *addr)
{
    const u32 off = (u32)((char *)addr - (char *)mock_regs);
    if (!mock_admitted)
        mock_unadmitted_io++;
    mock_regs[off / 4] = value;
    if (off == MOCK_OVADD) {
        mock_ovadd_writes++;
        mock_check_page();
        if (mock_ovadd_in_gtt &&
            ((value & 0xfffe) ||
             mock_regs[(MOCK_GTT + (value >> 12) * 4) / 4] != (MOCK_PAGE_PHYS | 9)))
            mock_ovadd_unmapped++;
        mock_pending = true;
        mock_write_lost = mock_lost_writes > 0;
        mock_lost_writes -= mock_write_lost;
        mock_reads_left = mock_load_reads;
    }
}

/* Work: queued items are recorded (jiffies are milliseconds); the suite runs them. */
struct work_struct {
    void (*func)(struct work_struct *);
};
struct delayed_work {
    struct work_struct work;
};
#define INIT_DELAYED_WORK(w, f) ((w)->work.func = (f))
static inline struct delayed_work *to_delayed_work(struct work_struct *w)
{
    return container_of(w, struct delayed_work, work);
}
struct workqueue_struct {
    struct delayed_work *queued[16];
    unsigned long delay[16];
    unsigned count;
};
static inline int mock_queued_at(struct workqueue_struct *wq, struct delayed_work *w)
{
    for (unsigned i = 0; i < wq->count; i++)
        if (wq->queued[i] == w)
            return (int)i;
    return -1;
}
/* A pending item stays as it is (the kernel's rule). */
static inline bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *w,
                                      unsigned long delay)
{
    if (mock_queued_at(wq, w) >= 0 || wq->count >= 16)
        return false;
    wq->delay[wq->count] = delay;
    wq->queued[wq->count++] = w;
    return true;
}
/* A pending item is removed (true); one already running, or idle, is not
 * (false). The suite's one display workqueue is mock_wq. */
static struct workqueue_struct *mock_wq;
static inline bool cancel_delayed_work(struct delayed_work *w)
{
    const int i = mock_queued_at(mock_wq, w);
    if (i < 0)
        return false;
    for (unsigned k = (unsigned)i; k + 1 < mock_wq->count; k++) {
        mock_wq->queued[k] = mock_wq->queued[k + 1];
        mock_wq->delay[k] = mock_wq->delay[k + 1];
    }
    mock_wq->count--;
    return true;
}
/* Runs every item queued without a delay, and what they so queue, until none
 * is left; an item whose delay has not passed stays (the kernel's
 * flush_workqueue does not wait for a pending timer). */
static inline void flush_workqueue(struct workqueue_struct *wq)
{
    for (unsigned runs = 0; runs < 200; runs++) {
        unsigned i = 0;
        while (i < wq->count && wq->delay[i])
            i++;
        if (i == wq->count)
            break;
        struct delayed_work *w = wq->queued[i];
        for (unsigned k = i; k + 1 < wq->count; k++) {
            wq->queued[k] = wq->queued[k + 1];
            wq->delay[k] = wq->delay[k + 1];
        }
        wq->count--;
        w->work.func(&w->work);
    }
}
/* A pending item takes the new delay; otherwise it is queued. */
static inline bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *w,
                                    unsigned long delay)
{
    const int i = mock_queued_at(wq, w);
    if (i < 0)
        return !queue_delayed_work(wq, w, delay);
    wq->delay[i] = delay;
    return true;
}
static inline unsigned long msecs_to_jiffies(unsigned int ms)
{
    return ms;
}

/* The kernel's doubly linked list, as far as the plane uses it. */
struct list_head {
    struct list_head *next, *prev;
};
static inline void INIT_LIST_HEAD(struct list_head *l)
{
    l->next = l->prev = l;
}
static inline void list_add_tail(struct list_head *n, struct list_head *head)
{
    n->prev = head->prev;
    n->next = head;
    head->prev->next = n;
    head->prev = n;
}
static inline bool list_empty(const struct list_head *l)
{
    return l->next == l;
}
static inline void list_del(struct list_head *n)
{
    n->prev->next = n->next;
    n->next->prev = n->prev;
    n->next = n->prev = NULL;
}
#define LIST_HEAD(name) struct list_head name = {&(name), &(name)}
static inline void list_splice_init(struct list_head *list, struct list_head *head)
{
    if (list_empty(list))
        return;
    list->next->prev = head;
    list->prev->next = head->next;
    head->next->prev = list->prev;
    head->next = list->next;
    INIT_LIST_HEAD(list);
}
#define list_for_each_entry_safe(pos, n, head, member)                                             \
    for ((pos) = container_of((head)->next, __typeof__(*(pos)), member),                           \
        (n) = container_of((pos)->member.next, __typeof__(*(pos)), member);                        \
         &(pos)->member != (head);                                                                 \
         (pos) = (n), (n) = container_of((n)->member.next, __typeof__(*(n)), member))
#define list_for_each_entry(pos, head, member)                                                     \
    for ((pos) = container_of((head)->next, __typeof__(*(pos)), member); &(pos)->member != (head); \
         (pos) = container_of((pos)->member.next, __typeof__(*(pos)), member))

/* debugfs and seq_file: the suite prints the overlay's file into mock_seq. */
struct seq_file {
    void *private;
};
static char mock_seq[4096];
static size_t mock_seq_len;
static inline void seq_printf(struct seq_file *f, const char *fmt, ...)
{
    va_list ap;
    (void)f;
    va_start(ap, fmt);
    if (mock_seq_len < sizeof(mock_seq))
        mock_seq_len +=
            (size_t)vsnprintf(mock_seq + mock_seq_len, sizeof(mock_seq) - mock_seq_len, fmt, ap);
    va_end(ap);
}
static inline void seq_puts(struct seq_file *f, const char *s)
{
    seq_printf(f, "%s", s);
}
static inline void seq_putc(struct seq_file *f, char c)
{
    seq_printf(f, "%c", c);
}
struct file_operations {
    int (*show)(struct seq_file *, void *);
};
#define DEFINE_SHOW_ATTRIBUTE(name)                                                                \
    static const struct file_operations name##_fops = {.show = name##_show}
struct dentry;
static int mock_debugfs_files;
static inline void debugfs_create_file(const char *name, int mode, struct dentry *parent,
                                       void *data, const struct file_operations *fops)
{
    (void)name, (void)mode, (void)parent, (void)data, (void)fops;
    mock_debugfs_files++;
}

#define fourcc_code(a, b, c, d) ((u32)(a) | ((u32)(b) << 8) | ((u32)(c) << 16) | ((u32)(d) << 24))
#define DRM_FORMAT_C8 fourcc_code('C', '8', ' ', ' ')
#define DRM_FORMAT_RGB565 fourcc_code('R', 'G', '1', '6')
#define DRM_FORMAT_XRGB8888 fourcc_code('X', 'R', '2', '4')
#define DRM_FORMAT_NV12 fourcc_code('N', 'V', '1', '2')
#define DRM_FORMAT_YUV420 fourcc_code('Y', 'U', '1', '2')
#define DRM_FORMAT_YVU420 fourcc_code('Y', 'V', '1', '2')
#define DRM_FORMAT_YUYV fourcc_code('Y', 'U', 'Y', 'V')
#define DRM_FORMAT_UYVY fourcc_code('U', 'Y', 'V', 'Y')
#define DRM_FORMAT_MOD_LINEAR 0ull
#define DRM_FORMAT_MOD_INVALID 0xffffffffffffffull

struct drm_gem_object {
    size_t size;
};
struct drm_format_info {
    u32 format;
    u8 num_planes, depth;
};
/* gem: a typed framebuffer over a gma500 object, bound at gem_offset; refs
 * counts the references taken beyond the suite's own. */
struct drm_framebuffer {
    const struct drm_format_info *format;
    u32 width, height, pitches[4], offsets[4];
    struct drm_gem_object *obj[4];
    bool poulsback, gem;
    u32 gem_offset;
    int refs;
};
static inline void drm_framebuffer_get(struct drm_framebuffer *fb)
{
    fb->refs++;
}
static inline void drm_framebuffer_put(struct drm_framebuffer *fb)
{
    fb->refs--;
}

struct drm_rect {
    int x1, y1, x2, y2;
};
struct drm_display_mode {
    int hdisplay, vdisplay, crtc_clock;
};
/* A CRTC's lock: taken counts; EDEADLK once on request. */
struct drm_modeset_lock {
    int held;
};
struct drm_crtc_state;
struct drm_crtc {
    unsigned index;
    struct drm_modeset_lock mutex;
    struct drm_crtc_state *state;
    struct drm_plane *primary;
};
/* A client's event names its file or carries an out-fence; the commit
 * helper's own (drm_atomic_helper_setup_commit gives one to every CRTC in a
 * commit) has neither. */
struct drm_pending_vblank_event {
    struct {
        void *file_priv, *fence;
    } base;
};
struct drm_crtc_state {
    struct drm_crtc *crtc;
    struct drm_pending_vblank_event *event;
    bool enable, active, mode_changed, active_changed;
    u32 plane_mask;
    struct drm_display_mode mode, adjusted_mode;
};
static inline bool drm_atomic_crtc_needs_modeset(const struct drm_crtc_state *cs)
{
    return cs->mode_changed || cs->active_changed;
}

struct drm_mode_object {
    struct drm_property *props[8];
    u64 values[8];
    unsigned count;
};
/* An enum's values are names[0..count_values) with their types. */
struct drm_property {
    char name[32];
    s64 min, max;
    bool is_signed, immutable, is_enum;
    unsigned count_values;
    u64 types[4];
    const char *names[4];
};
struct drm_prop_enum_list {
    int type;
    const char *name;
};
struct drm_dentry_owner {
    struct dentry *debugfs_root;
};

struct drm_plane;
struct drm_plane_state;
struct drm_atomic_state;
struct drm_plane_funcs {
    int (*update_plane)(void);
    int (*disable_plane)(void);
    void (*destroy)(struct drm_plane *);
    void (*reset)(struct drm_plane *);
    struct drm_plane_state *(*atomic_duplicate_state)(struct drm_plane *);
    void (*atomic_destroy_state)(struct drm_plane *, struct drm_plane_state *);
    int (*atomic_set_property)(struct drm_plane *, struct drm_plane_state *, struct drm_property *,
                               u64);
    int (*atomic_get_property)(struct drm_plane *, const struct drm_plane_state *,
                               struct drm_property *, u64 *);
    int (*late_register)(struct drm_plane *);
    bool (*format_mod_supported)(struct drm_plane *, u32, u64);
};
static inline int drm_atomic_helper_update_plane(void)
{
    return 0;
}
static inline int drm_atomic_helper_disable_plane(void)
{
    return 0;
}
struct drm_plane_helper_funcs {
    int (*atomic_check)(struct drm_plane *, struct drm_atomic_state *);
    int (*prepare_fb)(struct drm_plane *, struct drm_plane_state *);
};

enum drm_plane_type { DRM_PLANE_TYPE_OVERLAY = 0, DRM_PLANE_TYPE_PRIMARY = 1 };
struct drm_device {
    struct {
        int num_crtc;
    } mode_config;
    struct drm_dentry_owner *primary;
    struct drm_plane *planes[4];
    unsigned nplanes;
    bool plane_init_fail;
    /* The current master (NULL: none) under its mutex. */
    void *master;
    struct mutex master_mutex;
    struct spinlock event_lock;
    void *dev;
};
/* A file: was_master, it holds or held the master. */
struct drm_file {
    bool was_master;
};
#define drm_for_each_plane(plane, dev)                                                             \
    for (unsigned mock_pi = 0;                                                                     \
         mock_pi < (dev)->nplanes && ((plane) = (dev)->planes[mock_pi], true); mock_pi++)

struct drm_plane {
    struct drm_device *dev;
    struct drm_mode_object base;
    struct drm_modeset_lock mutex;
    struct drm_plane_state *state;
    const struct drm_plane_funcs *funcs;
    const struct drm_plane_helper_funcs *helper_private;
    const u32 *formats;
    unsigned format_count, index;
    u32 possible_crtcs;
    struct drm_property *color_encoding_property, *color_range_property;
    enum drm_plane_type type;
};
static inline u32 drm_plane_mask(const struct drm_plane *plane)
{
    return 1u << plane->index;
}

/* crtc_* and src_* are what userspace set (src in 16.16); src and dst what
 * the check computed. */
enum drm_color_encoding { DRM_COLOR_YCBCR_BT601, DRM_COLOR_YCBCR_BT709 };
enum drm_color_range { DRM_COLOR_YCBCR_LIMITED_RANGE, DRM_COLOR_YCBCR_FULL_RANGE };
struct drm_plane_state {
    struct drm_plane *plane;
    struct drm_crtc *crtc;
    struct drm_framebuffer *fb;
    int crtc_x, crtc_y;
    u32 crtc_w, crtc_h, src_x, src_y, src_w, src_h;
    struct drm_rect src, dst;
    bool visible;
    enum drm_color_encoding color_encoding;
    enum drm_color_range color_range;
};
static inline void __drm_atomic_helper_plane_reset(struct drm_plane *plane,
                                                   struct drm_plane_state *ps)
{
    ps->plane = plane;
    plane->state = ps;
}
static inline void __drm_atomic_helper_plane_duplicate_state(struct drm_plane *plane,
                                                             struct drm_plane_state *ps)
{
    (void)plane, (void)ps;
}
static inline void __drm_atomic_helper_plane_destroy_state(struct drm_plane_state *ps)
{
    (void)ps;
}

/* The modeset locks taken through it and not yet dropped. */
struct drm_modeset_acquire_ctx {
    int locks;
};
/* One commit: the overlay plane's new state and the two CRTCs' old and new states. */
/* The overlay plane, and per pipe the primary plane in the commit (the scaled primary's
 * borrowed image), as old and new states. */
struct drm_atomic_state {
    struct drm_modeset_acquire_ctx *acquire_ctx;
    struct drm_device *dev;
    struct drm_plane *plane;
    struct drm_plane_state *new_plane, *old_plane;
    struct drm_plane *primary[2];
    struct drm_plane_state *old_primary[2], *new_primary[2];
    struct drm_crtc *crtcs[2];
    struct drm_crtc_state *old_crtc[2], *new_crtc[2];
};
static inline struct drm_plane_state *drm_atomic_get_new_plane_state(struct drm_atomic_state *s,
                                                                     struct drm_plane *plane)
{
    for (unsigned i = 0; i < 2; i++)
        if (plane && s->primary[i] == plane)
            return s->new_primary[i];
    return s->plane == plane ? s->new_plane : NULL;
}
static inline struct drm_plane_state *drm_atomic_get_old_plane_state(struct drm_atomic_state *s,
                                                                     struct drm_plane *plane)
{
    for (unsigned i = 0; i < 2; i++)
        if (plane && s->primary[i] == plane)
            return s->old_primary[i];
    return s->plane == plane ? s->old_plane : NULL;
}
/* The overlay (index 2) and the primaries (0, 1) in the commit. */
#define for_each_oldnew_plane_in_state(state, p, old, new, i)                                      \
    for ((i) = 0; (i) < 3; (i)++)                                                                  \
        if (((p) = (i) < 2 ? (state)->primary[i] : (state)->plane,                                 \
             (old) = (i) < 2 ? (state)->old_primary[i] : (state)->old_plane,                       \
             (new) = (i) < 2 ? (state)->new_primary[i] : (state)->new_plane, (p) != NULL))
static inline struct drm_plane_state *drm_atomic_get_plane_state(struct drm_atomic_state *s,
                                                                 struct drm_plane *plane)
{
    if (!s->new_plane) {
        s->plane = plane;
        s->old_plane = plane->state;
        s->new_plane = plane->funcs->atomic_duplicate_state(plane);
    }
    return s->new_plane;
}
/* A CRTC the check adds: its current state (mock_crtc_current, the case's),
 * unchanged, in the commit; counted. */
static struct drm_crtc_state *mock_crtc_current[2], mock_crtc_added[2];
static unsigned mock_crtc_adds;
static inline struct drm_crtc_state *drm_atomic_get_crtc_state(struct drm_atomic_state *s,
                                                               struct drm_crtc *crtc)
{
    const unsigned i = crtc->index;
    if (!s->new_crtc[i]) {
        mock_crtc_added[i] = *mock_crtc_current[i];
        s->crtcs[i] = crtc;
        s->old_crtc[i] = mock_crtc_current[i];
        s->new_crtc[i] = &mock_crtc_added[i];
        mock_crtc_adds++;
    }
    return s->new_crtc[i];
}

/* A state the core allocates (poulsback_overlay_master_gone); the commit runs
 * the case's mock_atomic_commit, which takes the plane state on success. A
 * case can fail the allocation or have the commit back off once. */
static bool mock_state_alloc_fail;
static int mock_state_puts, mock_backoffs, mock_acquire_open, mock_deadlk_once;
static int (*mock_atomic_commit)(struct drm_atomic_state *);
static inline struct drm_atomic_state *drm_atomic_state_alloc(struct drm_device *dev)
{
    struct drm_atomic_state *s = mock_state_alloc_fail ? NULL : calloc(1, sizeof(*s));
    if (s)
        s->dev = dev;
    return s;
}
static inline void drm_atomic_state_clear(struct drm_atomic_state *s)
{
    if (s->new_plane)
        s->plane->funcs->atomic_destroy_state(s->plane, s->new_plane);
    s->new_plane = s->old_plane = NULL;
}
static inline void drm_atomic_state_put(struct drm_atomic_state *s)
{
    drm_atomic_state_clear(s);
    mock_state_puts++;
    free(s);
}
static inline int drm_atomic_commit(struct drm_atomic_state *s)
{
    s->acquire_ctx->locks++;
    if (mock_deadlk_once) {
        mock_deadlk_once = 0;
        return -EDEADLK;
    }
    return mock_atomic_commit(s);
}
static inline int drm_atomic_set_crtc_for_plane(struct drm_plane_state *ps, struct drm_crtc *crtc)
{
    ps->crtc = crtc;
    return 0;
}
static inline void drm_atomic_set_fb_for_plane(struct drm_plane_state *ps,
                                               struct drm_framebuffer *fb)
{
    ps->fb = fb;
}
static inline void drm_modeset_acquire_init(struct drm_modeset_acquire_ctx *ctx, unsigned flags)
{
    (void)flags;
    ctx->locks = 0;
    mock_acquire_open++;
}
static inline void drm_modeset_backoff(struct drm_modeset_acquire_ctx *ctx)
{
    ctx->locks = 1; /* all dropped, then the contended one taken */
    mock_backoffs++;
}
static inline void drm_modeset_drop_locks(struct drm_modeset_acquire_ctx *ctx)
{
    ctx->locks = 0;
}
static inline void drm_modeset_acquire_fini(struct drm_modeset_acquire_ctx *ctx)
{
    mock_unbalanced += ctx->locks != 0; /* the display stays locked */
    mock_acquire_open--;
}
static int mock_crtc_locks, mock_crtc_lock_deadlk;
static inline int drm_modeset_lock(struct drm_modeset_lock *lock,
                                   struct drm_modeset_acquire_ctx *ctx)
{
    if (mock_crtc_lock_deadlk) {
        mock_crtc_lock_deadlk = 0;
        return -EDEADLK;
    }
    if (ctx) /* none in the suite's own commits */
        ctx->locks++;
    lock->held = 1;
    mock_crtc_locks++;
    return 0;
}
static inline struct drm_crtc_state *drm_atomic_get_new_crtc_state(struct drm_atomic_state *s,
                                                                   struct drm_crtc *crtc)
{
    for (unsigned i = 0; i < 2; i++)
        if (s->crtcs[i] == crtc)
            return s->new_crtc[i];
    return NULL;
}
#define for_each_oldnew_crtc_in_state(state, crtc, old, new, i)                                    \
    for ((i) = 0; (i) < 2; (i)++)                                                                  \
        if (((crtc) = (state)->crtcs[i], (old) = (state)->old_crtc[i],                             \
             (new) = (state)->new_crtc[i], (crtc) != NULL))

/* The helper's rules as far as this plane uses them: no framebuffer or a
 * disabled CRTC is invisible; scales outside [min, max] are -ERANGE; the
 * destination is clipped to the mode and the source with it. */
static inline int drm_atomic_helper_check_plane_state(struct drm_plane_state *ps,
                                                      const struct drm_crtc_state *cs,
                                                      int min_scale, int max_scale,
                                                      bool can_position, bool can_update_disabled)
{
    (void)can_position, (void)can_update_disabled;
    ps->visible = false;
    if (!ps->fb || !cs->enable)
        return 0;
    const s64 hscale = ((s64)ps->src_w) / ps->crtc_w, vscale = ((s64)ps->src_h) / ps->crtc_h;
    if (hscale < min_scale || hscale > max_scale || vscale < min_scale || vscale > max_scale)
        return -ERANGE;
    struct drm_rect d = {ps->crtc_x, ps->crtc_y, ps->crtc_x + (int)ps->crtc_w,
                         ps->crtc_y + (int)ps->crtc_h};
    struct drm_rect s = {(int)ps->src_x, (int)ps->src_y, (int)(ps->src_x + ps->src_w),
                         (int)(ps->src_y + ps->src_h)};
    if (d.x1 < 0) {
        s.x1 -= (int)(d.x1 * hscale), d.x1 = 0;
    }
    if (d.y1 < 0) {
        s.y1 -= (int)(d.y1 * vscale), d.y1 = 0;
    }
    if (d.x2 > cs->mode.hdisplay) {
        s.x2 -= (int)((d.x2 - cs->mode.hdisplay) * hscale), d.x2 = cs->mode.hdisplay;
    }
    if (d.y2 > cs->mode.vdisplay) {
        s.y2 -= (int)((d.y2 - cs->mode.vdisplay) * vscale), d.y2 = cs->mode.vdisplay;
    }
    ps->src = s;
    ps->dst = d;
    ps->visible = d.x2 > d.x1 && d.y2 > d.y1;
    return 0;
}

static int mock_prepare_fb;
static inline int drm_gem_plane_helper_prepare_fb(struct drm_plane *plane,
                                                  struct drm_plane_state *ps)
{
    (void)plane, (void)ps;
    mock_prepare_fb++;
    return 0;
}

static inline int drm_universal_plane_init(struct drm_device *dev, struct drm_plane *plane,
                                           u32 possible_crtcs, const struct drm_plane_funcs *funcs,
                                           const u32 *formats, unsigned format_count,
                                           const u64 *modifiers, enum drm_plane_type type,
                                           const char *name)
{
    (void)modifiers, (void)type, (void)name;
    if (dev->plane_init_fail)
        return -ENOMEM;
    plane->dev = dev;
    plane->funcs = funcs;
    plane->formats = formats;
    plane->format_count = format_count;
    plane->possible_crtcs = possible_crtcs;
    plane->index = dev->nplanes;
    dev->planes[dev->nplanes++] = plane;
    funcs->reset(plane);
    return 0;
}
static inline void drm_plane_cleanup(struct drm_plane *plane)
{
    if (plane->state)
        plane->funcs->atomic_destroy_state(plane, plane->state);
    plane->state = NULL;
    plane->dev->nplanes--;
}
static inline void drm_plane_helper_add(struct drm_plane *plane,
                                        const struct drm_plane_helper_funcs *funcs)
{
    plane->helper_private = funcs;
}

static struct drm_property mock_props[16];
static unsigned mock_nprops;
static inline struct drm_property *mock_property(const char *name, s64 min, s64 max)
{
    struct drm_property *p = &mock_props[mock_nprops++ % 16];
    memset(p, 0, sizeof(*p));
    snprintf(p->name, sizeof(p->name), "%s", name);
    p->min = min;
    p->max = max;
    return p;
}
static inline struct drm_property *drm_property_create_range(struct drm_device *dev, u32 flags,
                                                             const char *name, u64 min, u64 max)
{
    (void)dev, (void)flags;
    return mock_property(name, (s64)min, (s64)max);
}
static inline struct drm_property *drm_property_create_signed_range(struct drm_device *dev,
                                                                    u32 flags, const char *name,
                                                                    s64 min, s64 max)
{
    struct drm_property *p = drm_property_create_range(dev, flags, name, 0, 0);
    p->min = min;
    p->max = max;
    p->is_signed = true;
    return p;
}
static inline void drm_object_attach_property(struct drm_mode_object *obj,
                                              struct drm_property *prop, u64 value)
{
    obj->props[obj->count] = prop;
    obj->values[obj->count++] = value;
}
static inline int drm_plane_create_zpos_immutable_property(struct drm_plane *plane, unsigned zpos)
{
    struct drm_property *p = mock_property("zpos", zpos, zpos);
    p->immutable = true;
    drm_object_attach_property(&plane->base, p, zpos);
    return 0;
}
static inline struct drm_property *drm_property_create_enum(struct drm_device *dev, u32 flags,
                                                            const char *name,
                                                            const struct drm_prop_enum_list *list,
                                                            int count)
{
    struct drm_property *p = drm_property_create_range(dev, flags, name, 0, 0);
    p->is_enum = true;
    p->count_values = 0;
    for (int i = 0; i < count && i < 4; i++) {
        p->types[i] = (u64)list[i].type;
        p->names[i] = list[i].name;
        p->count_values++;
    }
    return p;
}
/* The core's helper (drm_color_mgmt.c): COLOR_ENCODING and COLOR_RANGE,
 * each the supported values under the core's names, attached with their
 * defaults, which the current state takes. */
static inline int drm_plane_create_color_properties(struct drm_plane *plane, u32 encodings,
                                                    u32 ranges, enum drm_color_encoding encoding,
                                                    enum drm_color_range range)
{
    static const char *const encoding_names[] = {"ITU-R BT.601 YCbCr", "ITU-R BT.709 YCbCr"};
    static const char *const range_names[] = {"YCbCr limited range", "YCbCr full range"};
    struct drm_prop_enum_list list[2];
    int n = 0;

    for (int i = 0; i < 2; i++)
        if (encodings & BIT(i))
            list[n++] = (struct drm_prop_enum_list){i, encoding_names[i]};
    plane->color_encoding_property =
        drm_property_create_enum(plane->dev, 0, "COLOR_ENCODING", list, n);
    drm_object_attach_property(&plane->base, plane->color_encoding_property, encoding);
    n = 0;
    for (int i = 0; i < 2; i++)
        if (ranges & BIT(i))
            list[n++] = (struct drm_prop_enum_list){i, range_names[i]};
    plane->color_range_property = drm_property_create_enum(plane->dev, 0, "COLOR_RANGE", list, n);
    drm_object_attach_property(&plane->base, plane->color_range_property, range);
    if (plane->state) {
        plane->state->color_encoding = encoding;
        plane->state->color_range = range;
    }
    return 0;
}

/* gma500's device: the register block, the display workqueue, the pipes' CRTCs and the GTT. */
struct gma_crtc {
    struct drm_crtc base;
    int pipe;
    bool programmed, mode_failed;
};
static inline struct gma_crtc *to_gma_crtc(struct drm_crtc *crtc)
{
    return container_of(crtc, struct gma_crtc, base);
}
/* The overlay's kind and the chip ops the island cycle uses, each the case's. */
#include "poulsback_overlay_regs.h"
struct psb_ops {
    enum poulsback_overlay_chip overlay;
    u32 max_vblank_count;
    int (*save_regs)(struct drm_device *);
    int (*restore_regs)(struct drm_device *);
    int (*power_down)(struct drm_device *);
    int (*power_up)(struct drm_device *);
};
struct drm_psb_private {
    struct drm_device dev;
    void *vdc_reg;
    struct workqueue_struct *poulsback_display_wq;
    struct drm_crtc *pipe_to_crtc_mapping[2];
    struct resource *gtt_mem;
    u32 *gtt_map;
    const struct psb_ops *ops;
    u32 vdc_irq_mask, pipestat[2];
    struct spinlock irqmask_lock;
    bool poulsback_sleep_prepared, poulsback_display_cycling, poulsback_display_island_unknown;
    unsigned int poulsback_display_users, poulsback_display_bindings;
    void *poulsback_display_owners[2];
    struct mutex poulsback_island_lock;
    void *poulsback_pm_i2c_owner;
    struct {
        u32 gtt_phys_start;
    } gtt;
};
static inline struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    return container_of(dev, struct drm_psb_private, dev);
}

/* Display users and power references are counted; each can be refused. The gate is poulsback_display_gate.c's
 * gma_display_get, a file that no host suite compiles whole: closed for system sleep
 * and during a display cycle. */
static int mock_display_users, mock_power_refs, mock_display_get_err;
static bool mock_power_off;
static inline int gma_display_get(struct drm_device *dev)
{
    if (mock_display_get_err)
        return mock_display_get_err;
    if (to_drm_psb_private(dev)->poulsback_sleep_prepared ||
        to_drm_psb_private(dev)->poulsback_display_cycling)
        return -EBUSY;
    mock_display_users++;
    to_drm_psb_private(dev)->poulsback_display_users++;
    return 0;
}
static inline void gma_display_put(struct drm_device *dev)
{
    mock_display_users--;
    to_drm_psb_private(dev)->poulsback_display_users--;
}
static inline bool gma_power_begin(struct drm_device *dev, bool force)
{
    (void)dev, (void)force;
    if (mock_power_off)
        return false;
    mock_power_refs++;
    return true;
}
static inline void gma_power_end(struct drm_device *dev)
{
    (void)dev;
    mock_power_refs--;
}

/* The GTT: one slot handed out at a fixed 64 KiB-aligned offset; insert and
 * remove counted with the page they map. */
static int mock_gtt_slots, mock_gtt_inserted, mock_gtt_alloc_err;
static inline int psb_gtt_allocate_resource(struct drm_psb_private *p, struct resource *res,
                                            const char *name, resource_size_t size,
                                            resource_size_t align, bool stolen, u32 *offset)
{
    (void)stolen;
    if (mock_gtt_alloc_err)
        return mock_gtt_alloc_err;
    res->start = p->gtt_mem->start + ((0x291000 + align - 1) & ~(align - 1));
    res->parent = p->gtt_mem;
    res->end = res->start + size - 1;
    res->name = name;
    *offset = (u32)(res->start - p->gtt_mem->start);
    mock_gtt_slots++;
    return 0;
}
/* poulsback_display_gtt_store (poulsback_display.c): the register page's one
 * word, refused (-ESTALE, nothing stored) when the case's source loss arrives
 * in its gated group. */
static int mock_gtt_store_err;
/* Bits an entry reads back wrong. */
static u32 mock_gtt_flip;
#define PSB_MMU_CACHED_MEMORY 1
static inline u32 psb_gtt_mask_pte(u32 pfn, int type)
{
    return pfn << 12 | 1 | (type & PSB_MMU_CACHED_MEMORY ? 8 : 0);
}
static inline int poulsback_display_gtt_store(struct drm_device *dev, u64 epoch, u32 tolerated,
                                              const struct resource *res, struct page **pages,
                                              u32 *stored)
{
    struct drm_psb_private *p = to_drm_psb_private(dev);
    (void)epoch, (void)tolerated;
    if (stored)
        *stored = 0;
    if (mock_gtt_store_err)
        return mock_gtt_store_err;
    /* Stored again, a page is still one. */
    mock_gtt_inserted += !!pages - !!p->gtt_map[(res->start - p->gtt_mem->start) >> 12];
    mock_ovadd_unmapped += !pages && mock_pending;
    p->gtt_map[(res->start - p->gtt_mem->start) >> 12] =
        pages ? psb_gtt_mask_pte(page_to_pfn(*pages), PSB_MMU_CACHED_MEMORY) ^ mock_gtt_flip : 0;
    if (stored)
        *stored = 1;
    return 0;
}

/* poulsback_overlay_master_drop: every CRTC off through the case's
 * mock_disable_all (EDEADLK once on request). The island cycle's register
 * reads and writes (PSB_RVDC32/WVDC32) go to mock_regs outside the overlay's
 * admission rules; PCI config words, the HDMI unit's gate and the IRQ
 * handler's wait are recorded in mock_cycle_log in order. */
static int (*mock_disable_all)(struct drm_device *);
static int mock_disable_deadlk, mock_hdmi_busy, mock_pci_err;
static bool mock_q550 = true;
static u16 mock_gmch, mock_gmch_sticky;
static char mock_cycle_log[64];
static void mock_cycle_note(char c)
{
    size_t n = strlen(mock_cycle_log);
    if (n + 1 < sizeof(mock_cycle_log))
        mock_cycle_log[n] = c, mock_cycle_log[n + 1] = 0;
}
#define drm_for_each_crtc(crtc, dev)                                                               \
    for (unsigned mock_ci = 0;                                                                     \
         mock_ci < 2 && ((crtc) = to_drm_psb_private(dev)->pipe_to_crtc_mapping[mock_ci], true);   \
         mock_ci++)
static inline int drm_atomic_helper_disable_all(struct drm_device *dev,
                                                struct drm_modeset_acquire_ctx *ctx)
{
    ctx->locks++;
    if (mock_disable_deadlk) {
        mock_disable_deadlk--;
        return -EDEADLK;
    }
    return mock_disable_all ? mock_disable_all(dev) : 0;
}
static inline bool oaktrail_sleep_supported(struct drm_device *dev)
{
    (void)dev;
    return mock_q550;
}
#define PSB_RVDC32(off) ((u32 *)dev_priv->vdc_reg)[(off) / 4]
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define U16_MAX 0xffff
#define _PSB_IRQ_SGX_FLAG (1u << 18)
#define _PSB_IRQ_MSVDX_FLAG (1u << 19)
#define PSB_INT_ENABLE_R 0x20a0
#define PSB_INT_MASK_R 0x20a8
/* The interrupt mask is written before the enables, as their inverse. */
static inline void mock_vdc_write(u32 *regs, u32 value, u32 off)
{
    if (off == PSB_INT_ENABLE_R)
        assert(regs[PSB_INT_MASK_R / 4] == ~value);
    regs[off / 4] = value;
}
#define PSB_WVDC32(v, off) mock_vdc_write(dev_priv->vdc_reg, v, off)
#define PSB_INT_IDENTITY_R 0x20a4
#define PSB_PGETBL_CTL 0x2020
#define _PSB_PGETBL_ENABLED 1u
#define PSB_GMCH_CTRL 0x52
#define _PSB_GMCH_ENABLED 4u
#define PP_STATUS 0x61200
#define PP_CYCLE_DELAY_ACTIVE (1u << 27)
#define PIPE_LEGACY_BLC_EVENT_ENABLE (1u << 22)
#define current ((void *)&mock_cycle_log)
struct pci_dev {
    int irq;
};
static struct pci_dev mock_pci = {.irq = 9};
#define to_pci_dev(d) ((void)(d), &mock_pci)
static inline int pci_read_config_word(struct pci_dev *pci, int where, u16 *v)
{
    (void)pci, (void)where;
    mock_cycle_note('g');
    *v = mock_gmch;
    return mock_pci_err;
}
static inline int pci_write_config_word(struct pci_dev *pci, int where, u16 v)
{
    (void)pci, (void)where;
    mock_cycle_note('G');
    /* mock_gmch_sticky: another bit of the word lands wrong. */
    mock_gmch = mock_gmch_sticky ? v ^ 0x10 : v;
    return mock_pci_err;
}
/* The Oak Trail island steps the cycle calls (the case's models). */
static int oaktrail_sleep_blank(struct drm_device *dev);
static int oaktrail_display_island(struct drm_device *dev, bool on);
/* Counted when the islands' lock is not held: the graphics island may be off. */
static int mock_service_unlocked;
static inline void poulsback_sgx_service(struct drm_device *dev)
{
    mock_cycle_note('v');
    if (!to_drm_psb_private(dev)->poulsback_island_lock.held)
        mock_service_unlocked++;
}
/* The video's route service (poulsback_video_route_opened), logged 'm'. */
void poulsback_video_route_opened(struct drm_device *dev)
{
    mock_cycle_note('m');
    if (!to_drm_psb_private(dev)->poulsback_island_lock.held)
        mock_service_unlocked++;
}
static inline void synchronize_irq(int irq)
{
    (void)irq;
    mock_cycle_note('i');
}
/* A GEM fault waiting for the display cycle: woken only once the gate opened
 * or the island's state became unknown (the barrier is the caller's). */
static bool mock_cycle_woken;
#define smp_mb() __sync_synchronize()
static inline void wake_up_var(void *var)
{
    struct drm_psb_private *p =
        container_of(var, struct drm_psb_private, poulsback_display_cycling);
    if (!p->poulsback_display_cycling || p->poulsback_display_island_unknown)
        mock_cycle_woken = true;
}
/* A brightness request (logged 'a') or probe ('p') while the display gate is still closed would
 * be refused: counted. */
static int mock_reopen_gated;
static inline void psb_intel_opregion_asle_resume(struct drm_device *dev)
{
    if (to_drm_psb_private(dev)->poulsback_display_cycling)
        mock_reopen_gated++;
    mock_cycle_note('a');
}
static inline void poulsback_hdmi_reprobe(struct drm_device *dev)
{
    if (to_drm_psb_private(dev)->poulsback_display_cycling)
        mock_reopen_gated++;
    mock_cycle_note('p');
}
static inline int poulsback_hdmi_cycle(struct drm_device *dev, bool begin)
{
    (void)dev;
    if (begin && mock_hdmi_busy)
        return -EBUSY;
    mock_cycle_note(begin ? 'H' : 'h');
    return 0;
}

#endif
