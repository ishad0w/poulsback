// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* GEM BOs and PRIME (kernel/gem/poulsback_bo.c) with the real per-file
 * address space (kernel/memory/poulsback_vm.c), on CPU stand-ins (gem-mocks/
 * over vm-mocks/) for the GEM core, dma-bufs as fds, page attributes and the
 * module reference. BO_CREATE and BO_INFO refuse every bad field with their
 * errno; a fault injected into each step of BO_CREATE unwinds; an export
 * imported into another file maps there, a gma500 dumb object's export
 * imports as itself on this device only, foreign and non-BO buffers are
 * refused; a job's hold keeps its mapping past the last handle; faults index
 * the BO from its fake offset. BO_CODE_WRITE stores into a CODE BO only what it checked, page by
 * page, from one copy of the client's words. A random sequence of those operations
 * keeps, after every step, each BO's reference count equal to its holders,
 * a mapping in exactly the files that hold it, and the budget equal to the
 * live BOs, and hands everything back at the end. The metrics lines name the budget, the display
 * reserve and each account's bytes. CPU evidence only. */
#include "gem_kernel_mocks.h"

#include <stdarg.h>
#include <stdio.h>

/* Every kzalloc/kfree of the BO and VM code, counted (the stand-ins' own
 * dma-bufs are counted apart). */
static unsigned heap_live;
static struct gem_fault heap_fault;
static void *heap_zalloc(size_t size, unsigned gfp)
{
    void *p;
    if (gem_fail(&heap_fault))
        return NULL;
    p = kzalloc(size, gfp);
    heap_live += p != NULL;
    return p;
}
static void heap_free(const void *p)
{
    heap_live -= p != NULL;
    kfree(p);
}
#define kzalloc(size, gfp) heap_zalloc(size, gfp)
#define kfree(p) heap_free(p)
#define kmalloc(size, gfp) heap_zalloc(size, gfp)

/* Logged error sites and quiet refusals, counted apart (both are the bare
 * errno outside the kernel). */
static unsigned errsite_hits, refuse_hits;
#include "../../kernel/debug/poulsback_errsite.h"
#undef POULSBACK_ERRSITE
#undef POULSBACK_REFUSE
#define POULSBACK_ERRSITE(err) (errsite_hits++, (err))
#define POULSBACK_REFUSE(err) (refuse_hits++, (err))

/* The text of poulsback_bo_metrics. */
static char metrics_text[2048];
__attribute__((format(printf, 1, 2))) static void metrics_print(const char *fmt, ...)
{
    const size_t used = strlen(metrics_text);
    va_list args;
    va_start(args, fmt);
    vsnprintf(metrics_text + used, sizeof(metrics_text) - used, fmt, args);
    va_end(args);
}
#define seq_printf(m, ...) ((void)(m), metrics_print(__VA_ARGS__))

/* The RAM the kernel manages: the Dell's MemTotal (1011756 KiB) unless a test sets another. */
static unsigned long mock_totalram = 1011756UL * 1024 / PAGE_SIZE;
#define totalram_pages() mock_totalram
/* The display wait: the hook may unpin (the condition then holds), signal
 * (gem_signal: -ERESTARTSYS) or move the clock; else it times out. Here, not
 * in gem_kernel_mocks.h: the engine suite has its own clock. */
typedef long long s64;
static bool gem_signal;
static long gem_wait_timeout;
#define ERESTARTSYS 512
#define MAX_SCHEDULE_TIMEOUT __LONG_MAX__
#define wait_event_interruptible_timeout(wq, cond, timeout)                                        \
    (gem_waits++, gem_wait_timeout = (timeout), gem_wait_hook ? gem_wait_hook() : (void)0,         \
     gem_signal ? (long)-ERESTARTSYS                                                               \
     : (cond)   ? (gem_waits_met++, 1L)                                                            \
                : 0L)
static u64 gem_now, gem_clock_step; /* the step: what each read moves the clock on by */
static unsigned gem_clock_reads;
static u64 ktime_get_ns(void)
{
    const u64 now = gem_now;
    gem_clock_reads++;
    gem_now += gem_clock_step;
    return now;
}
/* The debug mask's flags, and the last line printed. */
bool poulsback_debug_metrics_active, poulsback_debug_engine_active;
static unsigned gem_prints;
static char gem_print[160];
#define KERN_NOTICE ""
#define printk_ratelimited(...)                                                                    \
    (gem_prints++, (void)snprintf(gem_print, sizeof(gem_print), __VA_ARGS__))
#define max_t(type, a, b) ((type)(a) > (type)(b) ? (type)(a) : (type)(b))
/* One jiffy a millisecond. */
#define nsecs_to_jiffies64(ns) ((u64)(ns) / 1000000)
#define __user
/* User memory is this process's: a copy fails when gem_copy_fault says so, and the hook runs after
 * each copy, as another thread of the client may then change what was copied. */
static struct gem_fault gem_copy_fault;
static unsigned gem_copies;
static void (*gem_after_copy)(void);
#define u64_to_user_ptr(x) ((const void *)(uintptr_t)(x))
static unsigned long copy_from_user(void *to, const void *from, unsigned long n)
{
    gem_copies++;
    if (gem_fail(&gem_copy_fault))
        return n;
    memcpy(to, from, n);
    if (gem_after_copy)
        gem_after_copy();
    return 0;
}
#define wmb() ((void)0)
#include "../../kernel/gem/poulsback_bo.c"
#include "../../kernel/memory/poulsback_vm.c"

#include <stdio.h>
#include <stdlib.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "bo check %u line %d: %s\n", checks, __LINE__, #x);                    \
        }                                                                                          \
    } while (0)

struct poulsback_vm *poulsback_file_vm(struct drm_file *file)
{
    return file->vm;
}

static struct poulsback_code_page code_page;
struct poulsback_code_page *poulsback_file_code_page(struct drm_file *file)
{
    (void)file;
    return &code_page;
}

static struct drm_device dev, other_dev;
/* The device's core: the code check takes its instruction set from here. */
static struct poulsback_gpu gem_gpu = {.code = &poulsback_code_sgx535,
                                       .code_banks = {.windows = 6},
                                       .layout = &poulsback_vm_sgx535,
                                       .twod = true};
const struct poulsback_gpu *poulsback_sgx_gpu(struct drm_device *drm)
{
    CHECK(drm == &dev);
    return &gem_gpu;
}
#define FILES 3
static struct drm_file files[FILES];
static struct drm_master masters[FILES];

static void set_master(struct drm_file *file)
{
    mutex_lock(&dev.master_mutex);
    if (file) {
        file->master = &masters[file - files];
        file->is_master = true;
    }
    dev.master = file ? file->master : NULL;
    mutex_unlock(&dev.master_mutex);
}

static struct poulsback_bo_create create_args(u32 cls, u64 size, u32 flags)
{
    struct poulsback_bo_create a = {
        .abi = POULSBACK_BO_ABI, .flags = flags, .bo_class = cls, .size = size};
    return a;
}

static int create(struct drm_device *d, struct drm_file *f, u32 cls, u64 size, u32 flags,
                  u32 *handle)
{
    struct poulsback_bo_create a = create_args(cls, size, flags);
    int ret = poulsback_bo_create_ioctl(d, &a, f);
    if (!ret)
        *handle = a.handle;
    return ret;
}

static struct poulsback_bo *handle_bo(struct drm_file *f, u32 h)
{
    return h && h < GEM_HANDLES ? to_bo(f->object_idr.slot[h]) : NULL;
}

/* gma500's stolen-backed objects: kernel/gma500's psb_gem_export refuses them,
 * so DRM's handle_to_fd stops before any fd. */
static struct dma_buf *gma500_stolen_export(struct drm_gem_object *obj, int flags)
{
    (void)obj, (void)flags;
    return ERR_PTR(-EOPNOTSUPP);
}

/* gma500's page-backed (dumb) objects: psb_gem_export hands them to
 * poulsback_prime_export_legacy; a dma-buf map reaches psb_gem_mmap (its
 * refusals run in the display-modeset fixture), here a recorder. */
static bool legacy_freed;
static unsigned long legacy_mmap_pgoff;
static void legacy_free(struct drm_gem_object *obj)
{
    drm_gem_object_release(obj);
    legacy_freed = true;
}
static int legacy_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    (void)obj;
    legacy_mmap_pgoff = vma->vm_pgoff;
    return -EINVAL;
}
static const struct drm_gem_object_funcs legacy_funcs = {
    .free = legacy_free, .export = poulsback_prime_export_legacy, .mmap = legacy_mmap};

/* Nothing held: no BO, page, mapping, module reference, charge, fd or device section. */
static unsigned base_pages, base_heap, base_kv;
static void check_clean(int line)
{
    bool clean;
    gem_rcu_grace();
    clean = gem_objects_live == 0 && gem_dev_entered == 0 && gem_module.refs == 0 &&
            list_empty(&bo_list) && bo_total_bytes == 0 && bo_display_bytes == 0 &&
            gem_wc_pages == 0 && gem_bufs_live == 0 && mock_pages_live == base_pages &&
            heap_live == base_heap && mock_kv_live == base_kv;
    for (u32 c = 0; c <= BO_ACCOUNT_SCENE; c++)
        clean = clean && !bo_account_bytes[c] && !bo_account_charges[c];
    checks++;
    if (!clean) {
        failures++;
        fprintf(
            stderr,
            "bo clean line %d: objects %u entered %u module %d total %llu wc %u bufs %u pages %u/%u "
            "heap %u/%u kv %u/%u\n",
            line, gem_objects_live, gem_dev_entered, gem_module.refs,
            (unsigned long long)bo_total_bytes, gem_wc_pages, gem_bufs_live, mock_pages_live,
            base_pages, heap_live, base_heap, mock_kv_live, base_kv);
    }
}
#define CHECK_CLEAN() check_clean(__LINE__)

/* Jobs' holds (poulsback_bo_resolve) and display pins the test keeps. */
#define HOLDS 64
static struct hold {
    struct drm_gem_object *obj;
    struct poulsback_vm *vm;
} holds[HOLDS];
static unsigned hold_count;
static struct drm_gem_object *pins[HOLDS];
static unsigned pin_count;

/* Each BO's references are its holders': handles in every file, dma-bufs,
 * job holds and display pins; its mapping in a file exists exactly while that
 * file holds a handle or a job of it holds the BO; the budget is the live
 * BOs. */
static void check_ledger(int line)
{
    struct poulsback_bo *bo;
    u64 total = 0, display = 0;
    bool ok = true;
    struct poulsback_vm *vms[FILES + HOLDS];
    unsigned nvms = 0;
    for (int f = 0; f < FILES; f++)
        vms[nvms++] = files[f].vm;
    for (unsigned i = 0; i < hold_count; i++) {
        unsigned k = 0;
        while (k < nvms && vms[k] != holds[i].vm)
            k++;
        if (k == nvms)
            vms[nvms++] = holds[i].vm; /* a closed file's, held by its jobs */
    }
    /* Each address space: its file's reference (while open) and its jobs'. */
    for (unsigned k = 0; k < nvms; k++) {
        u32 refs = k < FILES;
        for (unsigned i = 0; i < hold_count; i++)
            refs += holds[i].vm == vms[k];
        ok = ok && kref_read(&vms[k]->ref) == refs;
    }
    list_for_each_entry(bo, &bo_list, link)
    {
        u32 refs = 0, jobs = 0;
        total += bo->base.size;
        if (bo->display_budget)
            display += bo->base.size;
        for (unsigned k = 0; k < nvms; k++) {
            u32 handles = 0, file_jobs = 0;
            struct bo_mapping *m;
            for (int h = 0; k < FILES && h < GEM_HANDLES; h++)
                handles += files[k].object_idr.slot[h] == &bo->base;
            for (unsigned i = 0; i < hold_count; i++)
                file_jobs += holds[i].obj == &bo->base && holds[i].vm == vms[k];
            m = bo_mapping(bo, vms[k]);
            ok = ok && (m != NULL) == (handles || file_jobs);
            ok = ok && (!m || (m->use.handles == handles && m->use.jobs == file_jobs));
            refs += handles + file_jobs;
            jobs += file_jobs;
        }
        for (int fd = 0; fd < GEM_FDS; fd++)
            refs += gem_fds[fd] && gem_fds[fd]->priv == &bo->base;
        for (unsigned i = 0; i < pin_count; i++)
            refs += pins[i] == &bo->base;
        ok = ok && kref_read(&bo->base.refcount) == refs && (u32)atomic_read(&bo->jobs) == jobs;
    }
    ok = ok && total == bo_total_bytes && display == bo_display_bytes;
    checks++;
    if (!ok) {
        failures++;
        fprintf(stderr, "bo ledger line %d\n", line);
    }
}
#define CHECK_LEDGER() check_ledger(__LINE__)

static int info(struct drm_file *f, u32 h, struct poulsback_bo_info *out)
{
    struct poulsback_bo_info a = {.abi = POULSBACK_BO_ABI, .handle = h};
    int ret = poulsback_bo_info_ioctl(&dev, &a, f);
    *out = a;
    return ret;
}

/* free_job's part here (poulsback_job_release): the BO's hold, then the
 * job's reference on its address space, which may be the last. */
static void job_free(struct hold *hold)
{
    poulsback_bo_release(hold->obj, hold->vm);
    poulsback_vm_put(hold->vm);
}

/* A file's close: DRM deletes its handles, then postclose kills its jobs'
 * entities (their jobs are freed later, as each finishes or is killed) and
 * drops the file's address space; the slot reopens as a new file. */
static void file_close(struct drm_file *f)
{
    for (u32 h = 1; h < GEM_HANDLES; h++)
        if (f->object_idr.slot[h])
            drm_gem_handle_delete(f, h);
    if (f->is_master && dev.master == f->master)
        set_master(NULL);
    f->master = NULL;
    f->is_master = false;
    poulsback_vm_put(f->vm);
    f->vm = poulsback_vm_create(&gem_gpu);
    if (!f->vm)
        abort();
}

