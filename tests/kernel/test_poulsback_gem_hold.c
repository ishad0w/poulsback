// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* gma500 GEM owner retention (poulsback_gem_hold.c) on CPU models: the first hold lists
 * the object once, takes a device reference and a GEM reference only from a live object,
 * and moves the page array's module reference to the object, or takes a module reference
 * of its own, which may be refused; a later hold keeps the first; every hold records a
 * source fault; the retained list answers per device. */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "gem-hold check %u line %d: %s\n", checks, __LINE__, #x);              \
        }                                                                                          \
    } while (0)

typedef unsigned int u32;
typedef unsigned long long u64;
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define THIS_MODULE NULL
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))

struct list_head {
    struct list_head *next, *prev;
};
#define LIST_HEAD(name) struct list_head name = {&(name), &(name)}
static void list_add_tail(struct list_head *entry, struct list_head *head)
{
    entry->prev = head->prev;
    entry->next = head;
    head->prev->next = entry;
    head->prev = entry;
}
#define list_for_each_entry(pos, head, member)                                                     \
    for (pos = container_of((head)->next, __typeof__(*pos), member); &pos->member != (head);       \
         pos = container_of(pos->member.next, __typeof__(*pos), member))

struct mutex {
    bool held;
};
#define DEFINE_MUTEX(name) struct mutex name = {false}
static int mutexes_held;
static void mutex_lock(struct mutex *m)
{
    CHECK(!m->held);
    m->held = true;
    mutexes_held++;
}
static void mutex_unlock(struct mutex *m)
{
    CHECK(m->held);
    m->held = false;
    mutexes_held--;
}

struct device {
    int unused;
};
struct drm_device {
    struct device *dev;
    int refs;
};
struct kref {
    int count;
};
struct dma_resv {
    bool held;
};
struct drm_gem_object {
    struct drm_device *dev;
    struct kref refcount;
    struct dma_resv *resv;
};
struct psb_gem_object {
    struct drm_gem_object base;
    int in_gart;
    bool poulsback_held, poulsback_module_ref, poulsback_pages_module_ref, poulsback_put_after_free;
    struct list_head poulsback_hold_link;
};

/* Kernel calls: references and the reservation lock are counted, the module reference
 * may be refused, and the source epoch's last loss is recorded. */
static int module_refs, logged, faults;
static bool module_refused;
static struct drm_device *fault_dev;
static bool try_module_get(void *module)
{
    (void)module;
    if (module_refused)
        return false;
    module_refs++;
    return true;
}
static void drm_dev_get(struct drm_device *dev)
{
    dev->refs++;
}
static bool kref_get_unless_zero(struct kref *k)
{
    return k->count ? (k->count++, true) : false;
}
static void dma_resv_lock(struct dma_resv *resv, void *ctx)
{
    CHECK(!resv->held && !ctx);
    resv->held = true;
}
static void dma_resv_unlock(struct dma_resv *resv)
{
    CHECK(resv->held);
    resv->held = false;
}
#define dma_resv_assert_held(resv) CHECK((resv)->held)
static char last_line[128];
__attribute__((format(printf, 2, 3))) static void dev_err(struct device *device, const char *format,
                                                          ...)
{
    va_list arguments;
    (void)device;
    va_start(arguments, format);
    (void)vsnprintf(last_line, sizeof(last_line), format, arguments);
    va_end(arguments);
    logged++;
}
#include "sgx535_source_epoch.h"
void sgx535_epoch_lost(struct drm_device *dev, u32 reason)
{
    /* The source's loss takes its own locks: never under the holds mutex. */
    CHECK(reason == SGX535_EPOCH_FAULT && !mutexes_held);
    fault_dev = dev;
    faults++;
}

/* As gma500's gem.h declares them. */
void poulsback_gem_hold(struct psb_gem_object *pobj, int error);
void poulsback_gem_hold_locked(struct psb_gem_object *pobj, int error);
bool psb_gem_retained(struct drm_device *dev);
#include "poulsback_gem_hold.c"

static struct drm_device dev_a, dev_b;

static void object(struct psb_gem_object *o, struct drm_device *dev, struct dma_resv *resv,
                   int refs)
{
    *o = (struct psb_gem_object){.base = {.dev = dev, .refcount = {refs}, .resv = resv}};
}
static bool locks_free(struct dma_resv *resv)
{
    return !poulsback_gem_holds_lock.held && !resv->held;
}

static void test_first_hold_transfers_pages_ref(void)
{
    static struct psb_gem_object o;
    static struct dma_resv resv;
    object(&o, &dev_a, &resv, 1);
    o.poulsback_pages_module_ref = true;
    CHECK(!psb_gem_retained(&dev_a));
    poulsback_gem_hold(&o, -EIO);
    CHECK(locks_free(&resv));
    CHECK(o.poulsback_held && o.poulsback_module_ref && !o.poulsback_pages_module_ref);
    CHECK(!module_refs && dev_a.refs == 1 && o.base.refcount.count == 2 && logged == 1);
    CHECK(faults == 1 && fault_dev == &dev_a);
    CHECK(psb_gem_retained(&dev_a) && !psb_gem_retained(&dev_b));
    /* A second hold keeps the first: one entry, one reference each, a fault per hold. */
    poulsback_gem_hold(&o, -EIO);
    CHECK(dev_a.refs == 1 && o.base.refcount.count == 2);
    CHECK(logged == 1 && faults == 2 && o.poulsback_hold_link.next == &poulsback_gem_holds);
}

static void test_module_reference(void)
{
    static struct psb_gem_object freed_after, own, refused;
    static struct dma_resv resv;
    /* A page array to be put after free also hands its module reference over. */
    object(&freed_after, &dev_b, &resv, 1);
    freed_after.poulsback_put_after_free = true;
    poulsback_gem_hold(&freed_after, 0);
    CHECK(freed_after.poulsback_module_ref && !freed_after.poulsback_put_after_free &&
          !module_refs);
    CHECK(psb_gem_retained(&dev_b));
    /* No page reference: the hold takes a module reference of its own. */
    object(&own, &dev_b, &resv, 1);
    poulsback_gem_hold(&own, 0);
    CHECK(own.poulsback_module_ref && module_refs == 1 && strstr(last_line, " module=1 "));
    /* Refused: the object is held without one, also after a later hold. */
    object(&refused, &dev_b, &resv, 1);
    module_refused = true;
    poulsback_gem_hold(&refused, 0);
    CHECK(refused.poulsback_held && !refused.poulsback_module_ref && locks_free(&resv));
    CHECK(strstr(last_line, " module=0 ")); /* the log says that nothing pins the module's text */
    module_refused = false;
    poulsback_gem_hold(&refused, 0);
    CHECK(!refused.poulsback_module_ref && module_refs == 1);
}

static void test_dead_object(void)
{
    static struct psb_gem_object dead;
    static struct dma_resv resv;
    int refs = dev_a.refs;
    /* A zero GEM reference is not brought back: the hold keeps the object listed only. */
    object(&dead, &dev_a, &resv, 0);
    dead.poulsback_pages_module_ref = true;
    poulsback_gem_hold(&dead, 0);
    CHECK(dead.base.refcount.count == 0);
    CHECK(dead.poulsback_module_ref && dev_a.refs == refs + 1);
}

int main(void)
{
    test_first_hold_transfers_pages_ref();
    test_module_reference();
    test_dead_object();
    printf("gem-hold: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
