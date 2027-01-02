// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Exact GEM bodies of kernel/gma500/gem.c, from the sources (tools/check-display-gtt.py) or as a
 * kernel build compiled them (tools/check-gem-policy.py): an object's making, its pins and its end.
 * Explicit CPU policy mocks, no MMIO/PAT/page table. Caller/module, full-owner retention and cleanup
 * order are separate witnesses. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

typedef uint32_t u32;
typedef unsigned long long u64;
struct page {
    unsigned int identity;
};
struct kref {
    unsigned int refs;
};
struct resource {
    bool live;
};
struct drm_psb_private {
    struct {
        u32 gatt_start;
    } gtt;
    void *mmu;
    bool poulsback_sleep_prepared, poulsback_display_cycling;
    unsigned int poulsback_display_users, poulsback_display_bindings;
};
struct drm_device {
    void *dev;
    struct drm_psb_private *private;
    unsigned int refs;
    int event_lock;
};
struct drm_gem_object_funcs;
struct address_space {
    unsigned int gfp;
};
struct file {
    struct address_space *f_mapping;
};
struct drm_gem_object {
    struct drm_device *dev;
    void *resv;
    struct file *filp;
    const struct drm_gem_object_funcs *funcs;
    struct kref refcount;
    size_t size;
};
struct vm_operations_struct {
    int unused;
};
struct drm_gem_object_funcs {
    void (*free)(struct drm_gem_object *);
    void (*export)(void);
    void (*mmap)(void);
    const struct vm_operations_struct *vm_ops;
};
struct list_head {
    struct list_head *next, *prev;
};
struct psb_gem_object {
    struct drm_gem_object base;
    struct resource resource;
    u32 offset;
    int in_gart;
    bool stolen, mmapping;
    struct page **pages;
    struct list_head poulsback_hold_link;
    bool poulsback_held, poulsback_pages_module_ref, poulsback_freeing, poulsback_put_after_free;
    int poulsback_display_pins;
};
#define LIST_HEAD(name) struct list_head name = {&name, &name}
#define DEFINE_MUTEX(name) int name
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define list_for_each_entry(p, h, m)                                                               \
    for ((p) = container_of((h)->next, __typeof__(*(p)), m); &(p)->m != (h);                       \
         (p) = container_of((p)->m.next, __typeof__(*(p)), m))
static void list_add_tail(struct list_head *p, struct list_head *head)
{
    p->prev = head->prev;
    p->next = head;
    head->prev->next = p;
    head->prev = p;
}
static void mutex_lock(int *p)
{
    assert(!*p);
    *p = 1;
}
static void mutex_unlock(int *p)
{
    assert(*p);
    *p = 0;
}

static struct {
    unsigned int refs, gets, puts, pages_get, pages_put, wc, wb;
    unsigned int gtt_insert, gtt_remove, gem_release, resource_release, frees, kref_get;
    unsigned int losses, warnings, begins, ends;
    bool going, external, outer_free, ever_published, race_hold, resv_locked;
    bool delayed_unpin;
    int begin_error, resv_error, pages_error, wc_error, wb_error;
    int store_error; /* the gated GTT store's refusal (a source loss) */
    struct psb_gem_object *owner;
} model;
static unsigned int checks, scenarios;
static struct drm_psb_private private;
static struct drm_device device;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        assert(x);                                                                                 \
    } while (0)