static void release_all(void)
{
    while (pin_count)
        poulsback_bo_display_unpin(pins[--pin_count]);
    while (hold_count) {
        hold_count--;
        job_free(&holds[hold_count]);
    }
    for (int fd = 0; fd < GEM_FDS; fd++)
        if (gem_fds[fd])
            close_fd(fd);
    for (int f = 0; f < FILES; f++)
        for (u32 h = 1; h < GEM_HANDLES; h++)
            if (files[f].object_idr.slot[h])
                drm_gem_handle_delete(&files[f], h);
}

static int expected_create(u32 cls, u64 size, u32 flags)
{
    u64 rounded, alignment;
    switch (poulsback_vm_check_bo(cls, size, &rounded, &alignment)) {
    case POULSBACK_VM_OK:
        break;
    case POULSBACK_VM_TOO_BIG:
        return -E2BIG;
    default:
        return -EINVAL;
    }
    if ((flags & POULSBACK_BO_SCANOUT) &&
        (!(flags & POULSBACK_BO_CPU_WC) || !poulsback_vm_scanout_ok(cls, rounded)))
        return -EINVAL;
    if (cls == POULSBACK_BO_CLASS_CODE && !(flags & POULSBACK_BO_CPU_WC))
        return -EINVAL;
    return 0;
}

static void test_create_rows(void)
{
    static const u64 sizes[] = {0,        1,         PAGE_SIZE,       PAGE_SIZE + 1, 3 * PAGE_SIZE,
                                1u << 20, 16u << 20, (16u << 20) + 1, 64u << 20,     1ull << 32,
                                ~0ull};
    struct poulsback_bo_create a;
    u32 h = 0;
    /* One row per field. */
    a = create_args(0, PAGE_SIZE, 0);
    a.abi = 2;
    CHECK(poulsback_bo_create_ioctl(&dev, &a, &files[0]) == -EINVAL);
    for (u32 bit = 8; bit; bit <<= 1) {
        a = create_args(0, PAGE_SIZE, bit);
        CHECK(poulsback_bo_create_ioctl(&dev, &a, &files[0]) == -EINVAL);
    }
    a = create_args(0, PAGE_SIZE, 0);
    a.handle = 1;
    CHECK(poulsback_bo_create_ioctl(&dev, &a, &files[0]) == -EINVAL);
    a = create_args(0, PAGE_SIZE, 0);
    a.gpu_va = 1;
    CHECK(poulsback_bo_create_ioctl(&dev, &a, &files[0]) == -EINVAL);
    a = create_args(0, PAGE_SIZE, 0);
    a.mmap_offset = 1;
    CHECK(poulsback_bo_create_ioctl(&dev, &a, &files[0]) == -EINVAL);
    for (u32 i = 0; i < ARRAY_SIZE(a.reserved); i++) {
        a = create_args(0, PAGE_SIZE, 0);
        a.reserved[i] = 1;
        CHECK(poulsback_bo_create_ioctl(&dev, &a, &files[0]) == -EINVAL);
    }
    CHECK_CLEAN();
    /* Every class, size and flag combination against the layout's rules. */
    for (u32 cls = 0; cls <= POULSBACK_VM_CLASSES; cls++)
        for (u32 s = 0; s < ARRAY_SIZE(sizes); s++)
            for (u32 flags = 0; flags < 8; flags++) {
                int want = expected_create(cls, sizes[s], flags), ret;
                if (!want && sizes[s] > (16u << 20))
                    continue; /* real pages: the budget rows cover big sizes */
                ret = create(&dev, &files[0], cls, sizes[s], flags, &h);
                CHECK(ret == want);
                if (!ret) {
                    struct poulsback_bo_info out;
                    u64 start, end;
                    CHECK(info(&files[0], h, &out) == 0);
                    poulsback_vm_class_range(cls, &start, &end);
                    CHECK(out.gpu_va >= start && out.gpu_va + out.size <= end);
                    CHECK(out.flags == (flags & ~POULSBACK_BO_NO_WAIT) && out.bo_class == cls &&
                          out.size >= sizes[s]);
                    CHECK(gem_wc_pages ==
                          ((flags & POULSBACK_BO_CPU_WC) ? out.size >> PAGE_SHIFT : 0));
                    CHECK(poulsback_bo_cpu_wb(&handle_bo(&files[0], h)->base) ==
                          !(flags & POULSBACK_BO_CPU_WC));
                    CHECK_LEDGER();
                    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
                }
                CHECK_CLEAN();
            }
    /* No device, no address space. */
    gem_unplugged = true;
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h) == -ENODEV);
    gem_unplugged = false;
    {
        struct drm_file nofile = {0};
        CHECK(create(&dev, &nofile, 0, PAGE_SIZE, 0, &h) == -ENODEV);
    }
    gem_module_gone = true;
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h) == -ENODEV);
    gem_module_gone = false;
    CHECK_CLEAN();
}

/* A fault at each step of BO_CREATE: its errno, nothing left behind. */
static void test_create_faults(bool display)
{
    struct {
        struct gem_fault *knob;
        unsigned max;
    } knobs[] = {
        {&gem_pages_fault, 1},  {&gem_wc_fault, 1}, {&gem_offset_fault, 1},
        {&gem_handle_fault, 1}, {&heap_fault, 8},
    };
    u32 h = 0;
    set_master(display ? &files[0] : NULL);
    for (u32 k = 0; k < ARRAY_SIZE(knobs); k++)
        for (unsigned n = 1; n <= knobs[k].max; n++) {
            int ret;
            knobs[k].knob->in = n;
            knobs[k].knob->error = -ENOMEM;
            ret = create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, 4 * PAGE_SIZE,
                         POULSBACK_BO_CPU_WC | (display ? POULSBACK_BO_SCANOUT : 0), &h);
            CHECK(ret == (knobs[k].knob->in ? 0 : -ENOMEM));
            knobs[k].knob->in = 0;
            if (!ret)
                drm_gem_handle_delete(&files[0], h);
            CHECK_CLEAN();
        }
    set_master(NULL);
    /* Each page allocation (the BO's and the address space's tables). */
    for (unsigned n = 1; n <= 8; n++) {
        int ret;
        mock_page_fail_in = n;
        ret = create(&dev, &files[1], POULSBACK_BO_CLASS_DEPTH, 4 * PAGE_SIZE, 0, &h);
        CHECK(ret == (mock_page_fail_in ? 0 : -ENOMEM));
        mock_page_fail_in = 0;
        if (!ret)
            drm_gem_handle_delete(&files[1], h);
        CHECK_CLEAN();
    }
}

/* The budget: a charge over it is -ENOSPC; it waits only while job-held BOs
 * could make room. */
static void test_budget(void)
{
    u32 h = 0, h2 = 0;
    u64 room = 8 * PAGE_SIZE;
    struct drm_gem_object *obj;
    u64 va, size;
    u32 refusals;
    unsigned sites, refused;
    CHECK(poulsback_bo_charge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES - room) == 0);
    CHECK(create(&dev, &files[0], 0, room + PAGE_SIZE, 0, &h) == -ENOSPC);
    CHECK(gem_waits == 0);
    CHECK(create(&dev, &files[0], 0, room, 0, &h) == 0);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h2) == -ENOSPC);
    CHECK(gem_waits == 0);
    /* A job alone holds the BO: the charge waits for it (and times out). */
    CHECK(poulsback_bo_resolve(&files[0], h, &obj, &va, &size) == 0);
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h2) == -ENOSPC);
    CHECK(gem_waits == 1 && bo_reclaim_waits == 1 && bo_reclaim_fits == 0);
    /* NO_WAIT: the same charge is refused at once and quietly (asked for, so
     * no error site); scene charges still wait and log their refusal. */
    refusals = bo_refusals;
    sites = errsite_hits;
    refused = refuse_hits;
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, POULSBACK_BO_NO_WAIT, &h2) == -ENOSPC);
    CHECK(gem_waits == 1 && bo_reclaim_waits == 1 && bo_refusals == refusals + 1);
    CHECK(errsite_hits == sites && refuse_hits == refused + 1);
    CHECK(poulsback_bo_charge(PAGE_SIZE) == -ENOSPC);
    CHECK(gem_waits == 2 && bo_reclaim_waits == 2);
    CHECK(errsite_hits == sites + 1 && refuse_hits == refused + 1);
    /* A job an SGX recovery retained holds it for good: no charge waits for it. */
    poulsback_bo_retain(obj);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h2) == -ENOSPC);
    CHECK(gem_waits == 2 && bo_reclaim_waits == 2);
    atomic_inc(&to_bo(obj)->jobs); /* the test's own release below */
    /* After the loss nothing waits. */
    poulsback_bo_release(obj, files[0].vm);
    poulsback_bo_uncharge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES - room);
    CHECK_CLEAN();
    /* Scene bytes only jobs hold count as reclaimable too. */
    CHECK(poulsback_bo_charge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES) == 0);
    poulsback_bo_scene_jobs_only(PAGE_SIZE, true);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h) == -ENOSPC);
    CHECK(gem_waits == 3);
    CHECK(create(&dev, &files[0], 0, 2 * PAGE_SIZE, 0, &h) == -ENOSPC);
    CHECK(gem_waits == 3);
    poulsback_bo_scene_jobs_only(PAGE_SIZE, false);
    poulsback_bo_uncharge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES);
    CHECK_CLEAN();
}

/* The loss while a charge sleeps for job-held backing wakes it, and it
 * returns -ENOSPC at once instead of after BO_RECLAIM_MS. */
static void freeze_while_waiting(void)
{
    gem_wait_hook = NULL;
    poulsback_bo_freeze();
}
static void test_budget_loss_wakes(void)
{
    u32 h = 0, h2 = 0;
    u64 room = 8 * PAGE_SIZE;
    struct drm_gem_object *obj;
    u64 va, size;
    unsigned waits = gem_waits, met = gem_waits_met, wakes = gem_wakes;
    CHECK(poulsback_bo_charge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES - room) == 0);
    CHECK(create(&dev, &files[0], 0, room, 0, &h) == 0);
    CHECK(poulsback_bo_resolve(&files[0], h, &obj, &va, &size) == 0);
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    wakes = gem_wakes;
    gem_wait_hook = freeze_while_waiting;
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h2) == -ENOSPC);
    CHECK(!gem_wait_hook && gem_waits == waits + 1 && gem_waits_met == met + 1 &&
          gem_wakes == wakes + 1);
    vm_frozen = false;
    poulsback_bo_release(obj, files[0].vm);
    poulsback_bo_uncharge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES - room);
    CHECK_CLEAN();
}

/* The ordinary end of that wait: the job that held the backing is released
 * while the create sleeps, and the create then fits. */
static struct drm_gem_object *wait_obj;
static void release_while_waiting(void)
{
    gem_wait_hook = NULL;
    poulsback_bo_release(wait_obj, files[0].vm);
}
static void test_budget_release_wakes(void)
{
    u32 h = 0, h2 = 0;
    u64 room = 8 * PAGE_SIZE;
    u64 va, size;
    unsigned waits = gem_waits, met = gem_waits_met, wakes;
    u32 reclaims = bo_reclaim_waits, fits = bo_reclaim_fits, refusals = bo_refusals;
    CHECK(poulsback_bo_charge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES - room) == 0);
    CHECK(create(&dev, &files[0], 0, room, 0, &h) == 0);
    CHECK(poulsback_bo_resolve(&files[0], h, &wait_obj, &va, &size) == 0);
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    wakes = gem_wakes;
    gem_wait_hook = release_while_waiting;
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h2) == 0);
    CHECK(!gem_wait_hook && gem_waits == waits + 1 && gem_waits_met == met + 1 &&
          gem_wakes == wakes + 1);
    CHECK(bo_reclaim_waits == reclaims + 1 && bo_reclaim_fits == fits + 1 &&
          bo_refusals == refusals);
    CHECK(drm_gem_handle_delete(&files[0], h2) == 0);
    poulsback_bo_uncharge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES - room);
    CHECK_CLEAN();
}

/* A job release that lands between the failed charge and the reclaim
 * check has already made room: the charge takes it at once instead of
 * waiting for a further release and refusing with room left. */
static struct drm_gem_object *race_obj;
static unsigned race_account_locks;
static void release_before_reclaim(struct mutex *m)
{
    if (m != &bo_account_lock || ++race_account_locks < 2)
        return;
    mock_mutex_hook = NULL;
    poulsback_bo_release(race_obj, files[0].vm);
}
static void test_budget_release_race(void)
{
    u32 h = 0, h2 = 0;
    u64 room = 8 * PAGE_SIZE;
    u64 va, size;
    unsigned waits = gem_waits;
    CHECK(poulsback_bo_charge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES - room) == 0);
    CHECK(create(&dev, &files[0], 0, room, 0, &h) == 0);
    CHECK(poulsback_bo_resolve(&files[0], h, &race_obj, &va, &size) == 0);
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    race_account_locks = 0;
    mock_mutex_hook = release_before_reclaim;
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h2) == 0);
    CHECK(!mock_mutex_hook && gem_waits <= waits + 1);
    CHECK(drm_gem_handle_delete(&files[0], h2) == 0);
    poulsback_bo_uncharge(BO_TOTAL_BYTES - BO_DISPLAY_BYTES - room);
    CHECK_CLEAN();
}

/* A create whose published handle another thread of the file closed,
 * and reused for its own create, fails without closing that object's handle. */
static u32 race_handle;
static void close_and_reuse(struct drm_file *f, u32 h)
{
    gem_after_handle_create = NULL;
    CHECK(drm_gem_handle_delete(f, h) == 0);
    CHECK(create(&dev, f, POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE, 0, &race_handle) == 0);
    CHECK(race_handle == h);
}
static void test_create_race(void)
{
    u32 h = 0;
    gem_after_handle_create = close_and_reuse;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE, 0, &h) == -ENOENT);
    CHECK(!gem_after_handle_create && handle_bo(&files[0], race_handle));
    CHECK(drm_gem_handle_delete(&files[0], race_handle) == 0);
    CHECK_CLEAN();
}