#define PAGE_SIZE 4096U
#define PSB_MMU_CACHED_MEMORY 1
#define POULSBACK_EPOCH_FAULT 8
#define POULSBACK_EPOCH_REMOVE 4
#define THIS_MODULE ((void *)1)
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define WARN_ON(x) ((x) ? (++model.warnings, true) : false)
#define drm_WARN_ONCE(d, x, ...) WARN_ON(x)
/* Arguments are type-checked and read, never printed. */
#define dev_err(d, ...) ((void)(d), (void)sizeof(printf(__VA_ARGS__)))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define spin_lock_irqsave(lock, flags) ((flags) = 0, mutex_lock(lock))
#define spin_unlock_irqrestore(lock, flags) ((void)(flags), mutex_unlock(lock))
#define dma_resv_assert_held(r) assert(model.resv_locked)
static struct drm_psb_private *to_drm_psb_private(struct drm_device *d)
{
    return d->private;
}
static struct psb_gem_object *to_psb_gem_object(struct drm_gem_object *o)
{
    return container_of(o, struct psb_gem_object, base);
}
static bool try_module_get(void *p)
{
    (void)p;
    model.gets++;
    if (model.going)
        return false;
    model.refs++;
    return true;
}
static void __module_get(void *p)
{
    (void)p;
    model.gets++;
    model.refs++;
}
static void module_put(void *p)
{
    (void)p;
    assert(model.refs);
    if (model.outer_free && model.ever_published)
        assert(model.frees);
    model.refs--;
    model.puts++;
}
static void drm_dev_get(struct drm_device *d)
{
    d->refs++;
}
static bool kref_get_unless_zero(struct kref *k)
{
    model.kref_get++;
    if (!k->refs)
        return false;
    k->refs++;
    return true;
}
static void poulsback_epoch_lost(struct drm_device *d, unsigned int reason)
{
    (void)d;
    assert(reason == POULSBACK_EPOCH_FAULT);
    model.losses++;
}
void poulsback_gem_hold(struct psb_gem_object *, int);
void psb_gem_unpin(struct psb_gem_object *);
static int poulsback_epoch_external_begin(struct drm_device *d)
{
    (void)d;
    model.begins++;
    if (model.begin_error)
        return model.begin_error;
    assert(!model.external);
    model.external = true;
    if (model.race_hold) {
        model.race_hold = false;
        poulsback_gem_hold(model.owner, -ECANCELED);
    }
    return 0;
}
static int poulsback_epoch_external_end(struct drm_device *d)
{
    (void)d;
    assert(model.external);
    model.external = false;
    model.ends++;
    return 0;
}
static int dma_resv_lock(void *r, void *context)
{
    (void)r;
    (void)context;
    assert(!model.resv_locked);
    if (model.delayed_unpin) {
        int error = model.begin_error;
        model.delayed_unpin = false;
        model.begin_error = 0;
        psb_gem_unpin(model.owner); /* Another valid pin retires before HOLD. */
        model.begin_error = error;
    }
    if (model.resv_error) {
        int error = model.resv_error;
        model.resv_error = 0;
        return error;
    }
    model.resv_locked = true;
    return 0;
}
static void dma_resv_unlock(void *r)
{
    (void)r;
    assert(model.resv_locked);
    model.resv_locked = false;
}
static struct page **drm_gem_get_pages(struct drm_gem_object *o)
{
    struct page **p;
    size_t count = o->size / PAGE_SIZE;
    assert(model.refs && model.external);
    model.pages_get++;
    if (model.pages_error)
        return (void *)(intptr_t)model.pages_error;
    p = calloc(count, sizeof(*p));
    assert(p);
    for (size_t i = 0; i < count; i++) {
        p[i] = calloc(1, sizeof(**p));
        assert(p[i]);
        p[i]->identity = (unsigned int)i + 1;
    }
    return p;
}
static void drm_gem_put_pages(struct drm_gem_object *o, struct page **p, bool dirty, bool accessed)
{
    (void)dirty;
    (void)accessed;
    assert(model.refs && p && model.external);
    model.pages_put++;
    for (size_t i = 0; i < o->size / PAGE_SIZE; i++)
        free(p[i]);
    free(p);
}
static int set_pages_array_wc(struct page **p, unsigned int n)
{
    assert(p && n && model.refs && model.external && model.owner->poulsback_pages_module_ref);
    model.ever_published = true;
    model.wc++;
    return model.wc_error;
}
static int set_pages_array_wb(struct page **p, unsigned int n)
{
    assert(p && n && model.refs && model.external && model.owner->poulsback_pages_module_ref);
    model.wb++;
    return model.wb_error;
}
static int poulsback_set_pages(struct page **p, int n, int (*set)(struct page **, unsigned int))
{
    return set(p, (unsigned int)n);
}
/* poulsback_display_gtt_store: a first pin's words need a loss-free source
 * at any epoch, a final unpin's tolerate a drained REMOVE alone;
 * store_error refuses before the first word. */
static int poulsback_display_gtt_store(struct drm_device *d, u64 epoch, u32 tolerated,
                                       const struct resource *r, struct page **p, u32 *stored)
{
    (void)d;
    assert(r->live && model.refs && model.external && !epoch && !stored);
    assert(tolerated == (p ? 0 : POULSBACK_EPOCH_REMOVE));
    if (model.store_error)
        return model.store_error;
    if (p)
        model.gtt_insert++;
    else
        model.gtt_remove++;
    return 0;
}
static void drm_gem_object_release(struct drm_gem_object *o)
{
    (void)o;
    if (model.ever_published)
        assert(model.refs);
    model.gem_release++;
}
static void release_resource(struct resource *r)
{
    assert(r->live);
    if (model.ever_published)
        assert(model.refs);
    r->live = false;
    model.resource_release++;
}
static void mock_kfree(struct psb_gem_object *p)
{
    if (model.ever_published)
        assert(model.refs);
    model.frees++;
    free(p);
}
#define kfree(p) mock_kfree(p)
/* What psb_gem_create takes, each step refused in turn: the object's memory, its range of the GTT and
 * its pages' file. */