/* Whether BO_BUDGET answers LIMIT and ROOM. */
static bool budget_is(u64 limit, u64 room)
{
    struct poulsback_bo_budget a = {.abi = POULSBACK_BO_ABI};
    CHECK(poulsback_bo_budget_ioctl(&dev, &a, &files[0]) == 0 && a.abi == POULSBACK_BO_ABI);
    for (u32 i = 0; i < ARRAY_SIZE(a.reserved); i++)
        CHECK(!a.reserved[i]);
    return a.ordinary_bytes == limit && a.ordinary_free_bytes == room;
}

/* DRM_IOCTL_PB_BO_BUDGET: the largest charge that an idle machine admits outside the display's
 * reserve, the same whatever is in use, and the largest that is admitted now, whoever holds the
 * rest. Fields that are not zero on input are refused and nothing is written. */
static void test_budget_query(void)
{
    const u32 flags = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC;
    const unsigned long ram = mock_totalram;
    const u64 limit = BO_TOTAL_BYTES - BO_DISPLAY_BYTES, held = 100ULL << 20;
    struct poulsback_bo_budget a;
    u32 h = 0, shown = 0;
#define BUDGET_ROW(field, value)                                                                   \
    do {                                                                                           \
        a = (struct poulsback_bo_budget){.abi = POULSBACK_BO_ABI};                                 \
        a.field = (value);                                                                         \
        const struct poulsback_bo_budget in = a;                                                   \
        CHECK(poulsback_bo_budget_ioctl(&dev, &a, &files[0]) == -EINVAL);                          \
        CHECK(!memcmp(&a, &in, sizeof(a)));                                                        \
    } while (0)
    BUDGET_ROW(abi, 0);
    BUDGET_ROW(abi, POULSBACK_BO_ABI + 1);
    BUDGET_ROW(ordinary_bytes, 1);
    BUDGET_ROW(ordinary_bytes, 1ULL << 32);
    BUDGET_ROW(ordinary_free_bytes, 1);
    BUDGET_ROW(ordinary_free_bytes, 1ULL << 32);
    for (u32 i = 0; i < ARRAY_SIZE(a.reserved); i++)
        BUDGET_ROW(reserved[i], 1);
#undef BUDGET_ROW
    CHECK(budget_is(limit, limit));
    /* another file's buffer and a scene's charge; the display's reserve takes nothing from it */
    CHECK(create(&dev, &files[1], 0, PAGE_SIZE, 0, &h) == 0);
    CHECK(budget_is(limit, limit - PAGE_SIZE));
    CHECK(poulsback_bo_charge(held) == 0 && budget_is(limit, limit - PAGE_SIZE - held));
    set_master(&files[0]);
    CHECK(create(&dev, &files[0], 0, 4 * PAGE_SIZE, flags, &shown) == 0);
    CHECK(budget_is(limit, limit - PAGE_SIZE - held));
    CHECK(drm_gem_handle_delete(&files[0], shown) == 0);
    set_master(NULL);
    /* the room is what the next charge finds, to the page */
    CHECK(poulsback_bo_charge(limit - held) == -ENOSPC);
    CHECK(poulsback_bo_charge(limit - PAGE_SIZE - held) == 0 && budget_is(limit, 0));
    /* a third of 495 MiB, with more charged than that; a budget that the reserve takes whole */
    mock_totalram = (495UL << 20) / PAGE_SIZE;
    CHECK(budget_is((165ULL << 20) - BO_DISPLAY_BYTES, 0));
    poulsback_bo_uncharge(limit - PAGE_SIZE - held);
    CHECK(budget_is((165ULL << 20) - BO_DISPLAY_BYTES, (33ULL << 20) - PAGE_SIZE));
    mock_totalram = (90UL << 20) / PAGE_SIZE;
    poulsback_bo_uncharge(held);
    CHECK(budget_is(0, 0));
    mock_totalram = ram;
    CHECK(drm_gem_handle_delete(&files[1], h) == 0);
    CHECK_CLEAN();
}

/* Below 960 MiB of RAM the budget is a third of it (a 512 MiB unit's MemTotal of
 * about 495 MiB: 165 MiB), with the same refusals at its edge; a budget that
 * shrank below the charges (hot-remove) has no room and does not wrap. The
 * qualified units' RAM (the Dell's, the LOOX's) keeps 320 MiB. */
static void test_budget_small_ram(void)
{
    const unsigned long qualified = mock_totalram;
    const u64 room = 8 * PAGE_SIZE, budget = 165ULL << 20;
    const unsigned waits = gem_waits;
    struct drm_gem_object *obj;
    u64 va, size;
    u32 h = 0, h2 = 0;
    CHECK(bo_budget() == BO_TOTAL_BYTES);
    mock_totalram = 1011084UL * 1024 / PAGE_SIZE; /* the LOOX */
    CHECK(bo_budget() == BO_TOTAL_BYTES);
    mock_totalram = (960UL << 20) / PAGE_SIZE;
    CHECK(bo_budget() == BO_TOTAL_BYTES);
    mock_totalram = (957UL << 20) / PAGE_SIZE;
    CHECK(bo_budget() == 319ULL << 20);
    mock_totalram = (495UL << 20) / PAGE_SIZE;
    CHECK(bo_budget() == budget);
    CHECK(poulsback_bo_charge(budget - BO_DISPLAY_BYTES - room) == 0);
    CHECK(create(&dev, &files[0], 0, room + PAGE_SIZE, 0, &h) == -ENOSPC);
    CHECK(gem_waits == waits);
    CHECK(create(&dev, &files[0], 0, room, 0, &h) == 0);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, POULSBACK_BO_NO_WAIT, &h2) == -ENOSPC);
    /* A job alone holds the room's BO: at the budget's edge a charge waits for it. */
    CHECK(poulsback_bo_resolve(&files[0], h, &obj, &va, &size) == 0);
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h2) == -ENOSPC);
    CHECK(gem_waits == waits + 1);
    /* Halved below the charges: no room, no wrap, and releasing the job's BO
     * would not bring the charges under it, so nothing waits. */
    mock_totalram /= 2;
    CHECK(bo_budget() < bo_total_bytes && bo_room_locked(bo_budget()) == 0);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h2) == -ENOSPC);
    CHECK(gem_waits == waits + 1);
    poulsback_bo_release(obj, files[0].vm);
    poulsback_bo_uncharge(budget - BO_DISPLAY_BYTES - room);
    mock_totalram = qualified;
    CHECK_CLEAN();
}

/* The lines of a full ordinary budget (one scene charge) with one display page. */
static void check_metrics(u64 ordinary)
{
    char head[512], scene[128];
    struct seq_file m;
    metrics_text[0] = 0;
    poulsback_bo_metrics(&m);
    snprintf(head, sizeof(head), "bo.budget_bytes %llu\nbo.used_bytes %llu\n",
             (unsigned long long)BO_TOTAL_BYTES, (unsigned long long)(ordinary + PAGE_SIZE));
    CHECK(strncmp(metrics_text, head, strlen(head)) == 0);
    snprintf(head, sizeof(head),
             "\nbo.remaining_bytes %llu\nbo.display_reserve_bytes %llu\n"
             "bo.display_used_bytes 4096\nbo.ordinary_remaining_bytes 0\n",
             (unsigned long long)(BO_DISPLAY_BYTES - PAGE_SIZE),
             (unsigned long long)BO_DISPLAY_BYTES);
    CHECK(strstr(metrics_text, head) != NULL);
    snprintf(scene, sizeof(scene), "\nbo.scene.bytes %llu\nbo.scene.objects 1\n",
             (unsigned long long)ordinary);
    CHECK(strstr(metrics_text, "\nbo.general.bytes 4096\nbo.general.objects 1\n") &&
          strstr(metrics_text, "\nbo.2d.bytes 0\nbo.2d.objects 0\n") &&
          strstr(metrics_text, scene));
}

/* Display headroom belongs to the backing, not its handles or current master. */
static void test_display_budget(void)
{
    const u32 flags = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC;
    const u64 ordinary = BO_TOTAL_BYTES - BO_DISPLAY_BYTES;
    const unsigned waits = gem_waits;
    const unsigned long ram = mock_totalram;
    struct drm_gem_object *obj;
    u64 va, size;
    u32 h = 0, imported = 0, other = 0;
    int fd;

    CHECK(poulsback_bo_charge(ordinary) == 0);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, flags, &h) == -ENOSPC);
    set_master(&files[0]);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h) == -ENOSPC);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, flags, &h) == 0);
    CHECK(bo_display_bytes == PAGE_SIZE && bo_total_bytes == ordinary + PAGE_SIZE);
    check_metrics(ordinary);
    CHECK(create(&dev, &files[1], 0, PAGE_SIZE, flags, &other) == -ENOSPC);
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], h, 0, &fd) == 0);
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[1], fd, &imported) == 0);
    set_master(&files[1]);
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    CHECK(close_fd(fd) == 0);
    CHECK(bo_display_bytes == PAGE_SIZE && handle_bo(&files[1], imported)->display_budget);
    CHECK(poulsback_bo_resolve(&files[1], imported, &obj, &va, &size) == 0);
    CHECK(drm_gem_handle_delete(&files[1], imported) == 0);
    /* Releasing a display job restores reserved room, not ordinary capacity. */
    CHECK(!bo_reclaim_may_fit(PAGE_SIZE, false));
    CHECK(create(&dev, &files[1], 0, PAGE_SIZE, 0, &other) == -ENOSPC);
    CHECK(gem_waits == waits);
    poulsback_bo_release(obj, files[1].vm);
    CHECK(bo_display_bytes == 0);

    /* The reserve is usable, but never raises the total cap. */
    CHECK(create(&dev, &files[1], 0, POULSBACK_VM_SCANOUT_MAX_BYTES, flags, &h) == 0);
    CHECK(create(&dev, &files[1], 0, POULSBACK_VM_SCANOUT_MAX_BYTES, flags, &other) == 0);
    CHECK(bo_total_bytes == BO_TOTAL_BYTES && bo_display_bytes == BO_DISPLAY_BYTES);
    CHECK(create(&dev, &files[1], 0, PAGE_SIZE, flags, &imported) == -ENOSPC);
    CHECK(poulsback_bo_resolve(&files[1], h, &obj, &va, &size) == 0);
    CHECK(drm_gem_handle_delete(&files[1], h) == 0);
    CHECK(bo_reclaim_may_fit(PAGE_SIZE, true));
    CHECK(!bo_reclaim_may_fit(PAGE_SIZE, false));
    poulsback_bo_release(obj, files[1].vm);
    CHECK(drm_gem_handle_delete(&files[1], other) == 0);
    poulsback_bo_uncharge(ordinary);
    CHECK_CLEAN();

    /* If RAM shrinks below the reserve, only display charges can fit. */
    mock_totalram = 3;
    CHECK(bo_budget() == PAGE_SIZE);
    CHECK(poulsback_bo_charge(PAGE_SIZE) == -ENOSPC);
    CHECK(create(&dev, &files[1], 0, PAGE_SIZE, flags, &h) == 0);
    CHECK(create(&dev, &files[1], 0, PAGE_SIZE, flags, &other) == -ENOSPC);
    CHECK(drm_gem_handle_delete(&files[1], h) == 0);
    mock_totalram = ram;
    set_master(NULL);
    CHECK_CLEAN();
}

static void check_reserve_refused(struct drm_file *file, u32 flags)
{
    u32 h = 0;
    int ret = create(&dev, file, 0, PAGE_SIZE, flags, &h);
    CHECK(ret == -ENOSPC);
    if (!ret)
        drm_gem_handle_delete(file, h);
}

/* A lease keeps its master ancestry when its object set is emptied. */
static void test_display_owner(void)
{
    const u32 flags = POULSBACK_BO_CPU_WC | POULSBACK_BO_SCANOUT | POULSBACK_BO_NO_WAIT;
    const u64 ordinary = BO_TOTAL_BYTES - BO_DISPLAY_BYTES;
    struct drm_master lease = {.dev = &dev, .lessor = &masters[0]};
    u32 h = 0, shared = 0;
    int fd;

    set_master(&files[0]);
    files[1].master = dev.master;
    files[1].is_master = false;
    files[2].master = &lease;
    files[2].is_master = true;
    CHECK(drm_is_current_master(&files[0]));
    CHECK(!drm_is_current_master(&files[1]));
    CHECK(drm_is_current_master(&files[2]));

    /* Leases can still allocate from ordinary capacity. */
    CHECK(create(&dev, &files[2], 0, PAGE_SIZE, flags, &h) == 0);
    CHECK(!handle_bo(&files[2], h)->display_budget && bo_display_bytes == 0);
    CHECK(drm_gem_handle_delete(&files[2], h) == 0);
    CHECK(poulsback_bo_charge(ordinary) == 0);
    check_reserve_refused(&files[1], flags);
    check_reserve_refused(&files[2], flags);
    lease.lease_objects = 1;
    check_reserve_refused(&files[2], flags);
    lease.lease_objects = 0;
    CHECK(drm_is_current_master(&files[2]));
    check_reserve_refused(&files[2], POULSBACK_BO_NO_WAIT);
    check_reserve_refused(&files[2], flags);
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, flags, &h) == 0);
    CHECK(bo_display_bytes == PAGE_SIZE && bo_total_bytes == ordinary + PAGE_SIZE);

    /* Sharing eligible backing with a lease does not change its charge. */
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], h, 0, &fd) == 0);
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[2], fd, &shared) == 0);
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    CHECK(close_fd(fd) == 0);
    lease.lease_objects = 1;
    CHECK(handle_bo(&files[2], shared)->display_budget && bo_display_bytes == PAGE_SIZE);
    lease.lease_objects = 0;
    CHECK(handle_bo(&files[2], shared)->display_budget && bo_display_bytes == PAGE_SIZE);
    CHECK(drm_gem_handle_delete(&files[2], shared) == 0);
    poulsback_bo_uncharge(ordinary);
    set_master(NULL);
    for (int f = 0; f < FILES; f++) {
        files[f].master = NULL;
        files[f].is_master = false;
    }
    CHECK_CLEAN();
}