static struct {
    bool no_memory;
    int range_error, file_error;
    unsigned int align;
    u64 range_size;
    bool stolen;
} making;
static struct address_space pages_of;
static struct file pages_file = {&pages_of};
#define ERR_PTR(error) ((void *)(intptr_t)(error))
#define kzalloc_obj(obj) (making.no_memory ? NULL : calloc(1, sizeof(obj)))
#define roundup(x, to) (((x) + (to) - 1) / (to) * (to))
#define INIT_LIST_HEAD(head) ((head)->next = (head)->prev = (head))
#define GFP_KERNEL 1U
#define __GFP_DMA32 2U
static int psb_gtt_allocate_resource(struct drm_psb_private *p, struct resource *r,
                                     const char *name, u64 size, u32 align, bool stolen,
                                     u32 *offset)
{
    assert(p == device.private && !strcmp(name, "object") && !r->live);
    if (making.range_error)
        return making.range_error;
    making.range_size = size;
    making.align = align;
    making.stolen = stolen;
    r->live = true;
    *offset = 0x123000;
    return 0;
}
static void drm_gem_private_object_init(struct drm_device *d, struct drm_gem_object *o, size_t size)
{
    *o = (struct drm_gem_object){.dev = d, .funcs = o->funcs, .refcount = {1}, .size = size};
}
static int drm_gem_object_init(struct drm_device *d, struct drm_gem_object *o, size_t size)
{
    if (making.file_error)
        return making.file_error;
    drm_gem_private_object_init(d, o, size);
    o->filp = &pages_file;
    return 0;
}
static void mapping_set_gfp_mask(struct address_space *mapping, unsigned int gfp)
{
    mapping->gfp = gfp;
}
static void psb_gem_export(void)
{
}
static void psb_gem_mmap(void)
{
}
static const struct vm_operations_struct psb_gem_vm_ops;
/* kernel/gem/poulsback_gem_hold.c without its includes. */
#include "poulsback_gem_hold.current.inc"
#include "gem-entrypoints.current.inc"

static struct psb_gem_object *new_owner(bool stolen)
{
    struct psb_gem_object *p;
    model = (__typeof__(model)){.refs = 1};
    private = (struct drm_psb_private){0};
    device = (struct drm_device){.dev = &device, .private = &private, .refs = 1};
    poulsback_gem_holds.next = poulsback_gem_holds.prev = &poulsback_gem_holds;
    scenarios++;
    p = calloc(1, sizeof(*p));
    assert(p);
    p->base = (struct drm_gem_object){.dev = &device, .size = 8192, .refcount = {1}};
    p->resource.live = true;
    p->stolen = stolen;
    p->in_gart = stolen ? 1 : 0;
    p->poulsback_hold_link.next = p->poulsback_hold_link.prev = &p->poulsback_hold_link;
    model.owner = p;
    return p;
}
static void final_free(struct psb_gem_object *p)
{
    p->base.refcount.refs = 0;
    model.outer_free = true;
    psb_gem_free_object(&p->base);
    model.outer_free = false;
}
static void discard_cpu_hold(struct psb_gem_object *p)
{
    /* Explicit heap/mock state only; never a physical cleanup operation. */
    if (p->pages) {
        for (size_t i = 0; i < p->base.size / PAGE_SIZE; i++)
            free(p->pages[i]);
        free(p->pages);
    }
    free(p);
    poulsback_gem_holds.next = poulsback_gem_holds.prev = &poulsback_gem_holds;
}
static void check_held(struct psb_gem_object *p)
{
    CHECK(p->poulsback_held && !p->poulsback_pages_module_ref);
    CHECK(p->resource.live && psb_gem_retained(&device) && device.refs == 2);
    CHECK(model.refs == 2 && model.losses && !model.pages_put && !model.resource_release &&
          !model.frees);
}
/* An object from its making to its end. Stolen memory is in the GTT from the start and has no file of
 * pages, and the other's pages lie where the GTT's 32-bit words reach them. */