static void test_info_rows(void)
{
    struct poulsback_bo_info a, out = {0};
    static const struct drm_gem_object_funcs other_funcs = {.export = gma500_stolen_export};
    struct drm_gem_object other = {.funcs = &other_funcs};
    u32 h = 0;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_2D, 2 * PAGE_SIZE,
                 POULSBACK_BO_CPU_WC | POULSBACK_BO_SCANOUT, &h) == 0);
#define INFO_ROW(field, value)                                                                     \
    do {                                                                                           \
        memset(&a, 0, sizeof(a));                                                                  \
        a.abi = POULSBACK_BO_ABI;                                                                  \
        a.handle = h;                                                                              \
        a.field = (value);                                                                         \
        CHECK(poulsback_bo_info_ioctl(&dev, &a, &files[0]) == -EINVAL);                            \
    } while (0)
    INFO_ROW(abi, 0);
    INFO_ROW(flags, 1);
    INFO_ROW(bo_class, 1);
    INFO_ROW(size, 1);
    INFO_ROW(gpu_va, 1);
    INFO_ROW(mmap_offset, 1);
    for (u32 i = 0; i < ARRAY_SIZE(a.reserved); i++)
        INFO_ROW(reserved[i], 1);
#undef INFO_ROW
    CHECK(info(&files[0], 0, &out) == -ENOENT);
    CHECK(info(&files[0], GEM_HANDLES + 1, &out) == -ENOENT);
    CHECK(info(&files[1], h, &out) == -ENOENT);
    /* gma500's (stolen) object behind a handle: refused, its reference dropped. */
    kref_init(&other.refcount);
    files[0].object_idr.slot[GEM_HANDLES - 1] = &other;
    CHECK(info(&files[0], GEM_HANDLES - 1, &out) == -ENOENT);
    CHECK(kref_read(&other.refcount) == 1);
    {
        struct drm_gem_object *obj;
        u64 va, size;
        CHECK(poulsback_bo_resolve(&files[0], GEM_HANDLES - 1, &obj, &va, &size) == -ENOENT);
        CHECK(kref_read(&other.refcount) == 1);
        int fd;
        CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], GEM_HANDLES - 1, 0, &fd) == -EOPNOTSUPP);
        CHECK(kref_read(&other.refcount) == 1 && gem_bufs_live == 0);
    }
    files[0].object_idr.slot[GEM_HANDLES - 1] = NULL;
    CHECK(info(&files[0], h, &out) == 0);
    CHECK(out.size == 2 * PAGE_SIZE && out.bo_class == POULSBACK_BO_CLASS_2D &&
          out.flags == (POULSBACK_BO_CPU_WC | POULSBACK_BO_SCANOUT) && out.gpu_va &&
          out.mmap_offset == drm_vma_node_offset_addr(&handle_bo(&files[0], h)->base.vma_node));
    drm_gem_handle_delete(&files[0], h);
    CHECK_CLEAN();
}

/* The handle replaced by gma500's object just before DRM's export. */
static void other_free(struct drm_gem_object *obj)
{
    (void)obj;
}
static const struct drm_gem_object_funcs swap_funcs = {.free = other_free,
                                                       .export = gma500_stolen_export};
static struct drm_gem_object swap_obj = {.funcs = &swap_funcs};
static struct drm_gem_object *swapped;
static void swap_handle(struct drm_file *file, u32 handle)
{
    swapped = file->object_idr.slot[handle];
    file->object_idr.slot[handle] = &swap_obj;
}

/* Export in one file, import in another: one object, a mapping per file. */
static void test_prime(void)
{
    struct poulsback_bo_info a0 = {0}, a1 = {0};
    u32 h0 = 0, h1 = 0, h0b = 0, hx = 0;
    int fd, foreign;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, 3 * PAGE_SIZE, 0, &h0) == 0);
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], h0, 0, &fd) == 0);
    CHECK(gem_bufs_live == 1);
    {
        /* An importer's mapping is the BO's own pages, all 3 of them. */
        struct poulsback_bo *bo = handle_bo(&files[0], h0);
        CHECK(bo->base.funcs->get_sg_table(&bo->base) == &gem_sgt);
        CHECK(gem_sgt_pages == bo->pages && gem_sgt_count == 3);
    }
    {
        /* A dma-buf map is the BO's own: shared at any page offset, never
         * copy-on-write. */
        struct dma_buf *buf = dma_buf_get(fd);
        struct vm_area_struct cow = {.vm_flags = VM_MAYWRITE};
        struct vm_area_struct shared = {.vm_flags = VM_SHARED | VM_MAYWRITE, .vm_pgoff = 2};
        CHECK(buf->ops->mmap(buf, &cow) == -EINVAL);
        CHECK(buf->ops->mmap(buf, &shared) == 0 && (shared.vm_flags & VM_PFNMAP) &&
              shared.vm_pgoff == handle_bo(&files[0], h0)->base.vma_node.start + 2 &&
              shared.vm_private_data == &handle_bo(&files[0], h0)->base);
        drm_gem_object_put(shared.vm_private_data); /* its unmap: drm_gem_vm_close */
        dma_buf_put(buf);
    }
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[1], fd, &h1) == 0);
    CHECK(handle_bo(&files[1], h1) == handle_bo(&files[0], h0));
    CHECK(info(&files[0], h0, &a0) == 0 && info(&files[1], h1, &a1) == 0);
    CHECK(a0.mmap_offset == a1.mmap_offset && a0.size == a1.size && a1.gpu_va);
    {
        u32 pde, pte0, pte1;
        poulsback_vm_peek(files[0].vm, a0.gpu_va, &pde, &pte0);
        poulsback_vm_peek(files[1].vm, a1.gpu_va, &pde, &pte1);
        CHECK(pte0 && pte0 == pte1); /* the same page in both spaces */
    }
    /* A second handle in the same file shares its mapping. */
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[0], fd, &h0b) == 0);
    CHECK_LEDGER();
    CHECK(drm_gem_handle_delete(&files[0], h0) == 0);
    {
        struct poulsback_bo_info again;
        CHECK(info(&files[0], h0b, &again) == 0 && again.gpu_va == a0.gpu_va);
    }
    CHECK(drm_gem_handle_delete(&files[0], h0b) == 0);
    {
        u32 pde, pte;
        poulsback_vm_peek(files[0].vm, a0.gpu_va, &pde, &pte);
        CHECK(pte == 0); /* file 0's mapping went with its last handle */
    }
    CHECK_LEDGER();
    CHECK(close_fd(fd) == 0);
    CHECK(gem_objects_live == 1);
    CHECK(drm_gem_handle_delete(&files[1], h1) == 0);
    CHECK_CLEAN();
    /* Refusals: a foreign dma-buf, a bad fd, another device's BO, a missing handle. */
    foreign = gem_foreign_fd();
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[0], foreign, &hx) == -EOPNOTSUPP);
    close_fd(foreign);
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[0], GEM_FDS - 1, &hx) == -EBADF);
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], 7, 0, &fd) == -ENOENT);
    CHECK(create(&other_dev, &files[2], 0, PAGE_SIZE, 0, &h0) == 0);
    CHECK(drm_gem_prime_handle_to_fd(&other_dev, &files[2], h0, 0, &fd) == 0);
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[0], fd, &hx) == -EOPNOTSUPP);
    {
        struct dma_buf *buf = dma_buf_get(fd);
        CHECK(poulsback_prime_import(&dev, buf) == ERR_PTR(-EOPNOTSUPP));
        dma_buf_put(buf);
    }
    close_fd(fd);
    drm_gem_handle_delete(&files[2], h0);
    CHECK_CLEAN();
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h0) == 0);
    kref_init(&swap_obj.refcount);
    gem_before_export = swap_handle;
    fd = -1;
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], h0, 0, &fd) == -EOPNOTSUPP);
    gem_before_export = NULL;
    /* A handle replaced by a gma500 object before the export: refused before
     * any dma-buf or fd exists (no fd to close behind the caller). */
    CHECK(fd == -1 && gem_bufs_live == 0 && kref_read(&swap_obj.refcount) == 1);
    files[0].object_idr.slot[h0] = swapped;
    drm_gem_handle_delete(&files[0], h0);
    CHECK_CLEAN();
}

/* wlroots' dumb allocator: a dumb object exported from its file and imported
 * into the DRM backend's is the same object there; it is no BO, no device
 * attaches it, and it lives until its last handle and the dma-buf are gone. */
static void test_prime_legacy(void)
{
    struct drm_gem_object dumb = {.funcs = &legacy_funcs};
    struct poulsback_bo_info out;
    u64 offset;
    u32 h0 = 0, h1 = 0, hx = 0;
    int fd;
    drm_gem_private_object_init(&dev, &dumb, 2 * PAGE_SIZE);
    legacy_freed = false;
    CHECK(drm_gem_handle_create(&files[0], &dumb, &h0) == 0);
    drm_gem_object_put(&dumb); /* the handle owns it, as after DUMB_CREATE */
    /* The export makes the fake offset, which a MAP_DUMB after it then keeps: a dma-buf map's
     * faults count from it. Without one no dma-buf is made. */
    gem_offset_fault = (struct gem_fault){1, -ENOSPC};
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], h0, 0, &fd) == -ENOSPC);
    CHECK(gem_bufs_live == 0 && !dumb.vma_node.start && kref_read(&dumb.refcount) == 1);
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], h0, 0, &fd) == 0);
    offset = drm_vma_node_start(&dumb.vma_node);
    CHECK(offset && drm_gem_create_mmap_offset(&dumb) == 0 &&
          drm_vma_node_start(&dumb.vma_node) == offset);
    CHECK(gem_bufs_live == 1 && kref_read(&dumb.refcount) == 2);
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[1], fd, &h1) == 0);
    CHECK(files[1].object_idr.slot[h1] == &dumb && kref_read(&dumb.refcount) == 3);
    {
        struct drm_gem_object *obj;
        u64 va, size;
        CHECK(info(&files[1], h1, &out) == -ENOENT);
        CHECK(poulsback_bo_resolve(&files[1], h1, &obj, &va, &size) == -ENOENT);
        CHECK(kref_read(&dumb.refcount) == 3);
    }
    {
        /* A map goes to the object's own mmap at its fake offset; a refused one keeps no
         * reference. */
        struct dma_buf *buf = dma_buf_get(fd);
        struct vm_area_struct vma = {.vm_flags = VM_SHARED | VM_MAYWRITE, .vm_pgoff = 1};
        CHECK(buf->ops->attach(buf, NULL) == -EOPNOTSUPP && !buf->ops->vmap);
        CHECK(buf->ops->mmap(buf, &vma) == -EINVAL && legacy_mmap_pgoff == offset + 1);
        CHECK(!vma.vm_private_data && kref_read(&dumb.refcount) == 3);
        dma_buf_put(buf);
    }
    CHECK(drm_gem_prime_fd_to_handle(&other_dev, &files[2], fd, &hx) == -EOPNOTSUPP);
    CHECK(drm_gem_handle_delete(&files[0], h0) == 0);
    CHECK(drm_gem_handle_delete(&files[1], h1) == 0);
    CHECK(!legacy_freed && kref_read(&dumb.refcount) == 1);
    CHECK(close_fd(fd) == 0);
    CHECK(legacy_freed);
    CHECK_CLEAN();
}

/* A job's hold keeps the file's mapping past its last handle; the release
 * that is the last holder unmaps it. */
static void test_resolve(void)
{
    struct drm_gem_object *obj, *obj2;
    struct poulsback_bo_info a = {0};
    u64 va, size, va2, size2;
    u32 h = 0, pde, pte;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_PDS, 2 * PAGE_SIZE, 0, &h) == 0);
    CHECK(info(&files[0], h, &a) == 0);
    CHECK(poulsback_bo_resolve(&files[0], h, &obj, &va, &size) == 0);
    CHECK(va == a.gpu_va && size == a.size);
    CHECK(poulsback_bo_resolve(&files[0], h, &obj2, &va2, &size2) == 0 && obj2 == obj);
    CHECK(poulsback_bo_resolve(&files[1], h, &obj2, &va2, &size2) == -ENOENT);
    CHECK(poulsback_bo_resolve(&files[0], h + 1, &obj2, &va2, &size2) == -ENOENT);
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    poulsback_vm_peek(files[0].vm, va, &pde, &pte);
    CHECK(pte != 0);
    poulsback_bo_release(obj, files[0].vm);
    poulsback_vm_peek(files[0].vm, va, &pde, &pte);
    CHECK(pte != 0 && gem_objects_live == 1);
    poulsback_bo_release(obj, files[0].vm);
    poulsback_vm_peek(files[0].vm, va, &pde, &pte);
    CHECK(pte == 0);
    CHECK_CLEAN();
    /* Kill: the file closes while its job holds the BO; the job's address
     * space reference keeps the mapping's space until the job is freed. */
    {
        struct poulsback_vm *old;
        CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE, 0, &h) == 0);
        CHECK(poulsback_bo_resolve(&files[0], h, &obj, &va, &size) == 0);
        holds[0] = (struct hold){obj, poulsback_vm_get(files[0].vm)};
        hold_count = 1;
        old = files[0].vm;
        file_close(&files[0]);
        CHECK_LEDGER();
        poulsback_vm_peek(old, va, &pde, &pte);
        CHECK(pte != 0 && kref_read(&old->ref) == 1 && gem_objects_live == 1);
        hold_count = 0;
        job_free(&holds[0]);
        CHECK_CLEAN();
    }
}

/* CPU maps: shared only, WC for a CPU_WC BO, the fault's page from the fake
 * offset (GEM and dma-buf maps alike), SIGBUS outside the BO. */
static void test_mmap(void)
{
    struct vm_area_struct vma = {0};
    struct vm_fault vmf = {.vma = &vma};
    struct poulsback_bo *bo;
    u64 start;
    u32 h = 0;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, 4 * PAGE_SIZE, POULSBACK_BO_CPU_WC,
                 &h) == 0);
    bo = handle_bo(&files[0], h);
    vma.vm_flags = VM_MAYWRITE;
    CHECK(bo_mmap(&bo->base, &vma) == -EINVAL);
    vma.vm_flags = VM_SHARED | VM_MAYWRITE;
    CHECK(bo_mmap(&bo->base, &vma) == 0);
    CHECK((vma.vm_flags & (VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP)) ==
              (VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP) &&
          vma.vm_page_prot == 1 && vma.vm_ops == &bo_vm_ops);
    vma.vm_private_data = &bo->base;
    vma.vm_start = 0x40000000UL;
    vma.vm_end = vma.vm_start + bo->count * PAGE_SIZE;
    start = drm_vma_node_start(&bo->base.vma_node);
    /* A fault maps its page and the rest of the BO's pages in this VMA. */
    for (u32 i = 0; i < bo->count; i++) {
        vmf.pgoff = start + i;
        vmf.address = vma.vm_start + i * PAGE_SIZE;
        gem_inserts = 0;
        CHECK(bo_fault(&vmf) == VM_FAULT_NOPAGE && gem_inserts == bo->count - i);
        for (u32 k = 0; k < gem_inserts; k++)
            CHECK(gem_insert_addr[k] == vmf.address + k * PAGE_SIZE &&
                  gem_insert_pfn[k] == page_to_pfn(bo->pages[i + k]));
    }
    /* The VMA's end bounds it; a failed neighbour stops it, a failed first page
     * is the fault's answer. */
    vmf.pgoff = start;
    vmf.address = vma.vm_start;
    vma.vm_end = vma.vm_start + 2 * PAGE_SIZE;
    gem_inserts = 0;
    CHECK(bo_fault(&vmf) == VM_FAULT_NOPAGE && gem_inserts == 2);
    vma.vm_end = vma.vm_start + bo->count * PAGE_SIZE;
    gem_inserts = 0;
    gem_insert_fails = 3;
    CHECK(bo_fault(&vmf) == VM_FAULT_NOPAGE && gem_inserts == 3);
    gem_inserts = 0;
    gem_insert_fails = 1;
    CHECK(bo_fault(&vmf) == VM_FAULT_OOM && gem_inserts == 1);
    gem_insert_fails = 0;
    vmf.pgoff = start + bo->count;
    CHECK(bo_fault(&vmf) == VM_FAULT_SIGBUS);
    vmf.pgoff = start - 1;
    CHECK(bo_fault(&vmf) == VM_FAULT_SIGBUS);
    vmf.pgoff = 0;
    CHECK(bo_fault(&vmf) == VM_FAULT_SIGBUS);
    {
        static const struct drm_gem_object_funcs other_funcs;
        struct drm_gem_object other = {.funcs = &other_funcs};
        vma.vm_private_data = &other;
        vmf.pgoff = start;
        CHECK(bo_fault(&vmf) == VM_FAULT_SIGBUS);
    }
    /* At most 16 pages per fault. */
    drm_gem_handle_delete(&files[0], h);
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, 40 * PAGE_SIZE, POULSBACK_BO_CPU_WC,
                 &h) == 0);
    bo = handle_bo(&files[0], h);
    vma.vm_private_data = &bo->base;
    vma.vm_end = vma.vm_start + 40 * PAGE_SIZE;
    vmf.pgoff = drm_vma_node_start(&bo->base.vma_node) + 3;
    vmf.address = vma.vm_start + 3 * PAGE_SIZE;
    gem_inserts = 0;
    CHECK(bo_fault(&vmf) == VM_FAULT_NOPAGE && gem_inserts == 16 &&
          gem_insert_pfn[15] == page_to_pfn(bo->pages[18]));
    /* A write-back BO's map keeps the default protection; its query word. */
    drm_gem_handle_delete(&files[0], h);
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, 2 * PAGE_SIZE, 0, &h) == 0);
    bo = handle_bo(&files[0], h);
    vma.vm_flags = VM_SHARED;
    CHECK(bo_mmap(&bo->base, &vma) == 0 && vma.vm_page_prot == 0);
    poulsback_bo_write_u32(&bo->base, PAGE_SIZE + 8, 0xdeadbeefU);
    CHECK(((u32 *)page_address(bo->pages[1]))[2] == 0xdeadbeefU);
    drm_gem_handle_delete(&files[0], h);
    CHECK_CLEAN();
}

/* Display pins: page-backed CPU_WC BOs only (a SCANOUT BO's X/ARGB8888 or any class's overlay
 * YUV); a write-back BO refuses; the pin hands out the BO's own pages. */
static void test_display(void)
{
    struct page **pages;
    u32 count = 0, h = 0, hp = 0, hw = 0, objects, pinned;
    u64 bytes;
    struct poulsback_bo *bo;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE, 0, &hw) == 0);
    CHECK(poulsback_bo_display_pin(&handle_bo(&files[0], hw)->base, &pages, &count) == -EINVAL);
    drm_gem_handle_delete(&files[0], hw);
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE, POULSBACK_BO_CPU_WC, &h) ==
          0);
    CHECK(poulsback_bo_display_pin(&handle_bo(&files[0], h)->base, &pages, &count) == 0);
    CHECK(pages == handle_bo(&files[0], h)->pages && count == 1 &&
          handle_bo(&files[0], h)->display_pins == 1);
    poulsback_bo_display_unpin(&handle_bo(&files[0], h)->base);
    CHECK(handle_bo(&files[0], h)->display_pins == 0);
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, 2 * PAGE_SIZE,
                 POULSBACK_BO_CPU_WC | POULSBACK_BO_SCANOUT, &hp) == 0);
    bo = handle_bo(&files[0], hp);
    CHECK(bo->display_pins == 0);
    CHECK(poulsback_bo_display_pin(&bo->base, &pages, &count) == 0);
    CHECK(pages == bo->pages && count == 2);
    CHECK(bo->display_pins == 1 && handle_bo(&files[0], h)->display_pins == 0);
    poulsback_bo_file_usage(&files[0], &bytes, &objects, &pinned);
    CHECK(bytes == 3 * PAGE_SIZE && objects == 2 && pinned == 2);
    /* The pin outlives the handle. */
    drm_gem_handle_delete(&files[0], hp);
    CHECK(gem_objects_live == 2 && bo->display_pins == 1);
    poulsback_bo_display_unpin(&bo->base);
    drm_gem_handle_delete(&files[0], h);
    CHECK_CLEAN();
}

/* DRM_IOCTL_PB_BO_DISPLAY_WAIT (the VA driver before it writes a surface the
 * overlay showed): 0 at once for a BO with no display pin; with a pin, 0 once
 * the last pin goes during the wait (only the last unpin wakes), -ETIMEDOUT
 * after the limit or at once for a limit of 0, a signal's -ERESTARTSYS with the
 * time left written back; no limit with a negative one. Bad arguments, an
 * unknown handle and gma500's object are refused without waiting. */
static struct poulsback_bo *wait_bo;
static void wait_unpin(void)
{
    gem_now += 3000000;
    poulsback_bo_display_unpin(&wait_bo->base);
}
static void wait_signal(void)
{
    gem_now += 2000000;
    gem_signal = true;
}
static void wait_nothing(void)
{
    gem_now += 50000000;
}
static int display_wait(struct drm_file *f, u32 h, s64 *timeout_ns)
{
    struct poulsback_bo_display_wait a = {
        .abi = POULSBACK_BO_ABI, .handle = h, .timeout_ns = *timeout_ns};
    int ret = poulsback_bo_display_wait_ioctl(&dev, &a, f);
    *timeout_ns = a.timeout_ns;
    return ret;
}
static void test_display_wait(void)
{
    static const struct drm_gem_object_funcs other_funcs = {.export = gma500_stolen_export};
    struct drm_gem_object other = {.funcs = &other_funcs};
    struct poulsback_bo_display_wait bad;
    struct poulsback_bo_info out = {0};
    struct page **pages;
    u32 count, h = 0;
    unsigned waits = gem_waits, wakes;
    s64 t;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, 4 * PAGE_SIZE, POULSBACK_BO_CPU_WC,
                 &h) == 0);
    wait_bo = handle_bo(&files[0], h);
    /* The feature is announced in reserved[0]'s place, which is zero on input. */
    out = (struct poulsback_bo_info){.abi = POULSBACK_BO_ABI, .handle = h, .features = 1};
    CHECK(poulsback_bo_info_ioctl(&dev, &out, &files[0]) == -EINVAL);
    out = (struct poulsback_bo_info){.abi = POULSBACK_BO_ABI, .handle = h};
    CHECK(poulsback_bo_info_ioctl(&dev, &out, &files[0]) == 0 &&
          out.features == (POULSBACK_BO_FEATURE_DISPLAY_WAIT | POULSBACK_BO_FEATURE_NOSTORE_SPLIT |
                           POULSBACK_BO_FEATURE_2D_VIEW | POULSBACK_BO_FEATURE_CODE_WRITE |
                           POULSBACK_BO_FEATURE_2D_TURN | POULSBACK_BO_FEATURE_2D_OVER |
                           POULSBACK_BO_FEATURE_CONTEXT_STATUS) &&
          out.reserved[0] == out.features);
    /* Never shown: at once, whatever the limit. */
    t = 50000000;
    CHECK(display_wait(&files[0], h, &t) == 0 && t == 50000000 && gem_waits == waits);
    t = -1;
    CHECK(display_wait(&files[0], h, &t) == 0 && gem_waits == waits);
    /* Shown (an overlay image's pin), then replaced during the wait. */
    CHECK(poulsback_bo_display_pin(&wait_bo->base, &pages, &count) == 0);
    t = 0;
    CHECK(display_wait(&files[0], h, &t) == -ETIMEDOUT && gem_waits == waits);
    wakes = gem_wakes;
    gem_wait_hook = wait_unpin;
    t = 50000000;
    CHECK(display_wait(&files[0], h, &t) == 0 && t == 47000000 && gem_waits == waits + 1 &&
          gem_wakes == wakes + 1 && !wait_bo->display_pins);
    CHECK(gem_wait_timeout >= 50 && gem_wait_timeout <= 52);
    /* Two pins: only the last unpin wakes; a negative limit waits without one. */
    CHECK(poulsback_bo_display_pin(&wait_bo->base, &pages, &count) == 0);
    CHECK(poulsback_bo_display_pin(&wait_bo->base, &pages, &count) == 0);
    wakes = gem_wakes;
    poulsback_bo_display_unpin(&wait_bo->base);
    CHECK(gem_wakes == wakes);
    t = -1;
    CHECK(display_wait(&files[0], h, &t) == 0 && t == -1 && gem_wakes == wakes + 1 &&
          gem_wait_timeout == MAX_SCHEDULE_TIMEOUT);
    /* Still shown: the limit passes, then a signal with the time left. */
    CHECK(poulsback_bo_display_pin(&wait_bo->base, &pages, &count) == 0);
    gem_wait_hook = wait_nothing;
    t = 50000000;
    CHECK(display_wait(&files[0], h, &t) == -ETIMEDOUT && t == 0 && wait_bo->display_pins == 1);
    gem_wait_hook = wait_signal;
    t = 50000000;
    CHECK(display_wait(&files[0], h, &t) == -ERESTARTSYS && t == 48000000);
    gem_signal = false;
    gem_wait_hook = NULL;
    /* Refused before any wait. */
    waits = gem_waits;
    bad = (struct poulsback_bo_display_wait){.abi = 0, .handle = h, .timeout_ns = 1};
    CHECK(poulsback_bo_display_wait_ioctl(&dev, &bad, &files[0]) == -EINVAL);
    for (u32 i = 0; i < ARRAY_SIZE(bad.reserved); i++) {
        bad = (struct poulsback_bo_display_wait){
            .abi = POULSBACK_BO_ABI, .handle = h, .timeout_ns = 1};
        bad.reserved[i] = 1;
        CHECK(poulsback_bo_display_wait_ioctl(&dev, &bad, &files[0]) == -EINVAL);
    }
    t = 1;
    CHECK(display_wait(&files[1], h, &t) == -ENOENT && display_wait(&files[0], 0, &t) == -ENOENT);
    kref_init(&other.refcount);
    files[0].object_idr.slot[GEM_HANDLES - 1] = &other;
    CHECK(display_wait(&files[0], GEM_HANDLES - 1, &t) == -ENOENT &&
          kref_read(&other.refcount) == 1);
    files[0].object_idr.slot[GEM_HANDLES - 1] = NULL;
    CHECK(gem_waits == waits);
    poulsback_bo_display_unpin(&wait_bo->base);
    drm_gem_handle_delete(&files[0], h);
    CHECK_CLEAN();
}

/* poulsback_bo_read copies from the BO's own pages, one page segment at a time: a cursor
 * row at pitch 384 (row 21 at 8064, across the first page's end) and the whole BO read back
 * as written; a read past the BO is refused and copies nothing. */