static void life(bool stolen)
{
    struct psb_gem_object *p;

    free(new_owner(stolen));
    making = (__typeof__(making)){0};
    pages_of.gfp = 0;
    p = psb_gem_create(&device, 2 * PAGE_SIZE + 1, "object", stolen, 1 << 16);
    CHECK(!IS_ERR(p) && p->base.dev == &device && p->base.size == 3 * PAGE_SIZE);
    CHECK(making.range_size == 3 * PAGE_SIZE && making.align == 1 << 16);
    CHECK(making.stolen == stolen && p->stolen == stolen && p->offset == 0x123000);
    CHECK(p->in_gart == stolen && !p->pages && !p->mmapping && !p->poulsback_held);
    CHECK(pages_of.gfp == (stolen ? 0 : GFP_KERNEL | __GFP_DMA32));
    CHECK(p->poulsback_hold_link.next == &p->poulsback_hold_link);
    model.owner = p;
    CHECK(!psb_gem_pin(p) && p->in_gart == (stolen ? 2 : 1));
    psb_gem_unpin(p);
    p->base.refcount.refs = 0;
    p->base.funcs->free(&p->base); /* as the last reference does */
    CHECK(model.frees == 1 && model.resource_release == 1 && model.gem_release == 1);
    CHECK(model.refs == 1 && !model.losses && !model.warnings);
}
static void life_refused(void)
{
    static const struct {
        bool no_memory;
        int range_error, file_error, ret;
        unsigned int frees, releases;
    } rows[] = {{true, 0, 0, -ENOMEM, 0, 0},
                {false, -EBUSY, 0, -EBUSY, 1, 0},
                {false, 0, -ENFILE, -ENFILE, 1, 1}};

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        free(new_owner(false));
        making = (__typeof__(making)){.no_memory = rows[i].no_memory,
                                      .range_error = rows[i].range_error,
                                      .file_error = rows[i].file_error};
        CHECK(PTR_ERR(psb_gem_create(&device, PAGE_SIZE, "object", false, PAGE_SIZE)) ==
              rows[i].ret);
        CHECK(model.frees == rows[i].frees && model.resource_release == rows[i].releases);
        CHECK(!model.gem_release);
    }
    making = (__typeof__(making)){0};
}
int main(void)
{
    struct psb_gem_object *p = new_owner(false);
    private.poulsback_sleep_prepared = true;
    CHECK(psb_gem_pin(p) == -EBUSY && !model.begins && !model.pages_get);
    CHECK(!private.poulsback_display_users && !model.gtt_insert);
    private.poulsback_sleep_prepared = false;
    CHECK(!psb_gem_pin(p) && p->in_gart == 1 && model.refs == 2 && p->poulsback_pages_module_ref);
    /* The published binding counts its display user (system sleep parks it). */
    CHECK(private.poulsback_display_users == 1 && private.poulsback_display_bindings == 1);
    CHECK(!psb_gem_pin(p) && p->in_gart == 2 && model.gets == 1);
    CHECK(private.poulsback_display_users == 1 && private.poulsback_display_bindings == 1);
    psb_gem_unpin(p);
    CHECK(p->in_gart == 1 && !model.pages_put && model.refs == 2);
    CHECK(private.poulsback_display_users == 1 && private.poulsback_display_bindings == 1);
    psb_gem_unpin(p);
    CHECK(!p->pages && !p->poulsback_pages_module_ref && model.refs == 1);
    CHECK(model.wc == 1 && model.wb == 1 && model.pages_put == 1);
    CHECK(model.gtt_insert == 1 && model.gtt_remove == 1);
    CHECK(!private.poulsback_display_users && !private.poulsback_display_bindings);
    final_free(p);
    CHECK(model.frees == 1 && model.resource_release == 1 && model.gem_release == 1);

    p = new_owner(false);
    model.going = true;
    model.refs = 0;
    CHECK(psb_gem_pin(p) == -ENODEV && !p->pages && !p->poulsback_pages_module_ref);
    CHECK(!model.pages_get && !model.wc && !model.gtt_insert && !model.losses);
    CHECK(!private.poulsback_display_users);
    final_free(p);
    CHECK(model.frees == 1 && !model.puts);

    p = new_owner(false);
    model.pages_error = -ENOMEM;
    CHECK(psb_gem_pin(p) == -ENOMEM && model.refs == 1 && model.puts == 1 && !p->poulsback_held);
    CHECK(!model.wc && !model.gtt_insert && !p->poulsback_pages_module_ref);
    CHECK(!private.poulsback_display_users);
    final_free(p);

    p = new_owner(false);
    model.wc_error = -EIO;
    CHECK(psb_gem_pin(p) == -EIO);
    check_held(p);
    CHECK(model.gets == 1 && !model.gtt_insert);
    CHECK(!private.poulsback_display_users);
    final_free(p);
    CHECK(!model.frees && !model.gem_release);
    discard_cpu_hold(p);

    /* A source loss refuses the gated GTT store: the pages
     * stay held, no WB transition follows a refused removal. */
    p = new_owner(false);
    model.store_error = -ESTALE;
    CHECK(psb_gem_pin(p) == -ESTALE);
    check_held(p);
    CHECK(model.wc == 1 && !model.gtt_insert && !private.poulsback_display_users);
    discard_cpu_hold(p);
    p = new_owner(false);
    CHECK(!psb_gem_pin(p));
    model.store_error = -ESTALE;
    psb_gem_unpin(p);
    check_held(p);
    CHECK(!model.gtt_remove && !model.wb && !model.pages_put);
    discard_cpu_hold(p);

    p = new_owner(false);
    CHECK(!psb_gem_pin(p));
    model.wb_error = -EIO;
    psb_gem_unpin(p);
    check_held(p);
    CHECK(model.gets == 1 && model.gtt_remove == 1 && model.wb == 1);
    CHECK(private.poulsback_display_users == 1);
    discard_cpu_hold(p);

    p = new_owner(false);
    CHECK(!psb_gem_pin(p));
    model.begin_error = -EBUSY;
    psb_gem_unpin(p);
    check_held(p);
    CHECK(model.gets == 1 && !model.gtt_remove && !model.wb);
    discard_cpu_hold(p);

    p = new_owner(false);
    CHECK(!psb_gem_pin(p));
    model.resv_error = -EDEADLK;
    psb_gem_unpin(p);
    /* Explicit unexpected-lock-error model, not a reachable NULL-context
     * ww-mutex failure claim: the object is retained with its pages, without
     * any cache or PTE cleanup. */
    check_held(p);
    CHECK(model.gets == 1 && !model.gtt_remove && !model.wb && !model.external);
    final_free(p);
    CHECK(!model.frees && !model.pages_put && p->resource.live);
    discard_cpu_hold(p);

    p = new_owner(false);
    CHECK(!psb_gem_pin(p));
    p->mmapping = true;
    final_free(p);
    CHECK(model.refs == 1 && model.puts == 1 && model.pages_put == 1);
    CHECK(model.frees == 1 && model.resource_release == 1 && model.gem_release == 1 &&
          !model.kref_get);

    p = new_owner(false);
    CHECK(!psb_gem_pin(p));
    final_free(p);
    check_held(p);
    CHECK(!p->base.refcount.refs && model.kref_get == 1);
    CHECK(!model.frees && !model.gem_release);
    discard_cpu_hold(p);

    p = new_owner(true);
    model.going = true;
    model.refs = 0;
    psb_gem_unpin(p);
    CHECK(!p->in_gart && !model.gets && !model.wc && !model.gtt_remove);
    final_free(p);
    CHECK(model.frees == 1 && model.resource_release == 1 && !model.puts);

    /* In the module's exit too, the held object takes its reference. */
    p = new_owner(true);
    model.going = true;
    model.begin_error = -EBUSY;
    psb_gem_unpin(p);
    check_held(p);
    CHECK(model.gets == 1 && !model.wc && !model.gtt_remove);
    final_free(p); /* stolen memory too stays the held object's */
    CHECK(!model.frees && !model.gem_release && p->resource.live);
    discard_cpu_hold(p);

    p = new_owner(false);
    CHECK(!psb_gem_pin(p));
    model.race_hold = true;
    CHECK(psb_gem_pin(p) == -EBUSY);
    check_held(p);
    CHECK(model.gets == 1 && model.wc == 1 && model.gtt_insert == 1);
    discard_cpu_hold(p);

    p = new_owner(false);
    CHECK(!psb_gem_pin(p) && !psb_gem_pin(p));
    model.begin_error = -EBUSY;
    model.delayed_unpin = true;
    psb_gem_unpin(p); /* Failed admission, valid other unpin, locked latch. */
    CHECK(p->in_gart == 1 && !model.delayed_unpin && !model.resv_locked);
    check_held(p);
    CHECK(!model.gtt_remove && !model.wb && model.gets == 1);
    CHECK(psb_gem_pin(p) == -EBUSY && p->in_gart == 1);
    final_free(p);
    CHECK(!model.frees && !model.pages_put && p->resource.live);
    discard_cpu_hold(p);
    life(false);
    life(true);
    life_refused();
    printf(
        "PASS exact production GEM: %u checks / %u CPU scenarios; no hardware or module-manager proof\n",
        checks, scenarios);
    return 0;
}