static void test_read(void)
{
    static unsigned char out[3 * PAGE_SIZE];
    u32 h = 0, i;
    struct poulsback_bo *bo;
    bool same = true;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_2D, 3 * PAGE_SIZE,
                 POULSBACK_BO_CPU_WC | POULSBACK_BO_SCANOUT, &h) == 0);
    bo = handle_bo(&files[0], h);
    for (i = 0; i < 3 * PAGE_SIZE; i++)
        ((unsigned char *)page_address(bo->pages[i / PAGE_SIZE]))[i % PAGE_SIZE] =
            (unsigned char)(i * 13 + i / PAGE_SIZE);
    CHECK(poulsback_bo_read(&bo->base, 21 * 384, out, 256) == 0);
    for (i = 0; i < 256; i++)
        same &= out[i] == (unsigned char)((21 * 384 + i) * 13 + (21 * 384 + i) / PAGE_SIZE);
    CHECK(same); /* bytes 8064..8319: the end of page 1 and the start of page 2 */
    CHECK(poulsback_bo_read(&bo->base, 0, out, 3 * PAGE_SIZE) == 0);
    for (i = 0; i < 3 * PAGE_SIZE; i++)
        same &= out[i] == (unsigned char)(i * 13 + i / PAGE_SIZE);
    CHECK(same);
    memset(out, 0, sizeof(out));
    CHECK(poulsback_bo_read(&bo->base, 3 * PAGE_SIZE - 128, out, 256) == -EINVAL);
    CHECK(poulsback_bo_read(&bo->base, 3 * PAGE_SIZE + 1, out, 0) == -EINVAL);
    CHECK(!out[0] && !out[255]);
    drm_gem_handle_delete(&files[0], h);
    CHECK_CLEAN();
}

#define CODE_PAIRS (PAGE_SIZE / 8)
#define CODE_NOP 0xfc000000U
static u32 code_words[3 * PAGE_SIZE / 4];

static int code_write(struct drm_file *f, u32 h, u64 offset, u64 size,
                      struct poulsback_bo_code_write *out)
{
    struct poulsback_bo_code_write a = {.abi = POULSBACK_BO_ABI,
                                        .handle = h,
                                        .offset = offset,
                                        .size = size,
                                        .data = (uintptr_t)code_words};
    int ret = poulsback_bo_code_write_ioctl(&dev, &a, f);
    if (out)
        *out = a;
    CHECK(!code_page.lock.held);
    return ret;
}

/* Page PAGE of the BO holds the client's words from FIRST on. */
static bool code_page_is(struct poulsback_bo *bo, u32 page, const u32 *words)
{
    return !memcmp(page_address(bo->pages[page]), words, PAGE_SIZE);
}

/* The client's other thread turns every word into a refused instruction once they are copied. */
static void code_change(void)
{
    memset(code_words, 0xff, sizeof(code_words));
}

/* With no debug category a write reads no clock, prints nothing and counts nothing, refused or not.
 * `submit` names a refused instruction, `metrics` counts what was stored and the time it took; the
 * refusal stays. */
static void test_code_debug(void)
{
    struct poulsback_bo_code_write out;
    u32 h = 0;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_CODE, 2 * PAGE_SIZE, POULSBACK_BO_CPU_WC,
                 &h) == 0);
    gem_clock_step = 7000;
    for (u32 mask = 0; mask < 4; mask++) {
        const u32 calls = bo_code_calls;
        const u64 bytes = bo_code_bytes, ns = bo_code_ns;
        const bool log = mask & 1U, count = mask & 2U;
        mock_debug_mask = log ? POULSBACK_DEBUG_SUBMIT : 0;
        poulsback_debug_metrics_active = count;
        gem_prints = gem_clock_reads = 0;
        for (u32 i = 0; i < 2 * CODE_PAIRS; i++)
            code_words[2 * i] = 0x1234U, code_words[2 * i + 1] = CODE_NOP;
        CHECK(code_write(&files[0], h, 0, 2 * PAGE_SIZE, NULL) == 0);
        CHECK(!gem_prints && gem_clock_reads == (count ? 2U : 0U));
        CHECK(bo_code_calls == calls + count && bo_code_ns == ns + (count ? gem_clock_step : 0) &&
              bo_code_bytes == bytes + (count ? 2 * PAGE_SIZE : 0));
        for (u32 bad = 0; bad < 3; bad++) {
            static const u32 refused[] = {0xf8000001U, 0xd0000000U, 0xf0000030U};
            code_words[2 * (CODE_PAIRS + 3) + 1] = refused[bad];
            CHECK(code_write(&files[0], h, 0, 2 * PAGE_SIZE, &out) == -EINVAL &&
                  out.refused_offset == PAGE_SIZE + 3 * 8);
            CHECK(gem_prints == (log ? bad + 1 : 0));
            if (log) {
                char want[128];
                snprintf(want, sizeof(want),
                         "poulsback: BO %u: shader code at 0x1018 refused: 0x00001234 0x%08x\n", h,
                         refused[bad]);
                CHECK(!strcmp(gem_print, want));
            }
        }
        CHECK(bo_code_calls == calls + count); /* only what was stored */
    }
    gem_clock_step = 0;
    mock_debug_mask = 0;
    poulsback_debug_metrics_active = false;
    kfree(code_page.words);
    code_page.words = NULL;
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    gem_rcu_grace();
    CHECK_CLEAN();
}

/* Nobody but BO_CODE_WRITE writes shader code: no CPU map and no dma-buf of a CODE BO, and every
 * page word names it read-only for the GPU. */
static void test_code_doors(void)
{
    struct vm_area_struct vma = {.vm_flags = VM_SHARED | VM_MAYWRITE};
    struct vm_area_struct reads = {.vm_flags = VM_SHARED};
    struct poulsback_bo_info code;
    struct poulsback_bo *bo;
    u32 h = 0;
    int fd = -1;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_CODE, 2 * PAGE_SIZE, POULSBACK_BO_CPU_WC,
                 &h) == 0);
    bo = handle_bo(&files[0], h);
    CHECK(bo_mmap(&bo->base, &vma) == -EINVAL && bo_mmap(&bo->base, &reads) == -EINVAL);
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], h, 0, &fd) == -EOPNOTSUPP && !gem_bufs_live);
    CHECK(!poulsback_bo_is_display_source(&bo->base));
    CHECK(info(&files[0], h, &code) == 0);
    for (u32 i = 0; i < bo->count; i++) {
        u32 pde, pte;
        poulsback_vm_peek(poulsback_file_vm(&files[0]), code.gpu_va + i * PAGE_SIZE, &pde, &pte);
        CHECK(pte == ((u32)page_to_phys(bo->pages[i]) | 5U));
    }
    CHECK(drm_gem_handle_delete(&files[0], h) == 0);
    gem_rcu_grace();
    CHECK_CLEAN();
}

static void test_code_write(void)
{
    static const u32 zero[PAGE_SIZE / 4];
    static u32 want[3 * PAGE_SIZE / 4];
    struct poulsback_bo_code_write a, out;
    struct poulsback_bo_info features;
    struct poulsback_bo *bo;
    u32 h = 0, general = 0, i;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_CODE, 3 * PAGE_SIZE, POULSBACK_BO_CPU_WC,
                 &h) == 0);
    bo = handle_bo(&files[0], h);
    CHECK(info(&files[0], h, &features) == 0 &&
          (features.features & POULSBACK_BO_FEATURE_CODE_WRITE));
    for (i = 0; i < 3 * CODE_PAIRS; i++) {
        want[2 * i] = 0xffffffffU - i; /* a low word never decides */
        want[2 * i + 1] = i % 3 ? CODE_NOP : i;
    }
    memcpy(code_words, want, sizeof(want));
    /* The whole BO, one copy a page; then the words between two page middles. */
    gem_copies = 0;
    CHECK(code_write(&files[0], h, 0, sizeof(want), &out) == 0 && gem_copies == 3);
    CHECK(!out.refused_word && !out.refused_offset);
    for (i = 0; i < 3; i++)
        CHECK(code_page_is(bo, i, want + i * PAGE_SIZE / 4));
    CHECK(code_write(&files[0], h, PAGE_SIZE, PAGE_SIZE / 2, NULL) == 0);
    memcpy(want + PAGE_SIZE / 4, code_words, PAGE_SIZE / 2);
    CHECK(code_page_is(bo, 0, want) && code_page_is(bo, 1, want + PAGE_SIZE / 4) &&
          code_page_is(bo, 2, want + PAGE_SIZE / 2));
    gem_copies = 0;
    CHECK(code_write(&files[0], h, PAGE_SIZE / 2 + 8, PAGE_SIZE, NULL) == 0 && gem_copies == 2);
    memcpy(want + PAGE_SIZE / 8 + 2, code_words, PAGE_SIZE);
    for (i = 0; i < 3; i++)
        CHECK(code_page_is(bo, i, want + i * PAGE_SIZE / 4));
    CHECK(code_write(&files[0], h, 3 * PAGE_SIZE - 8, 8, NULL) == 0);
    memcpy(want + 3 * PAGE_SIZE / 4 - 2, code_words, 8);
    CHECK(code_page_is(bo, 2, want + PAGE_SIZE / 2));
    /* Refused in the second page of the call, twice: its first instruction is named, the pages
     * before it are stored, it and the next are not. */
    for (i = 0; i < 3 * CODE_PAIRS; i++)
        code_words[2 * i + 1] = CODE_NOP;
    code_words[2 * (CODE_PAIRS + 5) + 1] = 0xf8000001U;
    code_words[2 * (CODE_PAIRS + 9) + 1] = 0xd0000000U;
    CHECK(code_write(&files[0], h, 0, sizeof(want), &out) == -EINVAL);
    CHECK(out.refused_word == 0xf8000001U && out.refused_offset == PAGE_SIZE + 5 * 8);
    CHECK(code_page_is(bo, 0, code_words) && code_page_is(bo, 1, want + PAGE_SIZE / 4) &&
          code_page_is(bo, 2, want + PAGE_SIZE / 2));
    memcpy(want, code_words, PAGE_SIZE);
    /* The offset names the BO's instruction, not the call's. */
    CHECK(code_write(&files[0], h, 16, PAGE_SIZE + 6 * 8, &out) == -EINVAL);
    CHECK(out.refused_offset == 16 + PAGE_SIZE + 5 * 8);
    memcpy(want + 4, code_words, PAGE_SIZE - 16);
    CHECK(code_page_is(bo, 0, want) && code_page_is(bo, 1, want + PAGE_SIZE / 4));
    /* What is stored is what was checked, whatever the client's memory holds by then. */
    for (i = 0; i < 3 * CODE_PAIRS; i++)
        code_words[2 * i] = i, code_words[2 * i + 1] = CODE_NOP;
    memcpy(want, code_words, PAGE_SIZE);
    gem_after_copy = code_change;
    CHECK(code_write(&files[0], h, 0, PAGE_SIZE, NULL) == 0);
    gem_after_copy = NULL;
    CHECK(code_page_is(bo, 0, want));
    /* A failed copy stores nothing of its page. */
    for (i = 0; i < 3 * CODE_PAIRS; i++)
        code_words[2 * i] = ~i, code_words[2 * i + 1] = CODE_NOP;
    gem_copy_fault = (struct gem_fault){2, 1};
    CHECK(code_write(&files[0], h, 0, 2 * PAGE_SIZE, &out) == -EFAULT && !out.refused_word);
    CHECK(code_page_is(bo, 0, code_words) && code_page_is(bo, 1, want + PAGE_SIZE / 4));
#define CODE_ROW(err, field, value)                                                                \
    do {                                                                                           \
        a = (struct poulsback_bo_code_write){                                                      \
            .abi = POULSBACK_BO_ABI, .handle = h, .size = 16, .data = (uintptr_t)code_words};      \
        a.field = (value);                                                                         \
        CHECK(poulsback_bo_code_write_ioctl(&dev, &a, &files[0]) == (err));                        \
    } while (0)
    gem_copies = 0;
    CODE_ROW(-EINVAL, abi, 0);
    CODE_ROW(-EINVAL, reserved, 1);
    CODE_ROW(-EINVAL, refused_offset, 1);
    CODE_ROW(-EINVAL, refused_word, 1);
    CODE_ROW(-EINVAL, size, 0);
    CODE_ROW(-EINVAL, size, 12);
    CODE_ROW(-EINVAL, size, 3 * PAGE_SIZE + 8);
    CODE_ROW(-EINVAL, size, ~7ULL);
    CODE_ROW(-EINVAL, offset, 4);
    CODE_ROW(-EINVAL, offset, 3 * PAGE_SIZE - 8);
    CODE_ROW(-EINVAL, offset, 3 * PAGE_SIZE + 8);
    CODE_ROW(-EINVAL, offset, ~7ULL);
    CODE_ROW(-ENOENT, handle, 0);
    CODE_ROW(-ENOENT, handle, h + 1);
#undef CODE_ROW
    CHECK(code_write(&files[1], h, 0, 8, NULL) == -ENOENT);
    gem_unplugged = true;
    CHECK(code_write(&files[0], h, 0, 8, NULL) == -ENODEV);
    gem_unplugged = false;
    mock_mutex_signal = true;
    CHECK(code_write(&files[0], h, 0, 8, &out) == -EINTR && !out.refused_word &&
          !out.refused_offset && !code_page.lock.held);
    /* Only the CODE class. */
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE, 0, &general) == 0);
    CHECK(code_write(&files[0], general, 0, 8, NULL) == -EINVAL);
    CHECK(!memcmp(page_address(handle_bo(&files[0], general)->pages[0]), zero, PAGE_SIZE));
    CHECK(gem_copies == 0);
    /* The device's core decides: only SGX545 has opcode 26, and it takes its instructions whole. */
    code_words[1] = 0xd0000000U;
    atomic64_sets = 0;
    CHECK(code_write(&files[0], h, 0, 8, NULL) == -EINVAL);
    code_words[1] = CODE_NOP;
    CHECK(code_write(&files[0], h, 0, PAGE_SIZE, NULL) == 0 && !atomic64_sets);
    gem_gpu.code = &poulsback_code_sgx545;
    for (i = 0; i < CODE_PAIRS; i++)
        code_words[2 * i] = i, code_words[2 * i + 1] = 0xd0000000U;
    CHECK(code_write(&files[0], h, 0, PAGE_SIZE, NULL) == 0 && atomic64_sets == CODE_PAIRS);
    CHECK(code_page_is(bo, 0, code_words));
    /* A relative branch counts from its place in the BO, whose three pages it may not leave. */
    code_words[0] = 0x40000U - PAGE_SIZE / 8, code_words[1] = 0xf8000040U;
    CHECK(code_write(&files[0], h, 0, 8, &out) == -EINVAL && out.refused_word == 0xf8000040U);
    CHECK(code_write(&files[0], h, PAGE_SIZE - 8, 8, NULL) == -EINVAL);
    CHECK(code_write(&files[0], h, PAGE_SIZE, 8, NULL) == 0);
    code_words[0] = PAGE_SIZE / 8;
    CHECK(code_write(&files[0], h, 2 * PAGE_SIZE - 8, 8, NULL) == 0);
    CHECK(code_write(&files[0], h, 2 * PAGE_SIZE, 8, NULL) == -EINVAL);
    gem_gpu.code = &poulsback_code_sgx535;
    code_words[1] = CODE_NOP;
    drm_gem_handle_delete(&files[0], general);
    drm_gem_handle_delete(&files[0], h);
    /* The file's page is made at its first write, and only once. */
    gem_rcu_grace();
    CHECK(code_page.words && heap_live == base_heap + 1);
    kfree(code_page.words);
    code_page.words = NULL;
    CHECK_CLEAN();
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_CODE, PAGE_SIZE, POULSBACK_BO_CPU_WC, &h) ==
          0);
    heap_fault = (struct gem_fault){1, 1};
    CHECK(code_write(&files[0], h, 0, 8, NULL) == -ENOMEM && !code_page.words);
    CHECK(!memcmp(page_address(handle_bo(&files[0], h)->pages[0]), zero, PAGE_SIZE));
    CHECK(code_write(&files[0], h, 0, 8, NULL) == 0);
    kfree(code_page.words);
    code_page.words = NULL;
    drm_gem_handle_delete(&files[0], h);
    CHECK_CLEAN();
}

/* The last put frees the BO's pages and charge at once; the BO itself and its
 * module reference go in an RCU callback, never before. A BO whose
 * pages are held keeps its reference and queues nothing (test_hold). */
static void test_rcu_free(void)
{
    u32 h = 0, queued;
    gem_rcu_grace();
    queued = gem_rcu_queued;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, 2 * PAGE_SIZE, POULSBACK_BO_CPU_WC,
                 &h) == 0);
    CHECK(gem_module.refs == 1);
    drm_gem_handle_delete(&files[0], h);
    CHECK(gem_objects_live == 0 && list_empty(&bo_list) && bo_total_bytes == 0 &&
          gem_wc_pages == 0 && mock_pages_live == base_pages);
    CHECK(gem_rcu_queued == queued + 1 && gem_rcu_pending && gem_module.refs == 1 &&
          heap_live > base_heap);
    gem_rcu_grace();
    CHECK(gem_module.refs == 0 && !gem_rcu_pending);
    CHECK_CLEAN();
}

/* A failed invalidation keeps the mapping for good (HOLD): the BO, its pages,
 * charge and module reference stay. So do pages whose WB attribute was not
 * restored. Run last: what they keep stays. */
/* The failed invalidation holds the space, as the video HOLD or the loss does. */
static int inval_holds(struct poulsback_vm *vm)
{
    poulsback_vm_hold(vm);
    return -EIO;
}
/* The file's last close of the BO, just ahead of an import's bo_open. */
static struct mutex *close_race_lock;
static u32 close_race_handle;
static void close_before_open(struct mutex *m)
{
    if (m != close_race_lock)
        return;
    mock_mutex_hook = NULL;
    mock_invalidate_hook = inval_holds;
    CHECK(drm_gem_handle_delete(&files[2], close_race_handle) == 0);
    mock_invalidate_hook = NULL;
}
static void test_hold(void)
{
    u32 h = 0;
    u64 kept;
    int kept_fd, other_fd;
    set_master(&files[2]);
    CHECK(create(&dev, &files[2], POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE,
                 POULSBACK_BO_CPU_WC | POULSBACK_BO_SCANOUT, &h) == 0);
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[2], h, 0, &kept_fd) == 0);
    /* An import into the same file races the close: no import into a held
     * space, neither of the kept mapping, whose PTEs are cleared, nor of
     * another BO. */
    close_race_lock = &to_bo(files[2].object_idr.slot[h])->lock;
    close_race_handle = h;
    mock_mutex_hook = close_before_open;
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[2], kept_fd, &h) == -EIO);
    CHECK(!mock_mutex_hook && poulsback_vm_held(files[2].vm));
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[2], kept_fd, &h) == -EIO);
    CHECK(create(&dev, &files[1], POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE, 0, &h) == 0);
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[1], h, 0, &other_fd) == 0);
    CHECK(drm_gem_handle_delete(&files[1], h) == 0);
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[2], other_fd, &h) == -EIO);
    CHECK(close_fd(other_fd) == 0 && close_fd(kept_fd) == 0);
    files[2].vm->held_alone = false;
    gem_rcu_grace();
    CHECK(gem_objects_live == 1 && gem_module.refs == 1 && bo_total_bytes == PAGE_SIZE);
    kept = bo_total_bytes;
    CHECK(bo_display_bytes == kept);
    set_master(&files[1]);
    CHECK(create(&dev, &files[1], POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE,
                 POULSBACK_BO_CPU_WC | POULSBACK_BO_SCANOUT, &h) == 0);
    gem_wb_fault.in = 1;
    gem_wb_fault.error = -ENOMEM;
    CHECK(drm_gem_handle_delete(&files[1], h) == 0);
    CHECK(gem_drm_errs == 1 && gem_objects_live == 1 && gem_module.refs == 2 &&
          bo_total_bytes == kept + PAGE_SIZE && bo_display_bytes == kept + PAGE_SIZE &&
          gem_wc_pages == 2);
    /* So do those of a create whose rollback failed to restore WB: its charge
     * and module reference stay, and the create fails out of memory. */
    gem_wc_fault.in = gem_wb_fault.in = 1;
    gem_wc_fault.error = gem_wb_fault.error = -ENOMEM;
    CHECK(create(&dev, &files[1], POULSBACK_BO_CLASS_GENERAL, PAGE_SIZE, POULSBACK_BO_CPU_WC, &h) ==
          -ENOMEM);
    gem_rcu_grace();
    CHECK(!gem_wc_fault.in && !gem_wb_fault.in && gem_objects_live == 1 && gem_module.refs == 3 &&
          bo_total_bytes == kept + 2 * PAGE_SIZE && bo_display_bytes == kept + PAGE_SIZE);
    set_master(NULL);
    /* held_bytes: 0 before the freeze; then each live BO the HOLD keeps, once:
     * the kept mapping's BO and a shared BO a job holds, kept later in two
     * address spaces (kept_bytes counts it twice). The BO whose pages kept WC
     * is freed: no longer a live BO. */
    {
        struct drm_gem_object *obj;
        u64 va, size, before, after;
        u32 maps, spaces, h0 = 0, h1 = 0;
        int fd;
        CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, 2 * PAGE_SIZE, 0, &h0) == 0);
        CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], h0, 0, &fd) == 0);
        CHECK(drm_gem_prime_fd_to_handle(&dev, &files[1], fd, &h1) == 0);
        CHECK(close_fd(fd) == 0);
        CHECK(poulsback_bo_resolve(&files[0], h0, &obj, &va, &size) == 0);
        CHECK(poulsback_bo_held_bytes() == 0);
        /* A video HOLD holds the faulting file's space alone: that file creates
         * no BO, every other file (an SGX client) still does, and the VM layer
         * is not frozen (seen on the Dell: one MSVDX fault must not stop BO creation). */
        {
            struct drm_file video_file = {.vm = poulsback_vm_create(&gem_gpu)};
            struct poulsback_bo_code_write out;
            u32 hv = 0, ho = 0, code = 0;
            CHECK(create(&dev, &video_file, 0, PAGE_SIZE, 0, &hv) == 0);
            CHECK(create(&dev, &video_file, POULSBACK_BO_CLASS_CODE, PAGE_SIZE, POULSBACK_BO_CPU_WC,
                         &code) == 0);
            poulsback_vm_hold(video_file.vm);
            gem_copies = 0;
            code_words[0] = 0x1234U, code_words[1] = CODE_NOP;
            CHECK(code_write(&video_file, code, 0, 8, &out) == -EIO && !out.refused_word &&
                  !gem_copies && !code_page.words);
            CHECK(create(&dev, &video_file, 0, PAGE_SIZE, 0, &hv) == -EIO);
            CHECK(create(&dev, &files[1], 0, PAGE_SIZE, 0, &ho) == 0);
            CHECK(!poulsback_vm_frozen() && poulsback_bo_held_bytes() == 0);
            CHECK(drm_gem_handle_delete(&files[1], ho) == 0);
        }
        /* After the loss a reachable address space creates nothing; a new one does. */
        files[0].vm->reachable = files[1].vm->reachable = true;
        poulsback_vm_freeze();
        CHECK(poulsback_bo_held_bytes() == 3 * PAGE_SIZE);
        poulsback_vm_kept(&maps, &before, &spaces);
        CHECK(drm_gem_handle_delete(&files[1], h1) == 0);
        CHECK(drm_gem_handle_delete(&files[0], h0) == 0);
        CHECK(poulsback_bo_held_bytes() == 3 * PAGE_SIZE);
        poulsback_bo_release(obj, files[0].vm);
        poulsback_vm_kept(&maps, &after, &spaces);
        CHECK(after == before + 4 * PAGE_SIZE && poulsback_bo_held_bytes() == 3 * PAGE_SIZE);
    }
    CHECK(create(&dev, &files[0], 0, PAGE_SIZE, 0, &h) == -EIO);
    {
        struct drm_file late = {.vm = poulsback_vm_create(&gem_gpu)};
        struct drm_gem_object *obj;
        u64 va, size;
        CHECK(create(&dev, &late, 0, 2 * PAGE_SIZE, 0, &h) == 0);
        /* A job's reference keeps it: counted while the job is unreleased. */
        CHECK(poulsback_bo_held_bytes() == 3 * PAGE_SIZE);
        CHECK(poulsback_bo_resolve(&late, h, &obj, &va, &size) == 0);
        CHECK(poulsback_bo_held_bytes() == 5 * PAGE_SIZE);
        /* A job an SGX recovery retained keeps it counted with no job reference left. */
        poulsback_bo_retain(obj);
        CHECK(!atomic_read(&to_bo(obj)->jobs) && poulsback_bo_held_bytes() == 5 * PAGE_SIZE);
        WRITE_ONCE(to_bo(obj)->retained, false); /* the test's own release below */
        atomic_inc(&to_bo(obj)->jobs);
        poulsback_bo_release(obj, late.vm);
        CHECK(poulsback_bo_held_bytes() == 3 * PAGE_SIZE);
        drm_gem_handle_delete(&late, h);
        poulsback_vm_put(late.vm);
    }
}

/* Random operations over three files; the ledger after each. */
static u32 rng = 0x2468aceU;
static u32 rnd(u32 n)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng % n;
}

static unsigned closes;
static void fuzz(unsigned rounds)
{
    for (unsigned r = 0; r < rounds; r++) {
        struct drm_file *f = &files[rnd(FILES)];
        u32 h = 1 + rnd(GEM_HANDLES - 1), nh = 0;
        int ret, fd;
        switch (rnd(10)) {
        case 0:
        case 1: {
            u32 cls = rnd(POULSBACK_VM_CLASSES), flags = rnd(4);
            u64 size = (u64)(1 + rnd(8)) * PAGE_SIZE - rnd(2);
            int want = expected_create(cls, size, flags);
            if (!rnd(8)) {
                struct gem_fault *k[] = {&gem_pages_fault, &gem_wc_fault, &gem_offset_fault,
                                         &heap_fault};
                struct gem_fault *knob = k[rnd(ARRAY_SIZE(k))];
                knob->in = 1 + rnd(2);
                knob->error = -ENOMEM;
                ret = create(&dev, f, cls, size, flags, &nh);
                CHECK(ret == want || (!want && ret == -ENOMEM) ||
                      (!want && ret == -ENOSPC)); /* handles full */
                if (knob->in)
                    knob->in = 0;
            } else {
                ret = create(&dev, f, cls, size, flags, &nh);
                CHECK(ret == want || (!want && ret == -ENOSPC));
            }
            break;
        }
        case 2:
            ret = drm_gem_handle_delete(f, h);
            CHECK(ret == 0 || ret == -EINVAL);
            break;
        case 3:
            if (handle_bo(f, h) && gem_bufs_live < GEM_FDS - 4)
                CHECK(drm_gem_prime_handle_to_fd(&dev, f, h, 0, &fd) ==
                      (handle_bo(f, h)->vm_class == POULSBACK_VM_CODE ? -EOPNOTSUPP : 0));
            break;
        case 4:
            fd = 3 + (int)rnd(GEM_FDS - 3);
            ret = drm_gem_prime_fd_to_handle(&dev, f, fd, &nh);
            CHECK(gem_fds[fd] ? ret == 0 || ret == -ENOSPC || ret == -ENOMEM : ret == -EBADF);
            break;
        case 5:
            fd = 3 + (int)rnd(GEM_FDS - 3);
            if (gem_fds[fd])
                close_fd(fd);
            break;
        case 6:
            if (hold_count < HOLDS) {
                struct drm_gem_object *obj;
                u64 va, size;
                ret = poulsback_bo_resolve(f, h, &obj, &va, &size);
                CHECK(ret == (handle_bo(f, h) ? 0 : -ENOENT));
                if (!ret)
                    holds[hold_count++] = (struct hold){obj, poulsback_vm_get(f->vm)};
            }
            break;
        case 7:
            if (hold_count) {
                u32 i = rnd(hold_count);
                job_free(&holds[i]);
                holds[i] = holds[--hold_count];
            }
            break;
        case 8: {
            struct poulsback_bo *bo = handle_bo(f, h);
            struct page **pages;
            u32 count;
            if (bo && pin_count < HOLDS) {
                ret = poulsback_bo_display_pin(&bo->base, &pages, &count);
                CHECK(ret == ((bo->flags & POULSBACK_BO_CPU_WC) && bo->vm_class != POULSBACK_VM_CODE
                                  ? 0
                                  : -EINVAL));
                if (!ret)
                    pins[pin_count++] = &bo->base;
            } else if (pin_count) {
                u32 i = rnd(pin_count);
                poulsback_bo_display_unpin(pins[i]);
                pins[i] = pins[--pin_count];
            }
            break;
        }
        case 9:
            if (!rnd(4)) {
                file_close(f);
                closes++;
            }
            break;
        }
        CHECK_LEDGER();
    }
    release_all();
    CHECK(closes > 0);
    CHECK_CLEAN();
}

/* 2D views (POULSBACK_BO_VIEW_2D): a 2D-class object over a CPU_WC GENERAL
 * parent's pages, non-snooped, sharing its reservation, charging nothing and
 * holding the parent; one per parent; every bad field and parent refused;
 * no export, CPU map or display use; a job's hold of the view keeps both past
 * every handle; each create step's fault unwinds. */
static int view(struct drm_file *f, u32 parent, u64 size, u32 *handle)
{
    struct poulsback_bo_create a = create_args(POULSBACK_BO_CLASS_2D, size, POULSBACK_BO_VIEW_2D);
    int ret;
    a.parent = parent;
    ret = poulsback_bo_create_ioctl(&dev, &a, f);
    if (!ret)
        *handle = a.handle;
    return ret;
}

static void test_view(void)
{
    const u64 size = 3 * PAGE_SIZE;
    struct poulsback_bo_create a;
    struct poulsback_bo_info out;
    struct poulsback_bo *pb, *vb;
    struct drm_gem_object *obj;
    u32 p = 0, wb = 0, d2 = 0, v = 0, v2 = 0, pde, pte;
    u64 total, va, sz;
    int fd;
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, size, POULSBACK_BO_CPU_WC, &p) == 0);
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, size, 0, &wb) == 0);
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_2D, size, POULSBACK_BO_CPU_WC, &d2) == 0);
    pb = handle_bo(&files[0], p);
    total = bo_total_bytes;
#define VIEW_ROW(change, err)                                                                      \
    do {                                                                                           \
        a = create_args(POULSBACK_BO_CLASS_2D, size, POULSBACK_BO_VIEW_2D);                        \
        a.parent = p;                                                                              \
        change;                                                                                    \
        CHECK(poulsback_bo_create_ioctl(&dev, &a, &files[0]) == (err));                            \
    } while (0)
    VIEW_ROW(a.abi = 0, -EINVAL);
    VIEW_ROW(a.bo_class = POULSBACK_BO_CLASS_GENERAL, -EINVAL);
    VIEW_ROW(a.bo_class = 99, -EINVAL);
    VIEW_ROW(a.flags |= POULSBACK_BO_CPU_WC, -EINVAL);
    VIEW_ROW(a.flags |= POULSBACK_BO_SCANOUT, -EINVAL);
    VIEW_ROW(a.flags |= 16, -EINVAL);
    VIEW_ROW(a.size = size - PAGE_SIZE, -EINVAL);
    VIEW_ROW(a.size = size + PAGE_SIZE, -EINVAL);
    VIEW_ROW(a.size = 0, -EINVAL);
    VIEW_ROW(a.handle = 1, -EINVAL);
    VIEW_ROW(a.gpu_va = 1, -EINVAL);
    VIEW_ROW(a.mmap_offset = 1, -EINVAL);
    for (u32 i = 1; i < ARRAY_SIZE(a.reserved); i++)
        VIEW_ROW(a.reserved[i] = 1, -EINVAL);
    VIEW_ROW(a.parent = 0, -ENOENT);
    VIEW_ROW(a.parent = GEM_HANDLES + 1, -ENOENT);
    VIEW_ROW(a.parent = wb, -EINVAL);               /* write-back */
    VIEW_ROW(a.parent = d2, -EINVAL);               /* already 2D */
    CHECK(view(&files[1], p, size, &v) == -ENOENT); /* another file's handle */
#undef VIEW_ROW
    CHECK(bo_total_bytes == total && kref_read(&pb->base.refcount) == 1 && !pb->view);
    CHECK_LEDGER();

    /* The view: the parent's pages at a 2D-class VA, non-snooped, no charge. */
    CHECK(view(&files[0], p, size, &v) == 0);
    vb = handle_bo(&files[0], v);
    CHECK(vb && vb != pb && vb->parent == pb && pb->view == vb && vb->pages == pb->pages &&
          vb->count == pb->count && vb->base.resv == pb->base.resv &&
          vb->base.size == pb->base.size && kref_read(&pb->base.refcount) == 2);
    CHECK(bo_total_bytes == total && bo_view_list.next == &vb->link);
    CHECK(info(&files[0], v, &out) == 0 && out.bo_class == POULSBACK_BO_CLASS_2D &&
          out.flags == (POULSBACK_BO_CPU_WC | POULSBACK_BO_VIEW_2D) && out.size == size &&
          out.mmap_offset == 0 && poulsback_vm_span_ok(POULSBACK_VM_2D, out.gpu_va, out.size) &&
          (out.features & POULSBACK_BO_FEATURE_2D_VIEW));
    for (u32 i = 0; i < vb->count; i++) {
        u32 want;
        poulsback_vm_peek(files[0].vm, out.gpu_va + (u64)i * PAGE_SIZE, &pde, &pte);
        CHECK(poulsback_vm_pte(page_to_phys(pb->pages[i]), 0, &want) == POULSBACK_VM_OK &&
              pte == want);
    }
    CHECK(info(&files[0], p, &out) == 0 && out.bo_class == POULSBACK_BO_CLASS_GENERAL);
    /* One view per parent; no view of a view. */
    CHECK(view(&files[0], p, size, &v2) == -EBUSY);
    CHECK(view(&files[0], v, size, &v2) == -EINVAL);
    CHECK(kref_read(&pb->base.refcount) == 2 && kref_read(&vb->base.refcount) == 1);
    /* No export, CPU map or display use. */
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], v, 0, &fd) == -EOPNOTSUPP &&
          gem_bufs_live == 0);
    {
        struct vm_area_struct vma = {.vm_flags = VM_SHARED | VM_MAYWRITE};
        struct page **pages;
        u32 count;
        CHECK(bo_mmap(&vb->base, &vma) == -EINVAL);
        CHECK(!poulsback_bo_is_display_source(&vb->base) && !poulsback_bo_is_scanout(&vb->base));
        CHECK(poulsback_bo_display_pin(&vb->base, &pages, &count) == -EINVAL);
        CHECK(!poulsback_bo_cpu_wb(&vb->base));
    }
    /* Not counted twice in a file's usage. */
    {
        u64 bytes;
        u32 objects, pinned;
        poulsback_bo_file_usage(&files[0], &bytes, &objects, &pinned);
        CHECK(bytes == 3 * size && objects == 3);
    }

    /* A job's hold of the view keeps the view and its parent past every handle. */
    CHECK(poulsback_bo_resolve(&files[0], v, &obj, &va, &sz) == 0 && obj == &vb->base);
    CHECK(drm_gem_handle_delete(&files[0], p) == 0 && drm_gem_handle_delete(&files[0], v) == 0);
    CHECK(kref_read(&pb->base.refcount) == 1 && kref_read(&vb->base.refcount) == 1);
    CHECK(!bo_mapping(pb, files[0].vm) && bo_mapping(vb, files[0].vm));
    CHECK(bo_total_bytes == total);
    /* Only that job holds the parent: reclaim counts its bytes, and a HOLD reports them once. */
    {
        const u64 room = bo_admission_room(bo_budget(), bo_total_bytes, bo_display_bytes, false);
        CHECK(bo_reclaim_may_fit(room + size, false) &&
              !bo_reclaim_may_fit(room + size + PAGE_SIZE, false));
        CHECK(poulsback_bo_held_bytes() == 0);
        vm_frozen = true;
        CHECK(poulsback_bo_held_bytes() == size);
        vm_frozen = false;
    }
    poulsback_vm_peek(files[0].vm, va, &pde, &pte);
    CHECK(pte != 0);
    poulsback_bo_release(obj, files[0].vm);
    poulsback_vm_peek(files[0].vm, va, &pde, &pte);
    CHECK(pte == 0 && bo_total_bytes == total - size && list_empty(&bo_view_list));

    /* The parent's handle outlives its view: a new view after the old one's end. */
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, size, POULSBACK_BO_CPU_WC, &p) == 0);
    pb = handle_bo(&files[0], p);
    CHECK(view(&files[0], p, size, &v) == 0);
    CHECK(drm_gem_handle_delete(&files[0], v) == 0 && !pb->view &&
          kref_read(&pb->base.refcount) == 1);
    CHECK(view(&files[0], p, size, &v) == 0 && pb->view);
    /* Imported into another file, the parent takes a view there once this one is gone. */
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], p, 0, &fd) == 0);
    {
        u32 imported = 0;
        CHECK(drm_gem_prime_fd_to_handle(&dev, &files[1], fd, &imported) == 0);
        CHECK(view(&files[1], imported, size, &v2) == -EBUSY);
        CHECK(drm_gem_handle_delete(&files[0], v) == 0);
        CHECK(view(&files[1], imported, size, &v2) == 0);
        CHECK(drm_gem_handle_delete(&files[1], v2) == 0 &&
              drm_gem_handle_delete(&files[1], imported) == 0);
    }
    close_fd(fd);
    drm_gem_handle_delete(&files[0], p);

    /* Each create step's fault unwinds: the object and the handle. */
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, size, POULSBACK_BO_CPU_WC, &p) == 0);
    pb = handle_bo(&files[0], p);
    {
        struct gem_fault *knobs[] = {&heap_fault, &gem_handle_fault};
        int module_refs;
        gem_rcu_grace();
        module_refs = gem_module.refs;
        for (u32 k = 0; k < ARRAY_SIZE(knobs); k++) {
            knobs[k]->in = 1;
            knobs[k]->error = -ENOMEM;
            CHECK(view(&files[0], p, size, &v) == -ENOMEM);
            knobs[k]->in = 0;
            gem_rcu_grace();
            CHECK(!pb->view && list_empty(&bo_view_list) && kref_read(&pb->base.refcount) == 1 &&
                  gem_module.refs == module_refs);
        }
    }
    drm_gem_handle_delete(&files[0], p);
    drm_gem_handle_delete(&files[0], wb);
    drm_gem_handle_delete(&files[0], d2);
    CHECK_CLEAN();
}

/* Without a 2D core: created, imported and viewed, an image lies in SGX545's range, and a depth
 * buffer beside it. */
static void test_sgx545_range(void)
{
    const struct poulsback_gpu kept = gem_gpu;
    const u64 size = 3 * PAGE_SIZE;
    struct poulsback_bo_info at[4];
    u32 image = 0, depth = 0, parent = 0, imported = 0, v = 0;
    int fd;
    gem_gpu.layout = &poulsback_vm_sgx545;
    gem_gpu.code_banks.windows = 4;
    gem_gpu.twod = false;
    for (int f = 0; f < FILES; f++)
        file_close(&files[f]);
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_2D, size, 0, &image) == 0);
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_DEPTH, size, 0, &depth) == 0);
    CHECK(create(&dev, &files[0], POULSBACK_BO_CLASS_GENERAL, size, POULSBACK_BO_CPU_WC, &parent) ==
          0);
    CHECK(view(&files[0], parent, size, &v) == 0);
    CHECK(drm_gem_prime_handle_to_fd(&dev, &files[0], image, 0, &fd) == 0);
    CHECK(drm_gem_prime_fd_to_handle(&dev, &files[1], fd, &imported) == 0);
    CHECK(info(&files[0], image, &at[0]) == 0 && info(&files[0], depth, &at[1]) == 0 &&
          info(&files[0], v, &at[2]) == 0 && info(&files[1], imported, &at[3]) == 0);
    for (unsigned i = 0; i < ARRAY_SIZE(at); i++)
        CHECK(at[i].gpu_va >= 0xf0000000ULL && at[i].gpu_va + at[i].size <= 0xfffff000ULL);
    CHECK(info(&files[0], parent, &at[0]) == 0 && at[0].gpu_va < 0xd0000000ULL);
    close_fd(fd);
    gem_gpu = kept;
    for (int f = 0; f < FILES; f++)
        file_close(&files[f]);
    CHECK_CLEAN();
}

int main(void)
{
    mutex_init(&dev.master_mutex);
    mutex_init(&code_page.lock);
    for (int f = 0; f < FILES; f++) {
        files[f].vm = poulsback_vm_create(&gem_gpu);
        masters[f].dev = &dev;
    }
    base_pages = mock_pages_live;
    base_heap = heap_live;
    base_kv = mock_kv_live;
    test_create_rows();
    test_create_faults(false);
    test_create_faults(true);
    test_budget();
    test_budget_loss_wakes();
    test_budget_release_wakes();
    test_budget_release_race();
    test_create_race();
    test_budget_query();
    test_budget_small_ram();
    test_display_budget();
    test_display_owner();
    test_info_rows();
    test_prime();
    test_prime_legacy();
    test_resolve();
    test_mmap();
    test_display();
    test_display_wait();
    test_read();
    test_code_write();
    test_code_doors();
    test_code_debug();
    test_rcu_free();
    test_view();
    test_sgx545_range();
    fuzz(20000);
    CHECK(mock_warnings == 0);
    test_hold();
    printf("bo: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
