// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_resource.h"
#include "poulsback_engine.h"
#include "poulsback_image.h"
#include "poulsback_metrics.h"
#include "poulsback_fence.h"
#include "poulsback_gpu_caps.h"
#include "poulsback_refuse.h"
#include "poulsback_scanout.h"
#include "poulsback_selfcheck.h"
#include "poulsback_slab.h"
#include "poulsback_texture.h"
#include "sgx_frame_core.h"
#include "pipe/p_screen.h"
#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "frontend/winsys_handle.h"
#include "util/u_atomic.h"
#include "util/u_inlines.h"
#include "util/u_range.h"
#include "util/u_transfer.h"
#include "util/format/u_format.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <time.h>

/* A frame's jobs sample one version of a shadow, and at most the engine's slots are in flight. With
 * the version a whole rebuild gives up before it takes a spare, one of these is free. */
#define SHADOW_SPARES (POULSBACK_ENGINE_FRAME_SLOTS + 1u)
/* The boxes of level 0 that a shadow's refresh keeps apart (mark_shadow_box_locked). */
#define SHADOW_BOXES 8u

struct poulsback_resource {
    struct pipe_resource base;
    uint64_t serial;
    struct poulsback_resource *next;
    struct poulsback_ws_image *image;
    /* the storage before the last rename, for the next one: a job may still sample it */
    struct poulsback_ws_image *image_spare;
    struct poulsback_ws_depth *native_depth;
    /* a use that reads the planes as rows came first (poulsback_resource_depth_untile) */
    bool depth_linear;
    int native_depth_error;
    struct poulsback_image_info info; /* all zero for a texture or a plane */
    uint64_t storage_bytes;
    enum pipe_format format;
    /* a texture in EMGD's layouts (poulsback_texture.h): IMAGE holds its bytes */
    struct sgx535_texture_layout *texture;
    struct poulsback_depth_capture_description depth_capture;
    struct poulsback_slab_entry *storage; /* a buffer's; cpu is its address */
    uint8_t *cpu;
    size_t cpu_bytes;
    unsigned mapped, named; /* transfers open on it, and those of map_named among them */
    /* The hull of the bytes ever written; a write elsewhere needs no rename or wait. WRITES counts
     * a buffer's CPU writes, and RANGES are the index ranges scanned since the last. */
    struct util_range valid;
    uint32_t writes;
    /* How many more fetches of a buffer written in parts may be copied, until its next write; the
     * domain counts the buffers with some (buffer_copies). */
    unsigned copied_fetches;
    /* An invalidation could not replace busy storage: until a write does, or finds it idle,
     * unsynchronized writes are synchronized. */
    bool kept_busy;
    uint32_t depth_writes;
    struct poulsback_depth_history depth_history;
    struct poulsback_index_range ranges[POULSBACK_INDEX_RANGES];
    unsigned range_next;
    bool destroy_pending;
    bool external; /* imported or exported, so never renamed */
    /* a texture's own storage, write-back as made, may still move
     * (poulsback_resource_texture_move); the picture in which a draw first read it, or 0 */
    bool move_due;
    /* a job wrote it after it had been packed: it keeps a BO of its own, as the next picture may
     * write it again and each way is a copy */
    bool unpacked;
    /* the rows of a poulsback_texture_drawn_square() that no job has drawn into yet
     * (poulsback_resource_target), and whether nobody had its storage so far */
    bool square_due, unused;
    uint32_t move_asked;
    uint32_t targets; /* poulsback_resource_targets */
    /* made here for scanout: a refused KMS handle on a KMS fd is reported */
    bool scanout_bound;
    /* An imported video plane: R8 or R8G8 bytes from PLANE_OFFSET in IMAGE, or another format of
     * plane_import, at TEXTURE's explicit pitch. Sampled only: no CPU map, view or render, and no
     * export but its KMS handle. */
    bool plane;
    uint32_t plane_offset;
    bool has_shadow;
    bool shadow_disqualified;
    uint32_t shadow_dirty_mask;
    uint64_t shadow_gen;
    struct sgx535_texture_layout shadow_texture;
    struct poulsback_ws_image *shadow_image;
    /* Shadows that rebuilds gave up, the oldest first, each with its allocation. A job may still
     * sample one. */
    struct {
        struct poulsback_ws_image *image;
        uint32_t alloc;
    } shadow_spare[SHADOW_SPARES];
    uint8_t shadow_spares;
    uint32_t shadow_alloc;
    /* an apron copy; the completed jobs at its last build, and the rebuilds within APRON_HOT_JOBS
     * of one */
    bool shadow_apron, apron_built;
    /* a natural-pitch copy of an import, built for frame COPY_FRAME */
    bool shadow_copy;
    bool shadow_container; /* a POT shadow holding each level unscaled */
    bool shadow_resampled; /* a filtered read took the container's storage: no container again */
    /* The texels changed after a shadow was built: every later shadow is write-back
     * (shadow_placement). */
    bool shadow_changed;
    uint64_t copy_frame;
    uint8_t apron_strikes;
    uint64_t apron_clock;
    uint8_t zs_valid_mask;
    /* a slice's writer, until its resolve is queued */
    struct pipe_context *slice_owner;
    bool slice_held;
    /* the context that renders one of the levels through a staging image, until stage_end */
    struct pipe_context *stage_owner;
    bool stage_held;
    struct pipe_scissor_state damage;
    bool damaged;
    /* level 0's texels written since the shadow's last build, while its dirty bit is set */
    uint8_t shadow_dirty_count;
    struct sgx535_texture_box shadow_dirty[SHADOW_BOXES];
};
static atomic_uint_fast64_t next_resource_serial = 1;
uint32_t poulsback_resource_layouts;
static struct poulsback_resource *resource_alloc(void)
{
    struct poulsback_resource *r = CALLOC_STRUCT_CL(poulsback_resource);
    if (r)
        r->serial = atomic_fetch_add_explicit(&next_resource_serial, 1, memory_order_relaxed);
    return r;
}
/* The rectangles come bottom-up from EGL. Only their bounds are kept; none, or rectangles that
 * cover nothing, is the whole target. What a frame does with them:
 * docs/internals/mesa/frames.md#region-frames. */
static void set_damage_region(struct pipe_screen *screen, struct pipe_resource *base,
                              unsigned nrects, const struct pipe_box *rects)
{
    struct poulsback_resource *r = (struct poulsback_resource *)base;
    struct pipe_scissor_state d = {UINT16_MAX, UINT16_MAX, 0, 0};
    (void)screen;
    for (unsigned i = 0; i < nrects; i++) {
        const int64_t w = base->width0, h = base->height0, bottom = h - (int64_t)rects[i].y;
        const int64_t x0 = MAX2((int64_t)rects[i].x, 0);
        const int64_t x1 = MIN2((int64_t)rects[i].x + rects[i].width, w);
        const int64_t y0 = MAX2(bottom - rects[i].height, 0), y1 = MIN2(bottom, h);
        if (x0 >= x1 || y0 >= y1)
            continue;
        d.minx = (uint16_t)MIN2(d.minx, x0), d.miny = (uint16_t)MIN2(d.miny, y0);
        d.maxx = (uint16_t)MAX2(d.maxx, x1), d.maxy = (uint16_t)MAX2(d.maxy, y1);
    }
    r->damaged = d.minx < d.maxx;
    r->damage = d;
}
bool poulsback_resource_damage(const struct pipe_resource *base, struct pipe_scissor_state *out)
{
    const struct poulsback_resource *r = (const struct poulsback_resource *)base;
    if (!r || !r->damaged)
        return false;
    *out = r->damage;
    return true;
}
uint64_t poulsback_resource_serial(const struct pipe_resource *r)
{
    return r ? ((const struct poulsback_resource *)r)->serial : 0;
}
uint32_t *poulsback_resource_depth_writes(struct pipe_resource *r)
{
    return &((struct poulsback_resource *)r)->depth_writes;
}
struct poulsback_depth_history *poulsback_resource_depth_history(struct pipe_resource *r)
{
    return &((struct poulsback_resource *)r)->depth_history;
}
uint32_t *poulsback_resource_targets(struct pipe_resource *r)
{
    return &((struct poulsback_resource *)r)->targets;
}
struct poulsback_transfer {
    struct pipe_transfer base;
    struct poulsback_transfer *next;
    struct poulsback_resource *owner;
    pthread_t thread; /* the mapping thread */
    bool held;
    bool named;       /* map_named */
    uint64_t flushed; /* the bytes that its flushes named, for the slab's count at the unmap */
    void *staging, *storage; /* a layout texture's or Z16 copy in linear rows; its storage's map */
    size_t staging_bytes;    /* a layout texture's copy: its size, for the domain's spare */
    uint32_t planes_stride;  /* a Z16 copy's depth planes: bytes per row of storage */
};
/* The buffer storage that an open frame reads, pinned until the frame is submitted or dropped. The
 * completion report can then count submitted jobs only, and another context's open frame holds
 * nothing but its own storage. */
struct pinned_frame {
    struct pinned_frame *next;
    uint64_t sequence;
    unsigned count, size;
    struct poulsback_slab_entry **entries;
};
struct poulsback_resource_domain {
    struct pipe_screen *screen;
    enum sgx_use_core core;
    struct poulsback_ws *ws;
    struct poulsback_slab *slab; /* buffer storage, BOs of ws */
    struct pinned_frame *pinned;
    struct poulsback_resource *resources;
    struct poulsback_transfer *transfers;
    uint32_t parts; /* poulsback_resource_buffers_in_parts */
    pthread_mutex_t lock;
    pthread_cond_t unmapped; /* a transfer left TRANSFERS; its timed waits are CLOCK_MONOTONIC */
    int error;
    bool kms_refusal_said;
    /* The context that wrote buffer bytes, and whether it is not the only one so far: storage used
     * before may then hold another's. */
    const struct pipe_context *writer;
    bool writers;
    uint64_t pot_hits, pot_rebuilds, apron_hits, apron_rebuilds, apron_bytes;
    /* The linear copy kept for the next map of a layout texture, up to STAGING_SPARE_MAX: 32-bit
     * glibc maps and unmaps every allocation over 512 KiB, which costs a streamed upload a page
     * fault per page. */
    void *staging_spare;
    size_t staging_spare_bytes;
    uint64_t image_spare_bytes; /* the resources' IMAGE_SPARE together, at most IMAGE_SPARE_MAX */
};
#define STAGING_SPARE_MAX (4u << 20)
/* binds of an image that others may hold: its storage is not replaced */
#define SHARED_BINDS                                                                               \
    (PIPE_BIND_SCANOUT | PIPE_BIND_SHARED | PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_LINEAR)
/* The largest storage that a write has copied: up to this size the copy costs less than splitting
 * the frame, which is a second pass over the target, or than a wait for the jobs that read it. */
#define RENAME_BYTES (UINT32_C(1) << 20)
/* The renames of two frames at their byte budget. */
#define IMAGE_SPARE_MAX (UINT64_C(8) << 20)
static void *map_buffer(struct pipe_context *, struct pipe_resource *, unsigned, unsigned,
                        const struct pipe_box *, struct pipe_transfer **);
static void flush_buffer(struct pipe_context *, struct pipe_transfer *, const struct pipe_box *);
static void copy_region(struct pipe_context *, struct pipe_resource *, unsigned, unsigned, unsigned,
                        unsigned, struct pipe_resource *, unsigned, const struct pipe_box *);
static int buffer_cpu_locked(struct poulsback_resource_domain *, struct pipe_resource *,
                             const uint64_t *, struct timespec *, struct poulsback_resource **);

static struct poulsback_resource_domain *domain(struct pipe_screen *screen)
{
    return screen ? screen->winsys_priv : NULL;
}
/* Takes the lock of BASE's domain; NULL, without a lock, when there is none. */
static struct poulsback_resource_domain *lock_domain(struct pipe_resource *base)
{
    struct poulsback_resource_domain *d = base ? domain(base->screen) : NULL;
    if (d)
        pthread_mutex_lock(&d->lock);
    return d;
}
/* Gallium passes a context only resources of its screen, so the screen check admits the cast. The
 * self-check build also walks the list. */
static struct poulsback_resource *find_resource(struct poulsback_resource_domain *d,
                                                struct pipe_resource *base)
{
    struct poulsback_resource *r = (struct poulsback_resource *)base;
    if (!base || base->screen != d->screen)
        return NULL;
    if (POULSBACK_SELFCHECK) {
        struct poulsback_resource *p = d->resources;
        while (p && p != r)
            p = p->next;
        if (!p)
            return NULL;
    }
    return r->destroy_pending ? NULL : r;
}
static void error(struct poulsback_resource_domain *d, int ret)
{
    if (ret && !d->error)
        d->error = ret;
}
/* A depth resource: metadata only, its planes are made at the first use
 * (poulsback_resource_depth_acquire). */
static int poulsback_resource_depth_capture_create(struct pipe_screen *screen,
                                                   const struct pipe_resource *template,
                                                   struct pipe_resource **out)
{
    struct poulsback_resource_domain *d = domain(screen);
    struct poulsback_depth_capture_description description;
    struct poulsback_resource *r;
    if (!d || !poulsback_texture_depth_capture(template, &description) ||
        (template->screen && template->screen != screen))
        return -EINVAL;
    pthread_mutex_lock(&d->lock);
    r = resource_alloc();
    if (!r) {
        pthread_mutex_unlock(&d->lock);
        return -ENOMEM;
    }
    r->base = *template;
    pipe_reference_init(&r->base.reference, 1);
    r->base.screen = screen;
    r->depth_capture = description;
    r->next = d->resources;
    d->resources = r;
    pthread_mutex_unlock(&d->lock);
    *out = &r->base;
    return 0;
}
int poulsback_resource_depth_capture_description(struct pipe_resource *base,
                                                 struct poulsback_depth_capture_description *out)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    int ret = -EINVAL;
    if (!base || !out || !(d = domain(base->screen)))
        return -EINVAL;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    if (r && r->depth_capture.format && !r->image && !r->cpu) {
        *out = r->depth_capture;
        ret = 0;
    }
    pthread_mutex_unlock(&d->lock);
    return ret;
}
/* Whether R's planes are made tiled on CORE: Z24S8 or Z24X8 that nothing samples, shares, scans out
 * or asks linear for, unless a use that reads the planes as rows came first. */
static bool depth_tiles(enum sgx_use_core core, const struct poulsback_resource *r)
{
    return !sgx_frame_core_of(core)->stencil_apart &&
           r->depth_capture.format != POULSBACK_DEPTH_CAPTURE_D16 && !r->depth_linear &&
           !(r->base.bind &
             (PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHARED | PIPE_BIND_SCANOUT | PIPE_BIND_LINEAR));
}
static enum poulsback_ws_depth_form depth_form(enum sgx_use_core core,
                                               const struct poulsback_resource *r)
{
    if (sgx_frame_core_of(core)->stencil_apart)
        return r->base.format == PIPE_FORMAT_Z24_UNORM_S8_UINT ? POULSBACK_WS_DEPTH_FLOATS_STENCIL
                                                               : POULSBACK_WS_DEPTH_FLOATS;
    return depth_tiles(core, r) ? POULSBACK_WS_DEPTH_TILED : POULSBACK_WS_DEPTH_ROWS;
}
/* UNTILE: such a use comes now (poulsback_resource_depth_untile). */
static bool depth_tiling(struct pipe_resource *base, bool untile)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    bool tiled = false;
    if (!base || !(d = domain(base->screen)))
        return false;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    if (r && !r->image && !r->cpu && r->depth_capture.format) {
        r->depth_linear |= untile;
        tiled =
            r->native_depth ? poulsback_ws_depth_tiled(r->native_depth) : depth_tiles(d->core, r);
    }
    pthread_mutex_unlock(&d->lock);
    return tiled;
}
bool poulsback_resource_depth_tiled(struct pipe_resource *base)
{
    return depth_tiling(base, false);
}
bool poulsback_resource_depth_untile(struct pipe_resource *base)
{
    return depth_tiling(base, true);
}
int poulsback_resource_depth_acquire(struct pipe_resource *base, struct poulsback_ws_render *render,
                                     struct poulsback_ws_depth **out)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    struct poulsback_depth_capture_description before;
    int ret = -EINVAL;
    if (!render || !out || *out || !base || !(d = domain(base->screen)))
        return -EINVAL;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    if (!r)
        goto done;
    if (r->native_depth_error) {
        ret = r->native_depth_error;
        goto done;
    }
    before = r->depth_capture;
    if (!before.format || r->image || r->cpu)
        goto done;
    /* a wide window depth has no planes; the wide stage draws with its own */
    if (before.width > 2048 || before.height > 2048) {
        ret = -EOPNOTSUPP;
        goto done;
    }
    ret = poulsback_ws_render_check_owner(render, d->ws);
    if (ret)
        goto done;
    if (!r->native_depth) {
        ret = poulsback_ws_depth_create(render, before.width, before.height, depth_form(d->core, r),
                                        &r->native_depth);
        if (ret) {
            /* A plain refusal may be tried again. After an uncertain ioctl the ws keeps the depth,
             * even if none was returned, and nothing replaces it. */
            if (poulsback_ws_render_error(render)) {
                r->native_depth_error = ret;
                error(d, ret);
            }
            goto done;
        }
    }
    ret = poulsback_ws_depth_ref(r->native_depth);
    if (!ret)
        *out = r->native_depth;
done:
    pthread_mutex_unlock(&d->lock);
    return ret;
}

uint8_t poulsback_resource_zs_valid_mask(struct pipe_resource *base)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    uint8_t mask = 0;
    if (!base || !(d = domain(base->screen)))
        return 0;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    if (r)
        mask = r->zs_valid_mask;
    pthread_mutex_unlock(&d->lock);
    return mask;
}

void poulsback_resource_zs_set_valid(struct pipe_resource *base, bool valid)
{
    const uint8_t all = POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL;
    poulsback_resource_zs_update_valid(base, valid ? 0u : all, valid ? all : 0u);
}

void poulsback_resource_zs_update_valid(struct pipe_resource *base, uint8_t clear_mask,
                                        uint8_t set_mask)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    if (!base || !(d = domain(base->screen)))
        return;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    if (r)
        r->zs_valid_mask = (uint8_t)((r->zs_valid_mask & ~clear_mask) | set_mask);
    pthread_mutex_unlock(&d->lock);
}

static void unlink_resource(struct poulsback_resource_domain *d, struct poulsback_resource *r)
{
    struct poulsback_resource **p;
    for (p = &d->resources; *p != r; p = &(*p)->next) {
    }
    *p = r->next;
    if (r->storage) {
        poulsback_slab_free(d->slab, r->storage);
        util_range_destroy(&r->valid);
    }
    free(r->texture);
    FREE_CL(r);
}
static bool same_storage(const struct poulsback_resource *a, const struct poulsback_resource *b)
{
    return a == b || (a->image && a->image == b->image);
}
/* Gives up R's shadow storage: it becomes the newest spare, or goes with every spare when the
 * shadow is disqualified or, write-combined like them, of no use to a texture that has changed. An
 * import's copy keeps its spares regardless, as each frame rebuilds it.
 * A reference is forgotten as it is released, so after a failure the next call releases only the
 * rest. */
static int retire_shadow_image(struct poulsback_resource *r)
{
    int ret = 0;
    const bool spares =
        r->shadow_copy ||
        (!r->shadow_disqualified &&
         !(r->shadow_changed && poulsback_ws_image_write_combined(r->shadow_image)));
    if (r->shadow_image && spares && r->shadow_spares == SHADOW_SPARES &&
        !(ret = poulsback_ws_image_unref(r->shadow_spare[0].image)))
        memmove(&r->shadow_spare[0], &r->shadow_spare[1],
                sizeof(r->shadow_spare[0]) * --r->shadow_spares);
    if (!ret && r->shadow_image && spares) {
        r->shadow_spare[r->shadow_spares].image = r->shadow_image;
        r->shadow_spare[r->shadow_spares++].alloc = r->shadow_alloc;
        r->shadow_image = NULL;
    } else if (!ret && r->shadow_image && !(ret = poulsback_ws_image_unref(r->shadow_image))) {
        r->shadow_image = NULL;
    }
    while (!ret && !spares && r->shadow_spares)
        if (!(ret = poulsback_ws_image_unref(r->shadow_spare[r->shadow_spares - 1u].image)))
            r->shadow_spare[--r->shadow_spares].image = NULL;
    return ret;
}
static int drop_shadow_storage(struct poulsback_resource *r)
{
    const int ret = retire_shadow_image(r);
    r->has_shadow = false;
    r->shadow_dirty_mask = 0;
    return ret;
}
/* The domain's lock is held. */
static void dirty_whole(struct poulsback_resource *r)
{
    r->shadow_dirty[0] = (struct sgx535_texture_box){0, 0, 0, r->base.width0, r->base.height0, 1};
    r->shadow_dirty_count = 1;
}
static void mark_shadow_dirty_locked(struct poulsback_resource *r, unsigned first_level,
                                     unsigned last_level)
{
    if (!r || !r->has_shadow)
        return;
    r->shadow_changed = true;
    if (first_level == 0u)
        dirty_whole(r);
    for (unsigned lv = first_level; lv <= last_level && lv < 31u; lv++)
        r->shadow_dirty_mask |= (1u << lv);
}
static uint64_t box_texels(const struct sgx535_texture_box *b)
{
    return (uint64_t)b->width * b->height;
}
static struct sgx535_texture_box boxes_joined(const struct sgx535_texture_box *a,
                                              const struct sgx535_texture_box *b)
{
    const uint32_t x = MIN2(a->x, b->x), y = MIN2(a->y, b->y);
    return (struct sgx535_texture_box){.x = x,
                                       .y = y,
                                       .width = MAX2(a->x + a->width, b->x + b->width) - x,
                                       .height = MAX2(a->y + a->height, b->y + b->height) - y,
                                       .depth = 1};
}
/* As above for one box. Level 0 keeps up to SHADOW_BOXES of them: two are joined where the box
 * around both has no more texels than the two together, so writes side by side stay one, and past
 * that number where it adds the fewest. The domain's lock is held. */
static void mark_shadow_box_locked(struct poulsback_resource *r, unsigned level,
                                   const struct pipe_box *box)
{
    if (!r || !r->has_shadow)
        return;
    if (level) {
        mark_shadow_dirty_locked(r, level, level);
        return;
    }
    struct sgx535_texture_box b = {(uint32_t)box->x,     (uint32_t)box->y,      0,
                                   (uint32_t)box->width, (uint32_t)box->height, 1};
    r->shadow_changed = true;
    if (!(r->shadow_dirty_mask & 1u))
        r->shadow_dirty_count = 0;
    for (;;) {
        int64_t least = INT64_MAX;
        unsigned at = 0;
        for (unsigned i = 0; i < r->shadow_dirty_count; i++) {
            const struct sgx535_texture_box *o = &r->shadow_dirty[i], both = boxes_joined(o, &b);
            const int64_t added =
                (int64_t)box_texels(&both) - (int64_t)(box_texels(o) + box_texels(&b));
            if (added < least)
                least = added, at = i;
        }
        if (least > 0 && r->shadow_dirty_count < SHADOW_BOXES)
            break;
        b = boxes_joined(&r->shadow_dirty[at], &b);
        r->shadow_dirty[at] = r->shadow_dirty[--r->shadow_dirty_count];
    }
    r->shadow_dirty[r->shadow_dirty_count++] = b;
    r->shadow_dirty_mask |= 1u;
}

static struct poulsback_ws_image *take_image_spare(struct poulsback_resource_domain *d,
                                                   struct poulsback_resource *r)
{
    struct poulsback_ws_image *spare = r->image_spare;
    if (spare)
        d->image_spare_bytes -= r->storage_bytes;
    r->image_spare = NULL;
    return spare;
}
static int drop_image_spare(struct poulsback_resource_domain *d, struct poulsback_resource *r)
{
    const int ret = r->image_spare ? poulsback_ws_image_unref(r->image_spare) : 0;
    if (r->image_spare && !ret) {
        r->image_spare = NULL;
        d->image_spare_bytes -= r->storage_bytes;
    }
    return ret;
}
/* Jobs and frames that still use a spare hold it themselves. */
static void drop_image_spares(struct poulsback_resource_domain *d)
{
    for (struct poulsback_resource *r = d->resources; r && d->image_spare_bytes; r = r->next)
        (void)drop_image_spare(d, r);
}
/* Where BYTES of texels go that the CPU has finished with and only the chip reads. Four pages and
 * less stay write-back unless they are packed: a BO and its pages' attributes cost some 0.1 ms,
 * their reads save a few microseconds a frame. */
#define CHIP_ONLY_BYTES_MIN (UINT32_C(16) << 10)
/* What moves in one picture, unless its first texture is larger, and the largest that moves: BGRA8
 * of 1024 x 1024 with its levels fits. Both kinds of storage exist during the copy. A small texture
 * counts as MOVE_BYTES_LEAST, for the time that its BO takes. */
#define PICTURE_MOVE_BYTES (UINT64_C(3) << 20)
#define MOVE_BYTES_MAX (UINT64_C(6) << 20)
#define MOVE_BYTES_LEAST (UINT64_C(64) << 10)
static enum poulsback_ws_placement chip_only(uint64_t bytes)
{
    return bytes > CHIP_ONLY_BYTES_MIN ? POULSBACK_WS_PLACEMENT_WC : POULSBACK_WS_PLACEMENT_WB;
}
/* TO takes the first BYTES of FROM. Both are open at once, one CPU access per image, and a CPU read
 * waits only for writers. */
static int storage_copy(struct poulsback_ws_image *to, struct poulsback_ws_image *from,
                        uint64_t bytes)
{
    void *in, *out;
    uint64_t in_size, out_size;
    int ret = poulsback_ws_image_cpu_begin(from, POULSBACK_WS_CPU_READ, &in, &in_size);
    if (ret)
        return ret;
    if (!(ret = poulsback_ws_image_cpu_begin(to, POULSBACK_WS_CPU_WRITE, &out, &out_size))) {
        if (in_size >= bytes && out_size >= bytes)
            memcpy(out, in, (size_t)bytes);
        else
            ret = -EPROTO;
        poulsback_ws_image_cpu_end(to);
    }
    poulsback_ws_image_cpu_end(from);
    return ret;
}
/* A texture's own storage goes to PLACEMENT with every byte, unless a write is about to REPLACE them
 * all. The frames and jobs that read the old storage keep it, and nothing else does. On a failure
 * the texture stays as it was. */
static int storage_move(struct poulsback_resource_domain *d, struct poulsback_resource *r,
                        enum poulsback_ws_placement placement, bool replace, bool sample)
{
    struct poulsback_ws_image *fresh = NULL;
    poulsback_ws_creation_nowait(d->ws, true);
    bool packed = false;
    if (sample && placement == POULSBACK_WS_PLACEMENT_WC && !replace && !r->external &&
        r->base.target == PIPE_TEXTURE_2D &&
        (r->base.bind & ~(unsigned)PIPE_BIND_RENDER_TARGET) == PIPE_BIND_SAMPLER_VIEW &&
        r->storage_bytes <= POULSBACK_SAMPLE_MAX) {
        void *data;
        uint64_t bytes;
        if (!poulsback_ws_image_cpu_begin(r->image, POULSBACK_WS_CPU_READ, &data, &bytes)) {
            packed = bytes >= r->texture->size &&
                     !poulsback_ws_pack_sample(d->ws, data, (uint32_t)r->texture->size,
                                               (uint32_t)r->storage_bytes, &fresh);
            poulsback_ws_image_cpu_end(r->image);
        }
    }
    if (!packed && sample && !r->move_due) {
        poulsback_ws_creation_nowait(d->ws, false);
        return -ENOMEM;
    }
    int ret = packed ? 0
                     : poulsback_ws_image_create_storage(d->ws, (uint32_t)r->storage_bytes,
                                                         placement, &fresh);
    poulsback_ws_creation_nowait(d->ws, false);
    if (!ret && !packed && !replace && (ret = storage_copy(fresh, r->image, r->texture->size)))
        (void)poulsback_ws_image_unref(fresh);
    if (ret)
        return ret;
    (void)poulsback_ws_image_unref(r->image);
    r->image = fresh;
    poulsback_metrics_texture_move(placement == POULSBACK_WS_PLACEMENT_WB, r->storage_bytes);
    return 0;
}
static bool has_transfer_locked(const struct poulsback_resource_domain *d,
                                const struct poulsback_resource *r)
{
    for (const struct poulsback_transfer *t = d->transfers; t; t = t->next)
        if (same_storage(t->owner, r))
            return true;
    return false;
}
/* Before the CPU's access to a texture's own storage, of which no transfer is open: once a draw has
 * read the texture, storage that the CPU reads or changes stays write-back for good, and what moved
 * comes back, so that the CPU's own accesses read write-combined memory once at most. A write alone
 * reads nothing there and leaves storage of over RENAME_BYTES where it is; one that REPLACEs every
 * byte needs no copy. The access goes to the write-combined storage without memory for another, and while an open
 * frame, a slice or a job is about to write there: the caller's wait may have let a slice begin. */
static void storage_to_cpu(struct poulsback_resource_domain *d, struct poulsback_resource *r,
                           bool read, bool replace)
{
    const bool stays = read || r->storage_bytes <= RENAME_BYTES;
    if (stays && r->texture && !r->external && poulsback_ws_image_write_combined(r->image) &&
        !r->slice_owner && !p_atomic_read(&r->targets) && !has_transfer_locked(d, r))
        (void)storage_move(d, r, POULSBACK_WS_PLACEMENT_WB, replace, false);
    r->move_due &= !(stays && r->move_asked);
}
static int release_storage(struct poulsback_resource_domain *d, struct poulsback_resource *r)
{
    int ret = drop_image_spare(d, r);
    if (ret)
        return ret;
    r->shadow_disqualified = true; /* the spares go too */
    r->shadow_copy = false;
    int shadow_ret = drop_shadow_storage(r);
    if (r->native_depth_error)
        return r->native_depth_error;
    if (!r->native_depth) {
        ret = r->image ? poulsback_ws_image_unref(r->image) : 0;
        if (!ret)
            r->image = NULL;
        return ret ? ret : shadow_ret;
    }
    ret = poulsback_ws_depth_unref(r->native_depth);
    if (ret)
        r->native_depth_error = ret; /* a final destroy is never retried */
    else
        r->native_depth = NULL;
    return ret ? ret : shadow_ret;
}
/* So many more FETCHES of R may be copied. */
static void buffer_copies(struct poulsback_resource_domain *d, struct poulsback_resource *r,
                          unsigned fetches)
{
    if (!fetches != !r->copied_fetches) {
        p_atomic_set(&r->base.flags, r->base.flags ^ POULSBACK_RESOURCE_PARTS);
        p_atomic_set(&d->parts, d->parts + (fetches ? 1u : UINT32_MAX));
    }
    r->copied_fetches = fetches;
}
enum sgx_use_core poulsback_resource_core(struct pipe_screen *screen)
{
    return domain(screen)->core;
}
const uint32_t *poulsback_resource_buffers_in_parts(struct pipe_screen *screen)
{
    return &domain(screen)->parts;
}
static void destroy_resource(struct pipe_screen *screen, struct pipe_resource *base)
{
    struct poulsback_resource_domain *d = domain(screen);
    struct poulsback_resource *r;
    int ret;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    if (!r) {
        error(d, -EINVAL);
    } else {
        r->destroy_pending = true;
        buffer_copies(d, r, 0);
        ret = release_storage(d, r);
        if (!ret)
            unlink_resource(d, r);
        else
            error(d, ret);
    }
    pthread_mutex_unlock(&d->lock);
}
/* Render targets are imported with FRAMEBUFFER_WRITE and DRI3 back buffers with EXPLICIT_FLUSH.
 * Neither needs work: storage is LINEAR, the GPU writes WB images snooped and WC ones uncached, and
 * the job's fence orders external reads. */
#define SUPPORTED_HANDLE_USAGE                                                                     \
    (0u | PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE | PIPE_HANDLE_USAGE_EXPLICIT_FLUSH)
static void buffers_completed(struct poulsback_resource_domain *d);
static int wait_jobs(struct pipe_screen *, struct poulsback_resource_domain *,
                     struct pipe_resource *, struct poulsback_resource **);
static int pin(struct poulsback_resource_domain *d, uint64_t sequence,
               struct poulsback_slab_entry *e)
{
    struct pinned_frame *f;
    for (f = d->pinned; f && f->sequence != sequence; f = f->next) {
    }
    if (!f) {
        /* Frames that ended give back their pins here, so the list stays short even where nothing
         * else reports (static buffers). */
        buffers_completed(d);
        if (!(f = calloc(1, sizeof(*f))))
            return -ENOMEM;
        f->sequence = sequence;
        f->next = d->pinned;
        d->pinned = f;
    }
    if (f->count == f->size) {
        const unsigned size = f->size ? 2u * f->size : 16u;
        struct poulsback_slab_entry **grown = realloc(f->entries, size * sizeof(*grown));
        if (!grown)
            return -ENOMEM;
        f->entries = grown;
        f->size = size;
    }
    if (poulsback_slab_pin(e, sequence))
        f->entries[f->count++] = e;
    return 0;
}
/* Unpins the storage of frames no longer open and reports the completed jobs to the slab. */
static void buffers_completed(struct poulsback_resource_domain *d)
{
    for (struct pinned_frame **p = &d->pinned, *f; (f = *p);) {
        if (poulsback_ws_frame_open(d->ws, f->sequence)) {
            p = &f->next;
            continue;
        }
        for (unsigned i = 0; i < f->count; i++)
            poulsback_slab_unpin(f->entries[i]);
        *p = f->next;
        free(f->entries);
        free(f);
    }
    poulsback_slab_complete(d->slab, poulsback_ws_completed(d->ws));
}
/* Before the retry of a creation that found no room: gives back what this screen keeps idle. */
static void reclaim(struct poulsback_resource_domain *d)
{
    drop_image_spares(d);
    buffers_completed(d);
    poulsback_slab_trim(d->slab);
}
void poulsback_resource_reclaim(struct pipe_screen *screen)
{
    struct poulsback_resource_domain *d = domain(screen);
    pthread_mutex_lock(&d->lock);
    reclaim(d);
    pthread_mutex_unlock(&d->lock);
}
/* An imported video plane. Mesa lowers an 8-bit YUV dma-buf (EGL's NV12, I420, NV16, YUYV, ...)
 * into R8, R8G8 and, for packed YUYV, B8G8R8A8 planes, one resource each, linked by NEXT, the
 * handle naming the YUV format and the plane's buffer; a VA export's layers import alone as R8 or
 * GR88, and so does a dma-buf of EMGD's 16-bit forms (RGB565, ARGB1555, ARGB4444), which the screen
 * samples and so EGL lists. */
static bool plane_import(const struct pipe_resource *t, const struct winsys_handle *h)
{
    const bool lowered = h && util_format_is_yuv(h->format) && h->format != t->format;
    return h && (t->format == PIPE_FORMAT_R8_UNORM || t->format == PIPE_FORMAT_R8G8_UNORM ||
                 poulsback_texture_import_rgb16(t->format) ||
                 (lowered && t->format == PIPE_FORMAT_B8G8R8A8_UNORM));
}
static int plane_layout(enum sgx_use_core core, const struct pipe_resource *t,
                        const struct winsys_handle *h, unsigned usage,
                        struct sgx535_texture_layout *out, uint64_t *bytes)
{
    const uint32_t element = util_format_get_blocksize(t->format);
    const bool lowered = util_format_is_yuv(h->format) && h->plane < 3u;
    /* Mesa's dma-buf import adds RENDER_TARGET and FRAMEBUFFER_WRITE whenever the format renders,
     * as R8 and R8G8 do. The plane takes them and stays sampled only. */
    if (t->target != PIPE_TEXTURE_2D || !poulsback_texture_one_level(t) ||
        (t->bind & ~(unsigned)PIPE_BIND_RENDER_TARGET) != PIPE_BIND_SAMPLER_VIEW ||
        (usage & ~(unsigned)PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE) ||
        h->type != WINSYS_HANDLE_TYPE_FD || h->handle > INT_MAX || h->layer ||
        (!lowered && (h->plane || h->format != t->format)) ||
        (h->modifier != DRM_FORMAT_MOD_LINEAR && h->modifier != DRM_FORMAT_MOD_INVALID) ||
        h->array_stride || h->image_stride || (h->offset & 3u) || !h->stride)
        return -EINVAL;
    if (sgx_frame_core_of(core)->texture_rows(out, poulsback_texture_texel(t->format), t->width0,
                                              t->height0, h->stride) != SGX535_TEXTURE_OK)
        return -EINVAL;
    /* the last row needs its texels only */
    *bytes = (uint64_t)h->offset + (uint64_t)h->stride * (t->height0 - 1u) +
             (uint64_t)t->width0 * element;
    return 0;
}
static struct pipe_resource *import_plane(struct pipe_screen *screen,
                                          struct poulsback_resource_domain *d,
                                          const struct pipe_resource *t,
                                          const struct winsys_handle *h, unsigned usage)
{
    struct sgx535_texture_layout layout;
    struct poulsback_ws_storage_info storage;
    struct poulsback_resource *r;
    uint64_t bytes;
    int ret = plane_layout(d->core, t, h, usage, &layout, &bytes);
    if (ret) {
        error(d, POULSBACK_REFUSED(ret));
        return NULL;
    }
    r = resource_alloc();
    if (!r || !(r->texture = malloc(sizeof(layout)))) {
        FREE_CL(r);
        error(d, -ENOMEM);
        return NULL;
    }
    *r->texture = layout;
    ret = poulsback_ws_image_import_storage(d->ws, (int)h->handle, bytes, &r->image);
    if (ret) {
        error(d, ret);
        free(r->texture);
        FREE_CL(r);
        return NULL;
    }
    r->base = *t; /* NEXT, the plane after this one, is the caller's reference, now ours */
    r->base.bind = PIPE_BIND_SAMPLER_VIEW; /* whatever plane_layout accepted */
    r->format = t->format;
    r->external = r->plane = r->shadow_disqualified = true;
    r->plane_offset = h->offset;
    pipe_reference_init(&r->base.reference, 1);
    r->base.screen = screen;
    r->next = d->resources;
    d->resources = r;
    ret = poulsback_ws_image_storage_info(r->image, &storage);
    if (!ret)
        r->storage_bytes = storage.bytes;
    if (!ret && h->size && h->size != r->storage_bytes)
        ret = -EPROTO;
    if (ret) {
        r->base.next = NULL; /* a failed creation leaves NEXT with the caller */
        r->destroy_pending = true;
        error(d, ret);
        if (!poulsback_ws_image_unref(r->image))
            unlink_resource(d, r);
        return NULL;
    }
    return &r->base;
}
/* T's texture layout and storage bytes, within a shared image's bound or, with PRIVATE, the winsys
 * budget. */
static bool texture_storage_plan(enum sgx_use_core core, const struct pipe_resource *t,
                                 bool private, struct sgx535_texture_layout *texture,
                                 uint32_t *bytes)
{
    if (!poulsback_texture_layout(core, t, texture))
        return false;
    if (poulsback_texture_storage_bytes(texture, bytes))
        return true;
    if (!private || texture->size > POULSBACK_IMAGE_TOTAL_BYTES)
        return false;
    *bytes = (texture->size + 127u) & ~127u;
    return true;
}
/* A refusal's error is the domain's, if it is the first, and *FAILURE. */
static struct pipe_resource *construct(struct pipe_screen *screen, const struct pipe_resource *t,
                                       const struct winsys_handle *handle, unsigned usage,
                                       bool allow_private_mip, int *failure)
{
    struct poulsback_resource_domain *d = domain(screen);
    struct poulsback_ws_layout image_layout;
    struct sgx535_texture_layout texture;
    struct poulsback_resource *r;
    bool laid_out = false;
    uint32_t storage_bytes = 0;
    int ret;
    if (!d)
        return NULL;
    pthread_mutex_lock(&d->lock);
    if (t && t->target == PIPE_BUFFER) {
        /* VERTEX_STATE: display lists' combined buffers, drawn as ordinary ones. RENDER_TARGET and
         * SAMPLER_VIEW: st's pixel buffers, which it maps on the CPU. */
        const unsigned allowed = PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_INDEX_BUFFER |
                                 PIPE_BIND_CONSTANT_BUFFER | PIPE_BIND_VERTEX_STATE |
                                 PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
        if (handle || usage || t->format != PIPE_FORMAT_R8_UNORM || !t->width0 ||
            t->width0 > POULSBACK_BUFFER_MAX_BYTES || t->height0 != 1 || t->depth0 != 1 ||
            t->array_size != 1 || t->last_level || t->nr_samples > 1 || t->nr_storage_samples > 1 ||
            t->nr_sparse_levels || t->compression_rate ||
            (t->flags & ~(unsigned)PIPE_RESOURCE_FLAG_SINGLE_THREAD_USE) || t->next ||
            (t->bind & ~allowed) || !d->slab) {
            error(d, *failure = -EINVAL);
            pthread_mutex_unlock(&d->lock);
            return NULL;
        }
        r = resource_alloc();
        if (!r) {
            error(d, *failure = -ENOMEM);
            pthread_mutex_unlock(&d->lock);
            return NULL;
        }
        /* A stream uploader maps its buffers UNSYNCHRONIZED, which never asks; without this its
         * retired buffers would hold the BO budget. */
        buffers_completed(d);
        /* The first attempt asks the kernel for no wait, so a refusal comes at once. The retry
         * follows a reap of what Mesa keeps, and the kernel then waits only for what other files'
         * jobs hold. */
        poulsback_ws_creation_nowait(d->ws, true);
        ret = poulsback_slab_alloc(d->slab, t->width0, &r->storage);
        poulsback_ws_creation_nowait(d->ws, false);
        if (ret == -ENOSPC) {
            reclaim(d);
            ret = poulsback_slab_alloc(d->slab, t->width0, &r->storage);
        }
        if (ret) {
            FREE_CL(r);
            error(d, *failure = ret);
            pthread_mutex_unlock(&d->lock);
            return NULL;
        }
        r->cpu = r->storage->cpu;
        r->cpu_bytes = t->width0;
        util_range_init(&r->valid);
        r->base = *t;
        pipe_reference_init(&r->base.reference, 1);
        r->base.screen = screen;
        r->next = d->resources;
        d->resources = r;
        pthread_mutex_unlock(&d->lock);
        return &r->base;
    }
    if (t && plane_import(t, handle)) {
        struct pipe_resource *plane = import_plane(screen, d, t, handle, usage);
        pthread_mutex_unlock(&d->lock);
        return plane;
    }
    /* An import takes plane 0 at offset 0, LINEAR or with DRM_FORMAT_MOD_INVALID, the implicit
     * layout, which is LINEAR. The caller keeps its fd. */
    if (!handle && !usage && t && !poulsback_texture_linear_layout(t, 0, &image_layout))
        laid_out = texture_storage_plan(d->core, t, allow_private_mip, &texture, &storage_bytes);
    if ((usage & ~SUPPORTED_HANDLE_USAGE) ||
        (!laid_out &&
         !poulsback_texture_linear_layout(t, handle ? handle->stride : 0, &image_layout)) ||
        (handle && (handle->type != WINSYS_HANDLE_TYPE_FD || handle->handle > INT_MAX ||
                    handle->layer || handle->plane || handle->offset ||
                    (handle->modifier != DRM_FORMAT_MOD_LINEAR &&
                     handle->modifier != DRM_FORMAT_MOD_INVALID) ||
                    handle->array_stride || handle->image_stride ||
                    (handle->format && handle->format != t->format)))) {
        error(d, *failure = -EINVAL);
        pthread_mutex_unlock(&d->lock);
        return NULL;
    }
    r = resource_alloc();
    if (r && laid_out && (r->texture = malloc(sizeof(texture))))
        *r->texture = texture;
    if (!r || (laid_out && !r->texture)) {
        FREE_CL(r);
        error(d, *failure = -ENOMEM);
        pthread_mutex_unlock(&d->lock);
        return NULL;
    }
    r->base = *t;
    r->format = t->format;
    r->shadow_disqualified = !allow_private_mip;
    r->external = handle != NULL;
    r->square_due =
        allow_private_mip && !handle && !usage && poulsback_texture_drawn_square(d->core, t);
    r->unused = true;
    r->move_due = laid_out && !(t->bind & SHARED_BINDS) && storage_bytes <= MOVE_BYTES_MAX &&
                  chip_only(storage_bytes) != POULSBACK_WS_PLACEMENT_WB;
    pipe_reference_init(&r->base.reference, 1);
    r->base.screen = screen;
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        poulsback_ws_creation_nowait(d->ws, !handle && !attempt); /* first try: no kernel wait */
        if (handle)
            ret = poulsback_ws_image_import(d->ws, (int)handle->handle, &image_layout, &r->image);
        else if (laid_out)
            ret = poulsback_ws_image_create_storage(d->ws, storage_bytes, POULSBACK_WS_PLACEMENT_WB,
                                                    &r->image);
        else {
            /* A KMS framebuffer takes only SCANOUT BOs, and the display ignores the alpha byte, so
             * BGRX and BGRA are alike. A SHARED image of the mode's layout is a candidate too,
             * since a Wayland compositor may show a fullscreen window directly without asking for
             * SCANOUT. GBM marks its buffers SHARED, so Xwayland's pixmaps and a compositor's
             * offscreen buffers of the mode's size are WC as well. On an empty lease an image bound
             * for scanout is one at any size (poulsback_scanout.h). CUSTOM with SHARED is our Mesa
             * patch's mark (__DRI_IMAGE_USE_POULSBACK_WL_WINDOW) on the window images a Wayland
             * compositor shows: WC, so that the overlay plane can show them scaled. */
            const bool bgr32 =
                t->format == PIPE_FORMAT_B8G8R8X8_UNORM || t->format == PIPE_FORMAT_B8G8R8A8_UNORM;
            const bool bind_scanout = (t->bind & PIPE_BIND_SCANOUT) != 0;
            const struct poulsback_ws_scanout_role role = poulsback_ws_scanout_role(
                d->ws, &image_layout, bind_scanout, (t->bind & PIPE_BIND_SHARED) != 0, bgr32);
            const bool flippable = role.mode || role.lease,
                       wl_window = (t->bind & (PIPE_BIND_CUSTOM | PIPE_BIND_SHARED)) ==
                                   (PIPE_BIND_CUSTOM | PIPE_BIND_SHARED);
            enum poulsback_ws_placement placement =
                role.master_cursor ? POULSBACK_WS_PLACEMENT_CURSOR
                                   : poulsback_ws_window_placement(flippable, wl_window, bgr32);
            r->scanout_bound = bind_scanout;
            ret = poulsback_ws_image_create(d->ws, &image_layout, placement, &r->image);
            /* An image bound for scanout at the mode's layout needs a SCANOUT BO, and so does the
             * lease's cursor: ADDFB2 refuses a write-back one, and wlroots would then hide the
             * pointer. Any other candidate falls back. Not after -ENOSPC: outside the display
             * reserve a SCANOUT BO is charged like any 2D one, so the retry below is for it too.
             * A master's cursor-sized image falls back after any error, quietly: glamor binds
             * its exportable pixmaps for scanout and shows none of that size. */
            if (ret && (role.master_cursor || (ret != -ENOSPC && flippable && !role.cursor &&
                                               !(role.mode && bind_scanout)))) {
                placement = poulsback_ws_window_placement(false, wl_window, bgr32);
                if (!role.master_cursor)
                    fprintf(stderr, "poulsback: SCANOUT image %ux%u refused (%d), %s\n",
                            image_layout.width, image_layout.height, ret,
                            placement == POULSBACK_WS_PLACEMENT_WC ? "write-combined"
                                                                   : "write-back");
                ret = poulsback_ws_image_create(d->ws, &image_layout, placement, &r->image);
            }
            if (!ret && (placement == POULSBACK_WS_PLACEMENT_SCANOUT ||
                         placement == POULSBACK_WS_PLACEMENT_CURSOR))
                POULSBACK_TRACE("resource %ux%u in a SCANOUT image (write-combined)\n",
                                image_layout.width, image_layout.height);
            else if (!ret && placement == POULSBACK_WS_PLACEMENT_WC)
                POULSBACK_TRACE("resource %ux%u in a WC image (Wayland window)\n",
                                image_layout.width, image_layout.height);
        }
        /* as for a buffer above */
        if (ret != -ENOSPC || handle || attempt)
            break;
        reclaim(d);
    }
    poulsback_ws_creation_nowait(d->ws, false);
    if (ret) {
        error(d, *failure = ret);
        free(r->texture);
        FREE_CL(r);
        pthread_mutex_unlock(&d->lock);
        return NULL;
    }
    r->next = d->resources;
    d->resources = r;
    struct poulsback_ws_storage_info storage;
    ret = poulsback_ws_image_storage_info(r->image, &storage);
    if (!ret)
        r->storage_bytes = storage.bytes;
    if (!ret && !r->texture)
        ret = poulsback_ws_image_info(r->image, &r->info);
    if (!ret && handle && handle->size && handle->size != r->storage_bytes)
        ret = -EPROTO;
    if (ret) {
        r->destroy_pending = true;
        error(d, *failure = ret);
        if (!poulsback_ws_image_unref(r->image))
            unlink_resource(d, r);
        pthread_mutex_unlock(&d->lock);
        return NULL;
    }
    pthread_mutex_unlock(&d->lock);
    return &r->base;
}
static bool depth_format(enum pipe_format f)
{
    return f == PIPE_FORMAT_Z16_UNORM || f == PIPE_FORMAT_Z24X8_UNORM ||
           f == PIPE_FORMAT_Z24_UNORM_S8_UINT;
}
static bool normal_depth_class(const struct pipe_resource *t)
{
    return depth_format(t->format) && !t->nr_samples && !t->nr_storage_samples && t->width0 &&
           t->height0 &&
           ((t->width0 <= 2048 && t->height0 <= 2048) || poulsback_texture_wide_depth(t));
}
/* Traces a made resource and names a refused one's template on stderr with FAILURE, its error.
 * A STAGING texture of a form that is not made is traced only: st asks for it to read a compressed
 * texture by a blit, and decodes on the CPU without it. MODIFIERS: the count of a
 * create_with_modifiers call. */
static struct pipe_resource *created(struct pipe_screen *screen, const struct pipe_resource *t,
                                     struct pipe_resource *r, int failure, int modifiers,
                                     uint64_t first)
{
    if (!t)
        return r;
    if (r && t->target != PIPE_BUFFER)
        POULSBACK_TRACE("resource %s %ux%u bind 0x%x (%d modifiers)\n", util_format_name(t->format),
                        t->width0, t->height0, t->bind, modifiers);
    if (!r && t->target != PIPE_BUFFER && t->usage == PIPE_USAGE_STAGING && failure == -EINVAL)
        POULSBACK_TRACE("staging %s %ux%u bind 0x%x not made\n", util_format_name(t->format),
                        t->width0, t->height0, t->bind);
    else if (!r)
        fprintf(stderr,
                "poulsback: resource: create target %u %s %ux%u bind 0x%x usage %u flags 0x%x "
                "failed; error %d (%d modifiers, first 0x%llx)\n",
                t->target, util_format_name(t->format), t->width0, t->height0, t->bind, t->usage,
                t->flags, failure, modifiers, (unsigned long long)first);
    return r;
}
static struct pipe_resource *create_resource(struct pipe_screen *screen,
                                             const struct pipe_resource *t)
{
    if (t && depth_format(t->format) && !t->last_level) {
        struct poulsback_resource_domain *d = domain(screen);
        struct pipe_resource *depth = NULL;
        int ret;
        if (!d)
            return NULL;
        ret = normal_depth_class(t) ? poulsback_resource_depth_capture_create(screen, t, &depth)
                                    : -EOPNOTSUPP;
        if (ret) {
            pthread_mutex_lock(&d->lock);
            error(d, ret);
            pthread_mutex_unlock(&d->lock);
        }
        return created(screen, t, depth, ret, 0, 0);
    }
    int failure = -EINVAL;
    struct pipe_resource *r = construct(screen, t, NULL, 0, true, &failure);
    return created(screen, t, r, failure, 0, 0);
}
/* Whether creation has room for T: st asks for its proxy textures and its glTexImage size check.
 * Forms other than a buffer and a laid-out texture are creation's to decide. */
static bool can_create_resource(struct pipe_screen *screen, const struct pipe_resource *t)
{
    const enum sgx_use_core core = poulsback_resource_core(screen);
    struct sgx535_texture_layout texture;
    uint32_t bytes;
    if (t->target == PIPE_BUFFER)
        return t->width0 <= POULSBACK_BUFFER_MAX_BYTES;
    return !poulsback_texture_layout(core, t, &texture) ||
           texture_storage_plan(core, t, true, &texture, &bytes);
}
static struct pipe_resource *create_resource_with_modifiers(struct pipe_screen *screen,
                                                            const struct pipe_resource *t,
                                                            const uint64_t *modifiers, int count)
{
    struct poulsback_resource_domain *d = domain(screen);
    struct poulsback_ws_layout layout;
    int i, failure = -EINVAL;
    if (!d)
        return NULL;
    if (!t || t->target != PIPE_TEXTURE_2D || !modifiers || count <= 0)
        goto unsupported;
    /* LINEAR is taken when the list holds it, whatever else is in it, and INVALID alone is the
     * implicit layout, which is LINEAR too. p_screen.h asks for NULL in both cases, but Mesa's
     * callers rely on this (gbm_dri.c passes INVALID beside others). A template without a LINEAR
     * image layout has no modifier to report and is refused. */
    for (i = 0; i < count; i++)
        if (modifiers[i] == POULSBACK_IMAGE_MOD_LINEAR)
            break;
    if ((i < count || (count == 1 && modifiers[0] == DRM_FORMAT_MOD_INVALID)) &&
        poulsback_texture_linear_layout(t, 0, &layout)) {
        struct pipe_resource *r = construct(screen, t, NULL, 0, false, &failure);
        return created(screen, t, r, failure, count, modifiers[0]);
    }
unsupported:
    pthread_mutex_lock(&d->lock);
    error(d, POULSBACK_REFUSED(failure));
    pthread_mutex_unlock(&d->lock);
    return created(screen, t, NULL, failure, count, modifiers && count > 0 ? modifiers[0] : 0);
}
static struct pipe_resource *import_resource(struct pipe_screen *screen,
                                             const struct pipe_resource *t,
                                             struct winsys_handle *handle, unsigned usage)
{
    int failure;
    return handle ? construct(screen, t, handle, usage, false, &failure) : NULL;
}
static bool export_resource(struct pipe_screen *screen, struct pipe_context *ctx,
                            struct pipe_resource *base, struct winsys_handle *handle,
                            unsigned usage)
{
    struct poulsback_resource_domain *d = domain(screen);
    struct poulsback_resource *r, *plane = NULL;
    struct winsys_handle result;
    uint32_t kms_handle = 0;
    int fd, ret = -EINVAL;
    (void)ctx;
    if (!d || !handle)
        return false;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    /* An fd is given once the jobs that use the image are done, since its importer may read at
     * once. A KMS handle needs no wait: KMS waits for the BO's fences. An open transfer refuses
     * both. */
    /* a laid-out texture has no external LINEAR descriptor */
    if (r && r->texture)
        ret = -EOPNOTSUPP;
    /* Plane N of an imported video resource is the Nth after it on NEXT, each perhaps from its own
     * fd. KMS only, for a compositor's framebuffer. */
    if (r && r->plane && handle->type == WINSYS_HANDLE_TYPE_KMS) {
        struct poulsback_resource *p = r;
        for (unsigned i = 0; p && i < handle->plane; i++)
            p = p->base.next ? find_resource(d, p->base.next) : NULL;
        if (p)
            r = plane = p;
    }
    if (r && r->image && (!r->texture || plane) && !(usage & ~SUPPORTED_HANDLE_USAGE) &&
        !handle->layer && (!handle->plane || plane) &&
        (handle->type == WINSYS_HANDLE_TYPE_FD || handle->type == WINSYS_HANDLE_TYPE_KMS)) {
        struct poulsback_transfer *t;
        bool mapped = false;
        r->square_due = false; /* before the wait, which gives the lock away */
        ret = handle->type == WINSYS_HANDLE_TYPE_FD ? wait_jobs(screen, d, base, &r) : 0;
        for (t = d->transfers; !ret && t; t = t->next)
            mapped |= same_storage(t->owner, r);
        if (!ret)
            ret = mapped ? -EBUSY
                  : handle->type == WINSYS_HANDLE_TYPE_KMS
                      ? poulsback_ws_image_kms_handle(r->image, &kms_handle)
                      : poulsback_ws_image_export(r->image, &fd);
        if (!ret) {
            result = (struct winsys_handle){0};
            result.type = handle->type;
            result.handle = handle->type == WINSYS_HANDLE_TYPE_KMS ? kms_handle : (uint32_t)fd;
            result.stride = plane ? r->texture->level_pitch[0] : r->info.stride;
            result.offset = plane ? r->plane_offset : 0;
            /* an enum pipe_format, not a DRM fourcc */
            result.format = r->base.format;
            result.modifier = r->info.modifier; /* a plane's info is all zero: LINEAR */
            result.size = plane ? r->storage_bytes : r->info.size;
            *handle = result;
            r->external = true;
            r->move_due = false;
            /* The holder may write the storage unseen, which dirties no shadow, so the texture is
             * sampled from its own storage from here on. */
            r->shadow_disqualified = true;
            (void)drop_shadow_storage(r);
            (void)drop_image_spare(d, r); /* an external texture is not renamed */
        }
    }
    /* GBM asks for every buffer's KMS handle, imports too, so a refusal is no news for a
     * non-scanout image or for a video plane off a KMS fd. It is for a window image made here for
     * scanout: GBM keeps handle 0, and the compositor's ADDFB2 fails with ENOENT. Said once, then
     * traced: KWin asks four times for each cursor image. */
    const bool no_kms = ret == -EOPNOTSUPP && handle->type == WINSYS_HANDLE_TYPE_KMS;
    const bool news =
        ret &&
        !(no_kms && (plane || (!r->texture && !(r->scanout_bound && poulsback_ws_has_kms(d->ws)))));
    if (news && no_kms && d->kms_refusal_said) {
        POULSBACK_TRACE("no KMS handle for image %ux%u, bound for scanout\n", r->base.width0,
                        r->base.height0);
    } else if (news) {
        fprintf(stderr, "poulsback: resource export (type %u usage 0x%x) refused (%d)\n",
                handle->type, usage, ret);
        d->kms_refusal_said |= no_kms;
    }
    error(d, ret);
    pthread_mutex_unlock(&d->lock);
    return !ret;
}
static bool resource_get_param(struct pipe_screen *screen, struct pipe_context *ctx,
                               struct pipe_resource *base, unsigned plane, unsigned layer,
                               unsigned level, enum pipe_resource_param param, unsigned usage,
                               uint64_t *value)
{
    struct poulsback_resource_domain *d = domain(screen);
    struct poulsback_resource *r;
    const bool supported_usage = !(usage & ~SUPPORTED_HANDLE_USAGE);
    uint64_t result = 0;
    int ret = -EINVAL;
    if (!d || !value)
        return false;
    /* A video plane answers for any plane index of its NEXT chain, as resource_get_handle does:
     * Mesa (dri2_query_image) asks here first, and a refusal would set the domain's error before
     * its fallback succeeds. */
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    const bool video_plane = r && r->plane && !layer && !level && supported_usage;
    unsigned planes = 0;
    struct poulsback_resource *nth = NULL;
    for (struct pipe_resource *p = base; video_plane && p && find_resource(d, p); p = p->next)
        if (planes++ == plane)
            nth = find_resource(d, p);
    /* from the stored layout, so a render node answers too */
    if (nth && (param == PIPE_RESOURCE_PARAM_STRIDE || param == PIPE_RESOURCE_PARAM_OFFSET ||
                param == PIPE_RESOURCE_PARAM_MODIFIER))
        result = param == PIPE_RESOURCE_PARAM_STRIDE   ? nth->texture->level_pitch[0]
                 : param == PIPE_RESOURCE_PARAM_OFFSET ? nth->plane_offset
                                                       : nth->info.modifier;
    pthread_mutex_unlock(&d->lock);
    if (video_plane && param == PIPE_RESOURCE_PARAM_NPLANES) {
        *value = planes;
        return true;
    }
    if (video_plane &&
        (param == PIPE_RESOURCE_PARAM_STRIDE || param == PIPE_RESOURCE_PARAM_OFFSET ||
         param == PIPE_RESOURCE_PARAM_MODIFIER)) {
        if (!nth)
            return false;
        *value = result;
        return true;
    }
    if (video_plane && param == PIPE_RESOURCE_PARAM_HANDLE_TYPE_KMS) {
        struct winsys_handle handle = {.type = WINSYS_HANDLE_TYPE_KMS, .plane = plane};
        if (!export_resource(screen, ctx, base, &handle, usage))
            return false;
        *value = handle.handle;
        return true;
    }
    if (!plane && !layer && !level && supported_usage &&
        (param == PIPE_RESOURCE_PARAM_HANDLE_TYPE_FD ||
         param == PIPE_RESOURCE_PARAM_HANDLE_TYPE_KMS)) {
        struct winsys_handle handle = {.type = param == PIPE_RESOURCE_PARAM_HANDLE_TYPE_FD
                                                   ? WINSYS_HANDLE_TYPE_FD
                                                   : WINSYS_HANDLE_TYPE_KMS};
        if (!export_resource(screen, ctx, base, &handle, usage))
            return false;
        *value = handle.handle;
        return true;
    }
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    if (r && r->image && !r->texture && !plane && !layer && !level && supported_usage) {
        switch (param) {
        case PIPE_RESOURCE_PARAM_NPLANES:
            result = 1;
            break;
        case PIPE_RESOURCE_PARAM_STRIDE:
            result = r->info.stride;
            break;
        case PIPE_RESOURCE_PARAM_OFFSET:
            result = 0;
            break;
        case PIPE_RESOURCE_PARAM_MODIFIER:
            result = r->info.modifier;
            break;
        default:
            goto done;
        }
        ret = 0;
    }
done:
    error(d, ret);
    pthread_mutex_unlock(&d->lock);
    if (!ret)
        *value = result;
    return !ret;
}
static bool valid_box(const struct poulsback_resource *r, const struct pipe_box *b)
{
    return b && b->x >= 0 && b->y >= 0 && b->z == 0 && b->width > 0 && b->height > 0 &&
           b->depth == 1 && (uint64_t)(unsigned)b->x + (unsigned)b->width <= r->base.width0 &&
           (uint64_t)(unsigned)b->y + (unsigned)b->height <= r->base.height0;
}
/* Whether a submitted job uses R's storage. */
static bool storage_busy(const struct poulsback_resource_domain *d,
                         const struct poulsback_resource *r)
{
    return r->image          ? poulsback_ws_image_gpu_busy(r->image)
           : r->native_depth ? poulsback_ws_depth_gpu_busy(r->native_depth)
                             : poulsback_slab_busy(d->slab, r->storage);
}
/* Waits until no submitted job of any context uses R's storage, on its BO's fences. The lock is
 * dropped in the wait, so *R is looked up again. -EBUSY: storage busy twice without a fence, which
 * another context's open frame reads. */
static int wait_jobs(struct pipe_screen *screen, struct poulsback_resource_domain *d,
                     struct pipe_resource *base, struct poulsback_resource **r)
{
    bool idle = false;
    int ret = 0;
    while (!ret && (*r = find_resource(d, base)) && (buffers_completed(d), storage_busy(d, *r))) {
        struct pipe_fence_handle *fence = NULL;
        ret = poulsback_ws_storage_fence(d->ws, (*r)->image, (*r)->native_depth, (*r)->storage,
                                         &fence);
        if (ret || (!fence && idle))
            return ret ? ret : -EBUSY;
        if ((idle = !fence)) /* a job may have completed since the reap */
            continue;
        pthread_mutex_unlock(&d->lock);
        ret = poulsback_ws_fence_wait(screen, fence);
        pthread_mutex_lock(&d->lock);
    }
    return ret ? ret : *r ? 0 : -EINVAL;
}
/* As wait_jobs, after a flush that submits the context's open frame. */
static int wait_idle(struct pipe_context *ctx, struct poulsback_resource_domain *d,
                     struct pipe_resource *base, struct poulsback_resource **r)
{
    if ((buffers_completed(d), !storage_busy(d, *r)))
        return 0;
    pthread_mutex_unlock(&d->lock);
    ctx->flush(ctx, NULL, 0);
    pthread_mutex_lock(&d->lock);
    return wait_jobs(ctx->screen, d, base, r);
}
/* A submitted job that samples R's image or depth holds its BO's reservation, not gpu_refs. A CPU
 * write waits for it here, without the lock: a depth is mapped without SYNC and would race it. *R
 * is looked up again. */
static int wait_readers(struct pipe_context *ctx, struct poulsback_resource_domain *d,
                        struct pipe_resource *base, struct poulsback_resource **r)
{
    struct pipe_fence_handle *fence = NULL;
    int ret = poulsback_ws_storage_fence(d->ws, (*r)->image, (*r)->native_depth, NULL, &fence);
    if (ret || !fence)
        return ret;
    pthread_mutex_unlock(&d->lock);
    ret = poulsback_ws_fence_wait(ctx->screen, fence);
    pthread_mutex_lock(&d->lock);
    return ret ? ret : (*r = find_resource(d, base)) ? 0 : -EINVAL;
}
/* Z16 is a view of the depth planes, which the CPU reaches as D24S8 words: depth in the low 24 bits
 * and stencil above. The map shows 16-bit rows; a write rounds back and keeps the stencil. */
/* The words of BOX's row Y, STRIDE bytes per row. */
static uint32_t *plane_row(void *planes, uint32_t stride, const struct pipe_box *box, int y)
{
    return (uint32_t *)((uint8_t *)planes + (size_t)(unsigned)(box->y + y) * stride) + box->x;
}
static void depth16_read(void *planes, uint32_t stride, const struct pipe_box *box, uint16_t *rows)
{
    for (int y = 0; y < box->height; y++) {
        const uint32_t *in = plane_row(planes, stride, box, y);
        for (int x = 0; x < box->width; x++)
            *rows++ = z16_of_z24(in[x] & Z24_MAX);
    }
}
static void depth16_write(void *planes, uint32_t stride, const struct pipe_box *box,
                          const uint16_t *rows)
{
    for (int y = 0; y < box->height; y++) {
        uint32_t *out = plane_row(planes, stride, box, y);
        for (int x = 0; x < box->width; x++, rows++)
            out[x] = (out[x] & ~Z24_MAX) | z24_of_z16(*rows);
    }
}
/* Resolves the context's own pending slice or staged level by a flush, before an access to the
 * image. -EBUSY: another context's; -EIO: held. The lock is dropped in the flush, so *RESOURCE is
 * looked up again. */
static int slice_wait_locked(struct pipe_context *ctx, struct poulsback_resource_domain *d,
                             struct pipe_resource *base, struct poulsback_resource **resource)
{
    struct poulsback_resource *r = *resource;
    if (r->stage_owner) {
        if (r->stage_held || r->stage_owner != ctx || !ctx->flush)
            return r->stage_held ? -EIO : -EBUSY;
        pthread_mutex_unlock(&d->lock);
        ctx->flush(ctx, NULL, 0);
        pthread_mutex_lock(&d->lock);
        *resource = r = find_resource(d, base);
        if (!r || r->stage_owner)
            return !r ? -EINVAL : r->stage_held ? -EIO : -EBUSY;
    }
    if (!r->slice_owner)
        return 0;
    if (r->slice_held || r->slice_owner != ctx || !ctx->flush)
        return r->slice_held ? -EIO : -EBUSY;
    pthread_mutex_unlock(&d->lock);
    ctx->flush(ctx, NULL, 0);
    pthread_mutex_lock(&d->lock);
    *resource = r = find_resource(d, base);
    return !r ? -EINVAL : !r->slice_owner ? 0 : r->slice_held ? -EIO : -EBUSY;
}
bool poulsback_resource_whole_write(const struct pipe_resource *r, unsigned level, unsigned usage,
                                    const struct pipe_box *box)
{
    return (usage & PIPE_MAP_DISCARD_WHOLE_RESOURCE) ||
           (!r->last_level && !level && !box->x && !box->y && !box->z &&
            box->width == (int)r->width0 && box->height == (int)r->height0 && box->depth == 1 &&
            r->depth0 == 1 && r->array_size == 1);
}
struct stage_transfer_status {
    int error;
    bool held;
};

static void *map_texture_internal(struct pipe_context *ctx, struct pipe_resource *base,
                                  unsigned level, unsigned usage, const struct pipe_box *box,
                                  struct pipe_transfer **out, bool own_stage,
                                  struct stage_transfer_status *status)
{
    struct poulsback_resource_domain *d = domain(ctx->screen);
    struct poulsback_resource *r;
    struct poulsback_transfer *t, *p;
    enum poulsback_ws_cpu_access access;
    void *address, *result = NULL;
    uint64_t size, offset, end;
    int ret = -EINVAL;
    if (!d || !out) {
        if (status)
            status->error = -EINVAL;
        fprintf(stderr, "poulsback: map: no domain (%d) or transfer (%d)\n", !d, !out);
        return NULL;
    }
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    /* UNSYNCHRONIZED is accepted and gives nothing: the map waits. A discard spares the read of the
     * box, and one of every texel may give the texture new storage without the old contents. */
    if (!r || (!r->image && !r->native_depth) || r->plane ||
        (r->texture ? !poulsback_texture_box_valid(r->texture, level, box)
                    : level || !valid_box(r, box)) ||
        !(usage & (PIPE_MAP_READ | PIPE_MAP_WRITE)) ||
        (usage & ~(unsigned)(PIPE_MAP_READ | PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE |
                             PIPE_MAP_DISCARD_WHOLE_RESOURCE | PIPE_MAP_UNSYNCHRONIZED)) ||
        (usage & UINT32_C(0xff000000)))
        goto done;
    ret = own_stage && r->stage_owner == ctx && !r->stage_held
              ? 0
              : slice_wait_locked(ctx, d, base, &r);
    if (ret)
        goto done;
    /* A stage copy (STATUS) has submitted its work already, and its wait must not flush again. */
    ret = status ? wait_jobs(ctx->screen, d, base, &r) : wait_idle(ctx, d, base, &r);
    /* a box that is written through a copy is read first unless discarded */
    const bool reads = (usage & PIPE_MAP_READ) ||
                       !(usage & (PIPE_MAP_DISCARD_RANGE | PIPE_MAP_DISCARD_WHOLE_RESOURCE));
    if (!ret)
        storage_to_cpu(d, r, reads,
                       !reads && poulsback_resource_whole_write(base, level, usage, box));
    if (!ret && (usage & PIPE_MAP_WRITE))
        ret = wait_readers(ctx, d, base, &r);
    if (ret) {
        if (status && (ret == -EIO || ret == -ETIMEDOUT))
            status->held = true;
        goto done;
    }
    /* Mesa's mipmap generation maps a source and a destination level together, so different levels
     * of a laid-out texture share one CPU mapping. Each writes back its own box. */
    void *shared = NULL;
    for (p = d->transfers; p; p = p->next)
        if (same_storage(p->owner, r)) {
            if (!r->texture || !p->storage || p->held || p->base.level == level) {
                ret = -EBUSY;
                goto done;
            }
            shared = p->storage;
        }
    t = calloc(1, sizeof(*t));
    if (!t) {
        ret = -ENOMEM;
        goto done;
    }
    t->owner = r;
    r->unused = false;
    t->base.level = (uint8_t)level; /* 0 but for a texture, by the check above */
    t->base.usage = usage & UINT32_C(0x00ffffff);
    t->base.box = *box;
    /* A depth attachment's stored planes. Z16's box is a copy in 16-bit rows, read first unless
     * discarded and written back at unmap. */
    if (!r->image) {
        uint32_t stride = 0;
        const bool z16 = r->depth_capture.format == POULSBACK_DEPTH_CAPTURE_D16;
        if (z16 && !(t->staging = calloc((size_t)box->height, (size_t)box->width * 2u))) {
            free(t);
            ret = -ENOMEM;
            goto done;
        }
        ret = poulsback_ws_depth_cpu_access(
            r->native_depth, (usage & PIPE_MAP_WRITE) != 0,
            &(const struct poulsback_ws_box){(uint32_t)box->x, (uint32_t)box->y,
                                             (uint32_t)box->width, (uint32_t)box->height},
            &address, &stride);
        if (ret) {
            free(t->staging);
            free(t);
            goto done;
        }
        pipe_resource_reference(&t->base.resource, base);
        if (z16) {
            t->storage = address;
            t->planes_stride = stride;
            t->base.stride = (unsigned)box->width * 2u;
            t->base.layer_stride = (uintptr_t)t->base.stride * (unsigned)box->height;
            if (reads)
                depth16_read(address, stride, box, t->staging);
            result = t->staging;
        } else {
            t->base.stride = stride;
            t->base.layer_stride = (uintptr_t)stride * ((r->base.height0 + 31u) & ~31u);
            result = (uint8_t *)address + (size_t)(unsigned)box->y * stride +
                     (size_t)(unsigned)box->x * 4u;
        }
        goto linked;
    }
    t->base.stride = r->info.stride;
    t->base.layer_stride = (uintptr_t)r->info.stride * r->info.height;
    pipe_resource_reference(&t->base.resource, base);
    access =
        (enum poulsback_ws_cpu_access)(((usage & PIPE_MAP_READ) ? POULSBACK_WS_CPU_READ : 0) |
                                       ((usage & PIPE_MAP_WRITE) ? POULSBACK_WS_CPU_WRITE : 0));
    if (shared) {
        address = shared;
        size = r->texture->size;
        ret = 0;
    } else {
        ret = poulsback_ws_image_cpu_begin(r->image, access, &address, &size);
    }
    const bool began = !shared && !ret;
    /* a layout texture's box as linear rows: its own, or a copy, read first unless discarded */
    if (!ret && r->texture) {
        unsigned stride = 0;
        uintptr_t layer_stride = 0;
        t->storage = address;
        if (size >= r->texture->size && base->format == PIPE_FORMAT_Z16_UNORM) {
            stride = (unsigned)box->width * 2u;
            layer_stride = (uintptr_t)stride * (unsigned)box->height;
            result = t->staging = malloc((size_t)layer_stride);
            if (result && reads)
                depth16_read((uint8_t *)address + sgx535_texture_offset(r->texture, 0, 0, level),
                             r->texture->level_pitch[level], box, t->staging);
        } else if (size >= r->texture->size &&
                   (result = poulsback_texture_rows(r->texture, address, level, box, &stride))) {
            layer_stride = (uintptr_t)stride * (unsigned)box->height;
        } else if (size >= r->texture->size) {
            result = t->staging =
                poulsback_texture_staging(r->texture, address, level, box, reads, &stride,
                                          &layer_stride, d->staging_spare, d->staging_spare_bytes);
            if (result) {
                t->staging_bytes = (size_t)layer_stride * (unsigned)box->depth;
                if (result == d->staging_spare)
                    t->staging_bytes = d->staging_spare_bytes, d->staging_spare = NULL,
                    d->staging_spare_bytes = 0;
            }
        }
        ret = size < r->texture->size ? -EPROTO : result ? 0 : -ENOMEM;
        t->base.stride = stride;
        t->base.layer_stride = layer_stride;
    } else if (!ret) {
        offset = (uint64_t)(unsigned)box->y * r->info.stride + (unsigned)box->x * 4u;
        end = offset + (uint64_t)(unsigned)(box->height - 1) * r->info.stride +
              (unsigned)box->width * 4u;
        if (size < r->storage_bytes || end > size || size > SIZE_MAX)
            ret = -EPROTO;
        else
            result = (uint8_t *)address + (size_t)offset;
    }
    if (ret) {
        fprintf(stderr, "poulsback: map: image CPU access refused (%d) usage 0x%x\n", ret, usage);
        struct pipe_resource *reference = t->base.resource;
        if (began)
            poulsback_ws_image_cpu_end(r->image);
        free(t);
        if (status)
            status->error = ret;
        error(d, ret);
        pthread_mutex_unlock(&d->lock);
        pipe_resource_reference(&reference, NULL);
        return NULL;
    }
linked:
    t->owner->mapped++;
    t->thread = pthread_self();
    t->next = d->transfers;
    d->transfers = t;
    *out = &t->base;
done:
    if (status)
        status->error = ret;
    if (!result)
        fprintf(stderr, "poulsback: map: refused (%d) usage 0x%x box %d,%d %dx%d image %d\n", ret,
                usage, box ? box->x : -1, box ? box->y : -1, box ? box->width : -1,
                box ? box->height : -1, r && r->image ? 1 : 0);
    error(d, ret);
    pthread_mutex_unlock(&d->lock);
    return result;
}
static void *map_texture(struct pipe_context *ctx, struct pipe_resource *base, unsigned level,
                         unsigned usage, const struct pipe_box *box, struct pipe_transfer **out)
{
    return map_texture_internal(ctx, base, level, usage, box, out, false, NULL);
}

static int unmap_texture_internal(struct pipe_context *ctx, struct pipe_transfer *base,
                                  struct stage_transfer_status *status)
{
    struct poulsback_resource_domain *d = domain(ctx->screen);
    struct poulsback_transfer **p, *t;
    struct pipe_resource *reference = NULL;
    int ret = 0;
    if (!d)
        return -EINVAL;
    pthread_mutex_lock(&d->lock);
    for (p = &d->transfers; *p && &(*p)->base != base; p = &(*p)->next) {
    }
    if (!*p || (*p)->held) {
        error(d, -EINVAL);
        ret = -EINVAL;
    } else {
        t = *p;
        if (t->staging && (t->base.usage & PIPE_MAP_WRITE)) {
            if (!t->owner->texture)
                depth16_write(t->storage, t->planes_stride, &t->base.box, t->staging);
            else if (t->owner->base.format == PIPE_FORMAT_Z16_UNORM)
                depth16_write((uint8_t *)t->storage +
                                  sgx535_texture_offset(t->owner->texture, 0, 0, t->base.level),
                              t->owner->texture->level_pitch[t->base.level], &t->base.box,
                              t->staging);
            else {
                poulsback_texture_order_blocks(d->core, t->owner->base.format, t->staging,
                                               (size_t)t->base.layer_stride *
                                                   (unsigned)t->base.box.depth);
                if (!poulsback_texture_write(t->owner->texture, t->storage, t->base.level,
                                             &t->base.box, t->staging, t->base.stride,
                                             t->base.layer_stride)) {
                    ret = -EINVAL;
                    error(d, ret);
                }
            }
        }
        if (t->staging_bytes > d->staging_spare_bytes && t->staging_bytes <= STAGING_SPARE_MAX) {
            free(d->staging_spare);
            d->staging_spare = t->staging, d->staging_spare_bytes = t->staging_bytes;
        } else {
            free(t->staging);
        }
        if (t->base.usage & PIPE_MAP_WRITE) {
            p_atomic_inc(&t->owner->depth_writes);
            mark_shadow_box_locked(t->owner, t->base.level, &t->base.box);
            if (t->owner->native_depth)
                t->owner->zs_valid_mask = POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL;
        }
        t->staging = NULL;
        bool shared = false;
        for (struct poulsback_transfer *o = d->transfers; o; o = o->next)
            shared |= o != t && same_storage(o->owner, t->owner);
        int end = 0;
        if (!shared && t->owner->image)
            poulsback_ws_image_cpu_end(t->owner->image);
        else if (!shared && t->owner->native_depth)
            end = poulsback_ws_depth_cpu_end(t->owner->native_depth);
        if (end) {
            t->held = true;
            pthread_cond_broadcast(&d->unmapped); /* a waiter returns -EBUSY now */
            if (status)
                status->held = true;
            error(d, end);
        } else {
            *p = t->next;
            t->owner->mapped--;
            t->owner->named -= t->named;
            if (t->flushed)
                poulsback_slab_note_upload(d->slab, t->flushed);
            pthread_cond_broadcast(&d->unmapped);
            reference = t->base.resource;
            free(t);
        }
        if (!ret)
            ret = end;
    }
    pthread_mutex_unlock(&d->lock);
    pipe_resource_reference(&reference, NULL);
    return ret;
}

static void unmap_texture(struct pipe_context *ctx, struct pipe_transfer *base)
{
    (void)unmap_texture_internal(ctx, base, NULL);
}

static int unmapped_init(pthread_cond_t *unmapped)
{
    pthread_condattr_t monotonic;
    int ret = pthread_condattr_init(&monotonic);
    if (ret)
        return ret;
    ret = pthread_condattr_setclock(&monotonic, CLOCK_MONOTONIC);
    if (!ret)
        ret = pthread_cond_init(unmapped, &monotonic);
    pthread_condattr_destroy(&monotonic);
    return ret;
}
int poulsback_resource_domain_create(struct pipe_screen *screen, int fd,
                                     struct poulsback_resource_domain **out)
{
    struct poulsback_resource_domain *d;
    struct poulsback_slab_ops ops;
    enum sgx_use_core core;
    uint32_t caps;
    int ret;
    if (!screen || !out || screen->winsys_priv || screen->resource_create ||
        screen->resource_create_with_modifiers || screen->resource_get_param ||
        screen->resource_from_handle || screen->resource_get_handle || screen->resource_destroy ||
        screen->query_dmabuf_modifiers || screen->is_dmabuf_modifier_supported ||
        screen->set_damage_region)
        return -EINVAL;
    ret = poulsback_gpu_caps(fd, &core, &caps);
    if (ret)
        return ret;
    d = calloc(1, sizeof(*d));
    if (!d)
        return -ENOMEM;
    ret = pthread_mutex_init(&d->lock, NULL);
    if (ret) {
        free(d);
        return -ret;
    }
    ret = unmapped_init(&d->unmapped);
    if (ret) {
        pthread_mutex_destroy(&d->lock);
        free(d);
        return -ret;
    }
    ret = poulsback_ws_create(fd, &d->ws);
    if (ret) {
        pthread_cond_destroy(&d->unmapped);
        pthread_mutex_destroy(&d->lock);
        free(d);
        return ret;
    }
    poulsback_ws_buffer_ops(d->ws, &ops);
    ret = poulsback_slab_create(&ops, &d->slab);
    if (ret) {
        poulsback_ws_destroy(d->ws);
        pthread_cond_destroy(&d->unmapped);
        pthread_mutex_destroy(&d->lock);
        free(d);
        return ret;
    }
    d->screen = screen;
    d->core = core;
    screen->winsys_priv = d;
    screen->resource_create = create_resource;
    screen->can_create_resource = can_create_resource;
    screen->resource_create_with_modifiers = create_resource_with_modifiers;
    screen->resource_get_param = resource_get_param;
    screen->resource_from_handle = import_resource;
    screen->resource_get_handle = export_resource;
    screen->resource_destroy = destroy_resource;
    screen->query_dmabuf_modifiers = poulsback_texture_query_modifiers;
    screen->is_dmabuf_modifier_supported = poulsback_texture_modifier_supported;
    screen->set_damage_region = set_damage_region;
    *out = d;
    return 0;
}
int poulsback_resource_domain_destroy(struct poulsback_resource_domain *d)
{
    int ret;
    if (!d)
        return -EINVAL;
    pthread_mutex_lock(&d->lock);
    ret = d->resources || d->transfers ? -EBUSY : 0;
    /* Buffer BOs close before the client's DRM file does. */
    if (!ret && d->slab) {
        buffers_completed(d);
        ret = poulsback_slab_destroy(d->slab);
        if (!ret)
            d->slab = NULL;
    }
    if (!ret)
        ret = poulsback_ws_destroy(d->ws);
    pthread_mutex_unlock(&d->lock);
    if (ret)
        return ret;
    d->screen->winsys_priv = NULL;
    d->screen->resource_create = NULL;
    d->screen->can_create_resource = NULL;
    d->screen->resource_create_with_modifiers = NULL;
    d->screen->resource_get_param = NULL;
    d->screen->resource_from_handle = NULL;
    d->screen->resource_get_handle = NULL;
    d->screen->resource_destroy = NULL;
    d->screen->query_dmabuf_modifiers = NULL;
    d->screen->is_dmabuf_modifier_supported = NULL;
    d->screen->set_damage_region = NULL;
    pthread_cond_destroy(&d->unmapped);
    pthread_mutex_destroy(&d->lock);
    free(d->staging_spare);
    free(d);
    return 0;
}
int poulsback_resource_domain_error(struct poulsback_resource_domain *d)
{
    int ret;
    if (!d)
        return -EINVAL;
    pthread_mutex_lock(&d->lock);
    ret = d->error;
    pthread_mutex_unlock(&d->lock);
    return ret;
}
bool poulsback_resource_buffer_counts(struct pipe_screen *screen, struct poulsback_slab_stats *out)
{
    struct poulsback_resource_domain *d = domain(screen);
    if (!d || !d->slab || pthread_mutex_trylock(&d->lock))
        return false;
    poulsback_slab_read_stats(d->slab, poulsback_ws_completed_seen(d->ws), out);
    out->pot_hits = d->pot_hits;
    out->pot_rebuilds = d->pot_rebuilds;
    out->apron_hits = d->apron_hits;
    out->apron_rebuilds = d->apron_rebuilds;
    out->apron_bytes = d->apron_bytes;
    pthread_mutex_unlock(&d->lock);
    return true;
}
/* The upload callbacks while metrics are on. The unmap inside a subdata belongs to it: a start of 0
 * counts nothing. */
static _Thread_local bool in_subdata;
static void metered_buffer_subdata(struct pipe_context *ctx, struct pipe_resource *r,
                                   unsigned usage, unsigned offset, unsigned size, const void *data)
{
    const uint64_t start = poulsback_metrics_clock();
    in_subdata = true;
    u_default_buffer_subdata(ctx, r, usage, offset, size, data);
    in_subdata = false;
    poulsback_metrics_elapsed(POULSBACK_METRICS_NS_UPLOAD, start);
}
static void metered_texture_subdata(struct pipe_context *ctx, struct pipe_resource *r,
                                    unsigned level, unsigned usage, const struct pipe_box *box,
                                    const void *data, unsigned stride, uintptr_t layer_stride)
{
    const uint64_t start = poulsback_metrics_clock();
    in_subdata = true;
    u_default_texture_subdata(ctx, r, level, usage, box, data, stride, layer_stride);
    in_subdata = false;
    poulsback_metrics_elapsed(POULSBACK_METRICS_NS_UPLOAD, start);
}
static void metered_unmap(struct pipe_context *ctx, struct pipe_transfer *transfer)
{
    const uint64_t start = in_subdata ? 0 : poulsback_metrics_clock();
    unmap_texture(ctx, transfer);
    poulsback_metrics_elapsed(POULSBACK_METRICS_NS_UPLOAD, start);
}
void poulsback_resource_context_init(struct pipe_context *ctx)
{
    const bool metered = poulsback_metrics_active();
    struct poulsback_resource_domain *d = domain(ctx->screen);
    if (d) {
        /* a new context at the address of the writer, which is gone */
        pthread_mutex_lock(&d->lock);
        d->writers |= d->writer == ctx;
        pthread_mutex_unlock(&d->lock);
    }
    ctx->texture_map = map_texture;
    ctx->texture_unmap = metered ? metered_unmap : unmap_texture;
    ctx->texture_subdata = metered ? metered_texture_subdata : u_default_texture_subdata;
    ctx->buffer_map = map_buffer;
    ctx->buffer_unmap = metered ? metered_unmap : unmap_texture;
    ctx->buffer_subdata = metered ? metered_buffer_subdata : u_default_buffer_subdata;
    ctx->clear_buffer = u_default_clear_buffer;
    ctx->resource_copy_region = copy_region;
    ctx->transfer_flush_region = flush_buffer;
    ctx->resource_release = u_default_resource_release;
}
/* The image's resource with its domain locked; NULL, unlocked, for another resource. */
static struct poulsback_resource *lock_image_resource(struct pipe_resource *base,
                                                      struct poulsback_resource_domain **out)
{
    struct poulsback_resource_domain *d = lock_domain(base);
    struct poulsback_resource *r;
    if (!d)
        return NULL;
    r = find_resource(d, base);
    if (!r || !r->image) {
        pthread_mutex_unlock(&d->lock);
        return NULL;
    }
    *out = d;
    return r;
}
/* A buffer's map that draws and maps that only read may go beside: unsynchronized, and its flushes
 * name its writes. Mesa keeps its glBegin buffer mapped so. */
static inline bool map_named(unsigned usage)
{
    return (usage & PIPE_MAP_UNSYNCHRONIZED) && POULSBACK_RESOURCE_MAP_FLUSHES(usage);
}
/* Waits until no transfer of R's storage is open. Another thread's only copies and unmaps, so its
 * end comes. This thread's own, a held one, or any while this thread has a transfer open gives
 * -EBUSY: two threads that each map one storage and use the other's would wait on each other. A
 * buffer's map_named one does not count, as a wait for it has its limit (buffer_cpu_locked).
 * Inline, as every draw takes an image. */
static ALWAYS_INLINE int wait_unmapped(struct poulsback_resource_domain *d,
                                       const struct poulsback_resource *r)
{
    for (;;) {
        if (r->stage_owner)
            return r->stage_held ? -EIO : -EBUSY;
        bool other = false, busy = false, holding = false;
        for (const struct poulsback_transfer *t = d->transfers; t; t = t->next) {
            const bool mine = pthread_equal(t->thread, pthread_self());
            holding |= mine && !map_named(t->base.usage);
            if (same_storage(t->owner, r)) {
                other |= !mine;
                busy |= mine || t->held;
            }
        }
        if (!other && !busy)
            return 0;
        if (busy || holding)
            return -EBUSY;
        pthread_cond_wait(&d->unmapped, &d->lock);
    }
}
/* The volume has no GPU writer until the resolve is queued, so the BO's fences do not show the
 * slice; this owner does. */
int poulsback_resource_slice_begin(struct pipe_resource *base, struct pipe_context *owner)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    int ret;
    if (!owner || owner->screen != base->screen || !(r = lock_image_resource(base, &d)))
        return -EINVAL;
    ret = wait_unmapped(d, r);
    if (!ret)
        ret = r->slice_held ? -EIO : r->slice_owner ? -EBUSY : 0;
    if (!ret)
        r->slice_owner = owner;
    pthread_mutex_unlock(&d->lock);
    return ret;
}
int poulsback_resource_slice_access(struct pipe_resource *base, struct pipe_context *owner)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = lock_image_resource(base, &d);
    int ret;
    if (!r)
        return -EINVAL;
    ret = r->stage_held || r->slice_held ? -EIO
          : r->stage_owner               ? (r->stage_owner == owner ? 1 : -EBUSY)
          : !r->slice_owner              ? 0
          : r->slice_owner == owner      ? 1
                                         : -EBUSY;
    pthread_mutex_unlock(&d->lock);
    return ret;
}

static int stage_lease(struct pipe_resource *base, struct pipe_context *owner, unsigned action)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = lock_image_resource(base, &d);
    int ret;
    if (!r)
        return -EINVAL;
    if (!owner || owner->screen != base->screen)
        ret = -EINVAL;
    else if (!action) {
        ret = r->slice_held || r->stage_held                  ? -EIO
              : r->slice_owner || r->stage_owner || r->mapped ? -EBUSY
                                                              : 0;
        if (!ret)
            r->stage_owner = owner;
    } else {
        ret = r->stage_owner != owner        ? -EINVAL
              : action == 1 && r->stage_held ? -EIO
              : action == 1 && r->mapped     ? -EBUSY
                                             : 0;
        if (!ret && action == 2)
            r->stage_held = true;
        else if (!ret)
            r->stage_owner = NULL;
    }
    pthread_mutex_unlock(&d->lock);
    return ret;
}

int poulsback_resource_stage_begin(struct pipe_resource *base, struct pipe_context *owner)
{
    return stage_lease(base, owner, 0);
}

int poulsback_resource_stage_end(struct pipe_resource *base, struct pipe_context *owner, bool hold)
{
    return stage_lease(base, owner, hold ? 2u : 1u);
}

/* Goes through one malloc'ed copy, so the read has ended before the write begins. */
int poulsback_resource_stage_copy(struct pipe_context *owner, struct pipe_resource *base,
                                  unsigned level, unsigned layer, struct pipe_resource *stage,
                                  bool store, bool *held)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = lock_image_resource(base, &d);
    struct stage_transfer_status status = {0};
    if (!r)
        return -EINVAL;
    const bool leased = r->stage_owner == owner && !r->stage_held;
    const bool need_lease = store || depth_format(r->base.format);
    const int access = r->stage_held ? -EIO : need_lease && !leased ? -EBUSY : 0;
    pthread_mutex_unlock(&d->lock);
    if (access || !owner || !stage || stage->screen != base->screen ||
        stage->format != base->format || level >= 32 || level > base->last_level ||
        layer > INT16_MAX || stage->width0 != MAX2(base->width0 >> level, 1u) ||
        stage->height0 != MAX2(base->height0 >> level, 1u))
        return access ? access : -EINVAL;

    struct pipe_resource *src = store ? stage : base, *dst = store ? base : stage;
    const unsigned sl = store ? 0 : level, dl = store ? level : 0;
    struct pipe_box box = {.width = (int)stage->width0, .height = (int)stage->height0, .depth = 1};
    const unsigned row = util_format_get_stride(base->format, stage->width0);
    const unsigned rows = util_format_get_nblocksy(base->format, stage->height0);
    uint8_t *copy = malloc((size_t)row * rows);
    if (!copy)
        return -ENOMEM;

    struct pipe_transfer *transfer = NULL;
    box.z = (int16_t)(store ? 0u : layer);
    uint8_t *map = map_texture_internal(owner, src, sl, PIPE_MAP_READ, &box, &transfer,
                                        src == base && leased, &status);
    int ret = status.error;
    if (map) {
        for (unsigned y = 0; y < rows; y++)
            memcpy(copy + (size_t)y * row, map + (size_t)y * transfer->stride, row);
        ret = unmap_texture_internal(owner, transfer, &status);
    }
    if (!ret) {
        box.z = (int16_t)(store ? layer : 0u);
        map = map_texture_internal(owner, dst, dl, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, &box,
                                   &transfer, dst == base && leased, &status);
        ret = status.error;
        if (map) {
            for (unsigned y = 0; y < rows; y++)
                memcpy(map + (size_t)y * transfer->stride, copy + (size_t)y * row, row);
            ret = unmap_texture_internal(owner, transfer, &status);
        }
    }
    free(copy);
    if (held)
        *held = status.held;
    return ret;
}
void poulsback_resource_slice_hold(struct pipe_resource *base, struct pipe_context *owner)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = lock_image_resource(base, &d);
    if (!r)
        return;
    r->slice_held |= r->slice_owner == owner;
    pthread_mutex_unlock(&d->lock);
}
int poulsback_resource_slice_end(struct pipe_resource *base, struct pipe_context *owner)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = lock_image_resource(base, &d);
    if (!r)
        return -EINVAL;
    const int ret = r->slice_held ? -EIO : r->slice_owner != owner ? -EINVAL : 0;
    if (!ret)
        r->slice_owner = NULL;
    pthread_mutex_unlock(&d->lock);
    return ret;
}

int poulsback_resource_layout(struct pipe_resource *base, uint32_t *stride, uint64_t *size)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    int ret = -EINVAL;
    if (!stride || !size || !(r = lock_image_resource(base, &d)))
        return -EINVAL;
    if (!r->texture) {
        *stride = r->info.stride;
        *size = r->storage_bytes;
        ret = 0;
    }
    pthread_mutex_unlock(&d->lock);
    return ret;
}

int poulsback_resource_storage_size(struct pipe_resource *base, uint64_t *bytes)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    if (!bytes || !(r = lock_image_resource(base, &d)))
        return -EINVAL;
    *bytes = r->storage_bytes;
    pthread_mutex_unlock(&d->lock);
    return 0;
}

int poulsback_resource_view_get(struct pipe_resource *base, unsigned level, unsigned layer,
                                struct poulsback_resource_view *out)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    int ret;
    if (!out || !(r = lock_image_resource(base, &d)))
        return -EINVAL;
    ret = r->plane ? -EOPNOTSUPP
                   : poulsback_texture_view(r->texture, &r->info, r->format, r->storage_bytes,
                                            level, layer, out);
    pthread_mutex_unlock(&d->lock);
    return ret;
}
int poulsback_resource_texture(struct pipe_resource *base, struct sgx535_texture_layout *out)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    if (!base || !(d = domain(base->screen)))
        return -EINVAL;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    if (r && r->texture && out)
        *out = *r->texture;
    pthread_mutex_unlock(&d->lock);
    return r && r->texture ? 0 : -ENOENT;
}
bool poulsback_resource_generate_mipmap(struct pipe_context *ctx, struct pipe_resource *base,
                                        unsigned format, unsigned base_level, unsigned last_level,
                                        unsigned first_layer, unsigned last_layer)
{
    struct poulsback_resource_domain *d = domain(ctx->screen);
    struct poulsback_resource *r;
    struct poulsback_transfer *p;
    void *address;
    uint64_t size;
    int ret;
    if (!d)
        return false;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    /* The box filter would average encoded bytes. Mesa's own path decodes to linear first
     * (main/mipmap.c); st asks for a linear format only for GL_SKIP_DECODE_EXT. */
    if (!r || !r->texture || format != (unsigned)base->format ||
        util_format_is_srgb((enum pipe_format)format) || !poulsback_texture_filters(r->texture)) {
        pthread_mutex_unlock(&d->lock);
        return false; /* util_gen_mipmap or Mesa's CPU path */
    }
    ret = slice_wait_locked(ctx, d, base, &r);
    if (!ret)
        ret = wait_idle(ctx, d, base, &r);
    if (!ret)
        storage_to_cpu(d, r, true, false);
    if (!ret)
        ret = wait_readers(ctx, d, base, &r);
    for (p = d->transfers; !ret && p; p = p->next)
        if (same_storage(p->owner, r))
            ret = -EBUSY;
    if (!ret)
        ret = poulsback_ws_image_cpu_begin(r->image, POULSBACK_WS_CPU_READ_WRITE, &address, &size);
    if (!ret) {
        ret = size < r->texture->size
                  ? -EPROTO
                  : poulsback_texture_mipmap(r->texture, address, base_level, last_level,
                                             first_layer, last_layer,
                                             base->format == PIPE_FORMAT_Z16_UNORM           ? 16u
                                             : base->format == PIPE_FORMAT_Z24X8_UNORM       ? 24u
                                             : base->format == PIPE_FORMAT_Z24_UNORM_S8_UINT ? 32u
                                                                                             : 0u);
        if (!ret)
            mark_shadow_dirty_locked(r, base_level + 1u, last_level);
        poulsback_ws_image_cpu_end(r->image);
    }
    error(d, ret);
    pthread_mutex_unlock(&d->lock);
    return !ret;
}

/* Before CTX's bytes go into buffer storage. */
static void buffer_writer(struct poulsback_resource_domain *d, const struct pipe_context *ctx)
{
    d->writers |= d->writer && d->writer != ctx;
    d->writer = ctx;
}
static void buffer_written(struct poulsback_resource *r)
{
    r->writes++;
    memset(r->ranges, 0, sizeof(r->ranges));
}
/* After a write of R. While the storage notes what jobs read, so many small fetches are copied. */
#define COPIED_FETCHES 256u
static void buffer_parts(struct poulsback_resource_domain *d, struct poulsback_resource *r)
{
    buffer_copies(d, r, r->storage->reads_noted ? COPIED_FETCHES : 0u);
}
/* Whether no job reads the BYTES of R from OFFSET on: nothing wrote them yet, or the reads of the
 * storage, which are noted, spare them. A write of them goes in place. */
static bool buffer_unread(const struct poulsback_resource *r, unsigned offset, unsigned bytes)
{
    return !util_ranges_intersect(&r->valid, offset, offset + bytes) ||
           poulsback_slab_spared(r->storage, offset, (uint64_t)offset + bytes);
}
/* Replaces R's storage if a job may still read it, keeping every byte outside [offset, offset +
 * bytes). A refusal for room is answered as in a creation: a reclaim, then one retry with the
 * kernel's wait. Refused again, the old storage stays. */
static int buffer_rename(struct poulsback_resource_domain *d, struct poulsback_resource *r,
                         uint64_t offset, uint64_t bytes, bool zero)
{
    if (!poulsback_slab_busy(d->slab, r->storage)) {
        poulsback_slab_note_reads(r->storage, bytes < r->cpu_bytes);
        return 0;
    }
    poulsback_ws_creation_nowait(d->ws, true);
    int ret = poulsback_slab_rename(d->slab, &r->storage, offset, bytes, zero);
    poulsback_ws_creation_nowait(d->ws, false);
    if (ret == -ENOSPC) {
        reclaim(d);
        ret = poulsback_slab_rename(d->slab, &r->storage, offset, bytes, zero);
    }
    return ret;
}
/* Before a CPU write of [offset, offset + bytes): storage that a job may still read is replaced,
 * so the write neither waits for it nor flushes. Where the new storage was refused, the retry after
 * the reclaim may wait in the kernel, up to 2 s. */
static int buffer_write(struct poulsback_resource_domain *d, struct poulsback_resource *r,
                        uint64_t offset, uint64_t bytes)
{
    int ret;
    const bool unread = bytes && buffer_unread(r, (unsigned)offset, (unsigned)bytes);
    buffer_written(r);
    buffers_completed(d);
    ret = unread ? 0 : buffer_rename(d, r, offset, bytes, false);
    r->cpu = r->storage->cpu;
    r->kept_busy &= unread || ret;
    buffer_parts(d, r);
    if (bytes)
        util_range_add(&r->base, &r->valid, (unsigned)offset, (unsigned)(offset + bytes));
    return ret;
}
void poulsback_resource_buffer_invalidate(struct pipe_context *ctx, struct pipe_resource *base)
{
    struct poulsback_resource_domain *d = lock_domain(base);
    struct poulsback_resource *r;
    if (!d)
        return;
    r = find_resource(d, base);
    /* bytes never written are undefined already */
    if (r && r->storage && r->valid.start < r->valid.end) {
        buffers_completed(d);
        if (!r->mapped && !buffer_rename(d, r, 0, r->cpu_bytes, d->writers || d->writer != ctx)) {
            r->cpu = r->storage->cpu;
            buffer_written(r);
            buffer_parts(d, r);
            util_range_set_empty(&r->valid);
        }
        r->kept_busy = storage_busy(d, r);
    }
    pthread_mutex_unlock(&d->lock);
}
static void *map_buffer(struct pipe_context *ctx, struct pipe_resource *base, unsigned level,
                        unsigned usage, const struct pipe_box *box, struct pipe_transfer **out)
{
    struct poulsback_resource_domain *d = domain(ctx->screen);
    struct poulsback_resource *r;
    struct poulsback_transfer *t, *p;
    void *result = NULL;
    int ret = -EINVAL;
    const unsigned allowed = PIPE_MAP_READ | PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE |
                             PIPE_MAP_DISCARD_WHOLE_RESOURCE | PIPE_MAP_UNSYNCHRONIZED |
                             PIPE_MAP_DONTBLOCK | PIPE_MAP_FLUSH_EXPLICIT;
    const unsigned discard = PIPE_MAP_DISCARD_RANGE | PIPE_MAP_DISCARD_WHOLE_RESOURCE;
    if (!d || !out)
        return NULL;
    pthread_mutex_lock(&d->lock);
    r = find_resource(d, base);
    if (!r || !r->cpu || level || !box || box->x < 0 || box->y || box->z || box->width <= 0 ||
        box->height != 1 || box->depth != 1 ||
        (uint64_t)(unsigned)box->x + (unsigned)box->width > r->cpu_bytes ||
        !(usage & (PIPE_MAP_READ | PIPE_MAP_WRITE)) || (usage & ~allowed) ||
        (usage & UINT32_C(0xff000000)))
        goto done;
    const bool unsynced = ((usage & PIPE_MAP_UNSYNCHRONIZED) && !r->kept_busy) ||
                          ((usage & PIPE_MAP_WRITE) && !(usage & PIPE_MAP_READ) &&
                           buffer_unread(r, (unsigned)box->x, (unsigned)box->width));
    /* A synchronised write that keeps the bytes waits for the buffer's last job; a discarding one
     * renames below. Beside an open transfer, whose pointer must stay valid, nothing is renamed, so
     * every synchronised write waits. */
    if ((usage & PIPE_MAP_WRITE) && !unsynced && (!(usage & discard) || r->mapped)) {
        if (usage & PIPE_MAP_DONTBLOCK)
            buffers_completed(d);
        ret = (usage & PIPE_MAP_DONTBLOCK) && storage_busy(d, r) ? -EBUSY
                                                                 : wait_idle(ctx, d, base, &r);
        /* Busy without a fence: another context's open frame reads it and keeps the old storage.
         * The write goes to a full copy. */
        if (ret == -EBUSY && !(usage & PIPE_MAP_DONTBLOCK) && !r->mapped)
            ret = buffer_write(d, r, 0, 0);
        else if (!ret)
            poulsback_slab_note_reads(r->storage, (unsigned)box->width < r->cpu_bytes);
        if (ret)
            goto done;
        r->kept_busy = false; /* idle or replaced */
    }
    /* Only now is the list final, as the waits above may have dropped the lock. Reads share bytes,
     * also with a map that names its writes: Mesa's glBegin buffer stays mapped while feedback and
     * selection read it. A whole discard empties the valid range, so it overlaps every open
     * transfer. */
    const bool whole = (usage & PIPE_MAP_WRITE) && (usage & PIPE_MAP_DISCARD_WHOLE_RESOURCE);
    for (p = d->transfers; p; p = p->next)
        if (same_storage(p->owner, r) &&
            ((usage & PIPE_MAP_WRITE) ||
             ((p->base.usage & PIPE_MAP_WRITE) && !map_named(p->base.usage))) &&
            (whole || ((unsigned)box->x < (unsigned)p->base.box.x + (unsigned)p->base.box.width &&
                       (unsigned)p->base.box.x < (unsigned)box->x + (unsigned)box->width))) {
            ret = -EBUSY;
            goto done;
        }
    t = calloc(1, sizeof(*t));
    if (!t) {
        ret = -ENOMEM;
        goto done;
    }
    if (usage & PIPE_MAP_WRITE) {
        buffer_writer(d, ctx);
        buffer_written(r);
    }
    /* UNSYNCHRONIZED writes in place, the caller's promise; a whole discard keeps no byte */
    ret = 0;
    if ((usage & PIPE_MAP_WRITE) && (usage & PIPE_MAP_DISCARD_WHOLE_RESOURCE))
        ret = buffer_write(d, r, 0, r->cpu_bytes);
    else if ((usage & PIPE_MAP_WRITE) && (usage & PIPE_MAP_DISCARD_RANGE) && !unsynced)
        ret = buffer_write(d, r, (unsigned)box->x, (unsigned)box->width);
    if (ret) {
        free(t);
        goto done;
    }
    if (usage & PIPE_MAP_WRITE) {
        if (usage & PIPE_MAP_DISCARD_WHOLE_RESOURCE)
            util_range_set_empty(&r->valid);
        util_range_add(base, &r->valid, (unsigned)box->x, (unsigned)box->x + (unsigned)box->width);
        buffer_parts(d, r);
    }
    t->owner = r;
    t->base.level = 0;
    t->base.usage = usage & UINT32_C(0x00ffffff);
    t->base.box = *box;
    pipe_resource_reference(&t->base.resource, base);
    t->named = map_named(usage);
    r->mapped++;
    r->named += t->named;
    t->thread = pthread_self();
    t->next = d->transfers;
    d->transfers = t;
    *out = &t->base;
    result = r->cpu + box->x;
    if ((usage & (PIPE_MAP_WRITE | PIPE_MAP_FLUSH_EXPLICIT)) == PIPE_MAP_WRITE)
        poulsback_slab_note_upload(d->slab, (unsigned)box->width);
    ret = 0;
done:
    error(d, ret);
    pthread_mutex_unlock(&d->lock);
    return result;
}
static void copy_region(struct pipe_context *ctx, struct pipe_resource *dst, unsigned dst_level,
                        unsigned dstx, unsigned dsty, unsigned dstz, struct pipe_resource *src,
                        unsigned src_level, const struct pipe_box *box)
{
    struct poulsback_resource_domain *d = ctx ? domain(ctx->screen) : NULL;
    struct poulsback_resource *s, *r;
    int ret = -EINVAL;
    if (!d)
        return;
    pthread_mutex_lock(&d->lock);
    if (!box || dst_level || src_level || dsty || dstz || box->x < 0 || box->y || box->z ||
        box->width < 0 || box->height != 1 || box->depth != 1)
        goto done;
    const struct pipe_box b = *box;
    /* an empty copy inspects no resource */
    if (!b.width) {
        ret = 0;
        goto done;
    }
    s = find_resource(d, src);
    r = find_resource(d, dst);
    if (!s || !r)
        goto done;
    if (!s->cpu || !r->cpu) {
        ret = -EOPNOTSUPP;
        goto done;
    }
    if ((uint64_t)(unsigned)b.x + (unsigned)b.width > s->cpu_bytes ||
        (uint64_t)dstx + (unsigned)b.width > r->cpu_bytes)
        goto done;
    /* The wait for the source drops the lock: the destination may be mapped again meanwhile. One
     * limit for all of it. */
    struct timespec limit = {0};
    do {
        ret = buffer_cpu_locked(d, dst, NULL, &limit, &r);
        if (!ret)
            ret = buffer_cpu_locked(d, src, NULL, &limit, &s);
    } while (!ret && r->mapped);
    if (ret) {
        fprintf(stderr, "poulsback: buffer copy skipped (%d): a buffer stays mapped\n", ret);
        goto done;
    }
    /* A busy destination is renamed first. A same-buffer source is then read from the old storage,
     * which stays until its last job completes, or overlaps in place. */
    const uint8_t *source = s->cpu + (unsigned)b.x;
    buffer_writer(d, ctx);
    ret = buffer_write(d, r, dstx, (unsigned)b.width);
    if (!ret)
        memmove(r->cpu + dstx, source, (unsigned)b.width);
done:
    error(d, ret);
    pthread_mutex_unlock(&d->lock);
}
static void flush_buffer(struct pipe_context *ctx, struct pipe_transfer *base,
                         const struct pipe_box *box)
{
    struct poulsback_resource_domain *d = domain(ctx->screen);
    struct poulsback_transfer *t = (struct poulsback_transfer *)base;
    if (!d)
        return;
    /* The box is relative to the mapped range. The bytes are in the storage already, so this only
     * checks the call and counts them. It takes no lock, as each glBegin draw comes here: an open
     * transfer is its context's own, and nothing replaces a mapped buffer's storage. */
    if (t && t->owner->cpu && (t->base.usage & PIPE_MAP_WRITE) && box && box->x >= 0 && !box->y &&
        !box->z && box->width > 0 && box->height == t->base.box.height &&
        box->depth == t->base.box.depth &&
        (uint64_t)(unsigned)box->x + (unsigned)box->width <= (unsigned)t->base.box.width) {
        t->flushed += (unsigned)box->width;
        return;
    }
    pthread_mutex_lock(&d->lock);
    error(d, -EINVAL);
    pthread_mutex_unlock(&d->lock);
}
#define BUFFER_UNMAP_WAIT_S 2 /* the GPU's job timeout */
/* Whether every open transfer on R's storage spares a fetch of [FETCH[0], FETCH[1]): an
 * unsynchronized write-only map without a whole discard, disjoint from it or flushed explicitly. */
static ATTRIBUTE_NOINLINE bool transfers_spare(const struct poulsback_resource_domain *d,
                                               const struct poulsback_resource *r,
                                               const uint64_t fetch[2])
{
    const unsigned spared =
        PIPE_MAP_READ | PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_DISCARD_WHOLE_RESOURCE;
    for (const struct poulsback_transfer *t = d->transfers; t; t = t->next) {
        if (!same_storage(t->owner, r))
            continue;
        if (t->held || (t->base.usage & spared) != (PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED)) {
            poulsback_metrics_open(POULSBACK_METRICS_FETCH_USAGE);
            return false;
        }
        if (!POULSBACK_RESOURCE_MAP_FLUSHES(t->base.usage) &&
            fetch[0] < (uint64_t)(unsigned)t->base.box.x + (unsigned)t->base.box.width &&
            (uint64_t)(unsigned)t->base.box.x < fetch[1]) {
            poulsback_metrics_open(POULSBACK_METRICS_FETCH_OVERLAP);
            return false;
        }
    }
    poulsback_metrics_open(POULSBACK_METRICS_FETCH_BESIDE);
    return true;
}
/* A buffer that may be read now: none mapped or, for a vertex fetch (FETCH), only transfers that
 * spare its bytes. Another thread's transfer (glBufferSubData in a shared context) is waited for,
 * the lock dropped: it ends with a copy and the unmap. The limit is for a map the application keeps
 * open, whose thread may wait for this one: BUFFER_UNMAP_WAIT_S from the first wait, kept in LIMIT
 * (zero before it), so that one caller's waits share it. -EBUSY: past the limit, or this thread's
 * own transfer or a held one. */
static int buffer_cpu_locked(struct poulsback_resource_domain *d, struct pipe_resource *base,
                             const uint64_t *fetch, struct timespec *limit,
                             struct poulsback_resource **out)
{
    for (;;) {
        struct poulsback_resource *r = find_resource(d, base);
        if (!r || !r->cpu)
            return -EINVAL;
        if (!r->mapped || (fetch && (r->mapped == r->named || transfers_spare(d, r, fetch)))) {
            *out = r;
            return 0;
        }
        for (const struct poulsback_transfer *t = d->transfers; t; t = t->next)
            if (same_storage(t->owner, r) && (t->held || pthread_equal(t->thread, pthread_self())))
                return -EBUSY;
        if (!limit->tv_sec) {
            clock_gettime(CLOCK_MONOTONIC, limit);
            limit->tv_sec += BUFFER_UNMAP_WAIT_S;
        }
        if (pthread_cond_timedwait(&d->unmapped, &d->lock, limit))
            return -EBUSY;
    }
}
/* A job reads what FETCH spans of R, whose storage notes it, else the BYTES from OFFSET, which are
 * all of it for 0. */
static ATTRIBUTE_NOINLINE void buffer_read(const struct poulsback_resource *r, size_t offset,
                                           size_t bytes, const uint64_t *fetch)
{
    if (fetch)
        poulsback_slab_read(r->storage, fetch[0], fetch[1]);
    else
        poulsback_slab_read(r->storage, offset, bytes ? offset + bytes : r->cpu_bytes);
}
static int buffer_use(struct pipe_resource *base, uint64_t sequence, size_t offset, size_t bytes,
                      const uint64_t *fetch, struct poulsback_resource_gpu *out)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    int ret;
    if (!out || !(d = lock_domain(base)))
        return -EINVAL;
    ret = buffer_cpu_locked(d, base, fetch, &(struct timespec){0}, &r);
    if (!ret && !r->storage)
        ret = -EINVAL;
    if (!ret && sequence)
        ret = pin(d, sequence, r->storage);
    if (!ret) {
        if (sequence) {
            poulsback_slab_use(r->storage, sequence);
            if (unlikely(r->storage->reads_noted))
                buffer_read(r, offset, bytes, fetch);
        }
        if (bytes)
            util_range_add(base, &r->valid, (unsigned)offset, (unsigned)(offset + bytes));
        *out = (struct poulsback_resource_gpu){r->storage->handle, r->storage->gpu_va, r->cpu_bytes,
                                               r->cpu};
    }
    pthread_mutex_unlock(&d->lock);
    return ret;
}
int poulsback_resource_buffer_copied(struct pipe_resource *base, const uint64_t fetch[2], void *out,
                                     size_t *bytes)
{
    struct poulsback_resource_domain *d = lock_domain(base);
    struct poulsback_resource *r;
    if (!d)
        return -EINVAL;
    int ret = buffer_cpu_locked(d, base, fetch, &(struct timespec){0}, &r);
    if (!ret && r->copied_fetches) {
        buffer_copies(d, r, r->copied_fetches - 1u);
        if (fetch[1] - fetch[0] <= POULSBACK_COPIED_BYTES) {
            const size_t first = (size_t)MIN2(fetch[0], r->cpu_bytes);
            memcpy(out, r->cpu + first, (size_t)MIN2(fetch[1], r->cpu_bytes) - first);
            *bytes = r->cpu_bytes;
            ret = 1;
        }
    }
    pthread_mutex_unlock(&d->lock);
    return ret;
}
const void *poulsback_resource_buffer_lock(struct pipe_resource *base)
{
    struct poulsback_resource_domain *d = domain(base->screen);
    pthread_mutex_lock(&d->lock);
    return find_resource(d, base)->cpu;
}
void poulsback_resource_buffer_unlock(struct pipe_resource *base)
{
    pthread_mutex_unlock(&domain(base->screen)->lock);
}
int poulsback_resource_buffer_read(struct pipe_resource *base, uint64_t sequence, size_t offset,
                                   size_t bytes, struct poulsback_resource_gpu *out)
{
    return buffer_use(base, sequence, offset, bytes, NULL, out);
}
int poulsback_resource_buffer_get(struct pipe_resource *base, uint64_t sequence,
                                  struct poulsback_resource_gpu *out)
{
    return poulsback_resource_buffer_read(base, sequence, 0, 0, out);
}
int poulsback_resource_buffer_fetch(struct pipe_resource *base, uint64_t sequence, uint64_t first,
                                    uint64_t end, struct poulsback_resource_gpu *out)
{
    const uint64_t fetch[2] = {first, end};
    return buffer_use(base, sequence, 0, 0, fetch, out);
}
bool poulsback_resource_index_range(struct pipe_resource *base, struct poulsback_index_range *range,
                                    uint32_t *writes)
{
    struct poulsback_resource_domain *d = domain(base->screen);
    struct poulsback_resource *r;
    bool found = false;
    pthread_mutex_lock(&d->lock);
    if ((r = find_resource(d, base))) {
        *writes = r->writes;
        for (unsigned i = 0; i < POULSBACK_INDEX_RANGES && !found; i++) {
            const struct poulsback_index_range *k = &r->ranges[i];
            if ((found = k->size && k->size == range->size && k->start == range->start &&
                         k->count == range->count))
                *range = *k;
        }
    }
    pthread_mutex_unlock(&d->lock);
    return found;
}
void poulsback_resource_index_range_keep(struct pipe_resource *base,
                                         const struct poulsback_index_range *range, uint32_t writes)
{
    struct poulsback_resource_domain *d = domain(base->screen);
    struct poulsback_resource *r;
    pthread_mutex_lock(&d->lock);
    if ((r = find_resource(d, base)) && r->writes == writes) {
        r->ranges[r->range_next] = *range;
        r->range_next = (r->range_next + 1u) % POULSBACK_INDEX_RANGES;
    }
    pthread_mutex_unlock(&d->lock);
}
static int buffer_borrow(struct pipe_resource *base, const uint64_t *fetch, const void **out,
                         size_t *bytes)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    int ret;
    if (!out || !bytes || !(d = lock_domain(base)))
        return -EINVAL;
    ret = buffer_cpu_locked(d, base, fetch, &(struct timespec){0}, &r);
    if (!ret) {
        *out = r->cpu;
        *bytes = r->cpu_bytes;
    }
    pthread_mutex_unlock(&d->lock);
    return ret;
}
int poulsback_resource_buffer_borrow(struct pipe_resource *base, const void **out, size_t *bytes)
{
    return buffer_borrow(base, NULL, out, bytes);
}
bool poulsback_resource_buffer_writes(struct pipe_resource *base, uint64_t *serial,
                                      uint32_t *writes)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    bool ok;
    if (!writes || !(d = lock_domain(base)))
        return false;
    r = find_resource(d, base);
    ok = r && r->cpu && !r->mapped;
    if (ok)
        *serial = r->serial, *writes = r->writes;
    pthread_mutex_unlock(&d->lock);
    return ok;
}
int poulsback_resource_buffer_initial(const struct pipe_context *ctx, struct pipe_resource *base,
                                      void **cpu, size_t *bytes)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    int ret = -EINVAL;
    if (!cpu || !bytes || !(d = lock_domain(base)))
        return -EINVAL;
    r = find_resource(d, base);
    if (r && r->cpu && r->storage && !r->mapped && !r->writes && r->valid.start >= r->valid.end) {
        buffer_writer(d, ctx);
        buffer_written(r);
        util_range_add(&r->base, &r->valid, 0, (unsigned)r->cpu_bytes);
        *cpu = (void *)r->cpu;
        *bytes = r->cpu_bytes;
        ret = 0;
    }
    pthread_mutex_unlock(&d->lock);
    return ret;
}
int poulsback_resource_buffer_fetch_borrow(struct pipe_resource *base, uint64_t first, uint64_t end,
                                           const void **out, size_t *bytes)
{
    const uint64_t fetch[2] = {first, end};
    return buffer_borrow(base, fetch, out, bytes);
}
int poulsback_resource_image_acquire_at(struct pipe_resource *base, struct poulsback_ws_image **out,
                                        uint32_t *offset)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    if (!out || !(r = lock_image_resource(base, &d)))
        return -EINVAL;
    if (offset)
        *offset = r->plane_offset;
    r->unused = false;
    int ret = wait_unmapped(d, r);
    /* A packed texture leaves its shared BO before a job may write it. The frame's holds keep the
     * slot that earlier draws sample until SUBMIT. */
    if (!ret && poulsback_ws_packed(r->image) && p_atomic_read(&r->targets)) {
        ret = storage_move(d, r, POULSBACK_WS_PLACEMENT_WC, false, false);
        r->unpacked |= !ret;
    }
    if (!ret)
        ret = poulsback_ws_image_ref(r->image);
    if (!ret)
        *out = r->image;
    pthread_mutex_unlock(&d->lock);
    return ret;
}
int poulsback_resource_image_acquire(struct pipe_resource *base, struct poulsback_ws_image **out)
{
    return poulsback_resource_image_acquire_at(base, out, NULL);
}
static void render_reclaim(void *screen)
{
    poulsback_resource_reclaim(screen);
}
int poulsback_resource_render_create(struct pipe_screen *screen, struct poulsback_ws_render **out)
{
    struct poulsback_resource_domain *d = domain(screen);
    if (!d)
        return -EINVAL;
    return poulsback_ws_render_create(d->ws, render_reclaim, screen, out);
}

static uint32_t next_pot(uint32_t v)
{
    uint32_t p = 1u;
    while (p < v && p <= (UINT32_MAX >> 1))
        p <<= 1;
    return p;
}

bool poulsback_resource_shadow_disqualified(const struct pipe_resource *r)
{
    return ((const struct poulsback_resource *)r)->shadow_disqualified;
}

void poulsback_resource_shadow_disqualify(struct pipe_resource *base)
{
    struct poulsback_resource_domain *d = lock_domain(base);
    if (!d)
        return;
    struct poulsback_resource *r = find_resource(d, base);
    if (r) {
        r->shadow_disqualified = true;
        int ret = drop_shadow_storage(r);
        if (ret)
            error(d, ret);
    }
    pthread_mutex_unlock(&d->lock);
}

/* R's rows into the texture unit's own order, in new storage. Frames and jobs that read the rows
 * keep them. On a failure R stays as it was. */
static int twiddle(struct poulsback_resource_domain *d, struct poulsback_resource *r)
{
    const struct pipe_box all = {
        .width = (int)r->base.width0, .height = (int16_t)r->base.height0, .depth = 1};
    struct sgx535_texture_layout *layout = malloc(sizeof(*layout));
    struct poulsback_ws_image *fresh = NULL;
    struct poulsback_ws_storage_info storage = {0};
    uint32_t bytes = 0;
    int ret = layout ? 0 : -ENOMEM;
    if (!ret && (sgx535_texture_layout_init(layout, SGX535_TEXTURE_2D,
                                            poulsback_texture_texel(r->base.format), r->base.width0,
                                            r->base.height0, 1, 0, false) != SGX535_TEXTURE_OK ||
                 !poulsback_texture_storage_bytes(layout, &bytes)))
        ret = -EINVAL;
    if (!ret) {
        poulsback_ws_creation_nowait(d->ws, true);
        ret = poulsback_ws_image_create_storage(d->ws, bytes, POULSBACK_WS_PLACEMENT_WB, &fresh);
        poulsback_ws_creation_nowait(d->ws, false);
    }
    if (!ret)
        ret = poulsback_ws_image_storage_info(fresh, &storage);
    void *in, *out;
    uint64_t in_size, out_size;
    if (!ret && !r->unused &&
        !(ret = poulsback_ws_image_cpu_begin(r->image, POULSBACK_WS_CPU_READ, &in, &in_size))) {
        unsigned stride = r->info.stride;
        const void *rows =
            r->texture ? poulsback_texture_rows(r->texture, in, 0, &all, &stride) : in;
        ret = poulsback_ws_image_cpu_begin(fresh, POULSBACK_WS_CPU_WRITE, &out, &out_size);
        if (!ret) {
            const uint64_t size = (uint64_t)stride * r->base.height0;
            if (!rows || in_size < size || out_size < layout->size ||
                !poulsback_texture_write(layout, out, 0, &all, rows, stride, (uintptr_t)size))
                ret = -EPROTO;
            poulsback_ws_image_cpu_end(fresh);
        }
        poulsback_ws_image_cpu_end(r->image);
    }
    if (ret) {
        if (fresh)
            (void)poulsback_ws_image_unref(fresh);
        free(layout);
        return ret;
    }
    (void)drop_image_spare(d, r);
    (void)poulsback_ws_image_unref(r->image);
    r->image = fresh;
    free(r->texture);
    r->texture = layout;
    memset(&r->info, 0, sizeof(r->info));
    r->storage_bytes = storage.bytes;
    r->move_due = chip_only(bytes) != POULSBACK_WS_PLACEMENT_WB;
    p_atomic_inc(&poulsback_resource_layouts);
    return 0;
}
void poulsback_resource_target(struct pipe_resource *base)
{
    struct poulsback_resource *r = (struct poulsback_resource *)base;
    struct poulsback_resource_domain *d;
    if (!r || !r->square_due || !(r = lock_image_resource(base, &d)))
        return;
    /* A 2D job may have written the rows. The wait gives the lock away: what another context did with
     * the texture meanwhile, this function or an export, shows after it. */
    const int ret = r->square_due && !r->unused ? wait_jobs(base->screen, d, base, &r) : 0;
    if (ret) {
        ((struct poulsback_resource *)base)->square_due = false;
    } else if (r->square_due) {
        r->square_due = false; /* once: a refusal leaves the rows for good */
        if (!p_atomic_read(&r->targets) && !has_transfer_locked(d, r) && !twiddle(d, r))
            POULSBACK_TRACE("texture %ux%u twiddled as it becomes a target\n", base->width0,
                            base->height0);
    }
    pthread_mutex_unlock(&d->lock);
}

void poulsback_resource_shadow_dirty(struct pipe_resource *base, unsigned first_level,
                                     unsigned last_level)
{
    struct poulsback_resource_domain *d = lock_domain(base);
    if (!d)
        return;
    mark_shadow_dirty_locked(find_resource(d, base), first_level, last_level);
    pthread_mutex_unlock(&d->lock);
}

bool poulsback_resource_current_image(struct pipe_resource *base,
                                      const struct poulsback_ws_image *image)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = lock_image_resource(base, &d);
    bool current;
    if (!r)
        return false;
    current = image && (image == r->image || image == r->shadow_image);
    pthread_mutex_unlock(&d->lock);
    return current;
}
bool poulsback_resource_sampled_pending(struct pipe_resource *base)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = lock_image_resource(base, &d);
    bool busy = false;
    if (!r)
        return false;
    if (!poulsback_ws_image_jobs(r->image, &busy) && busy) {
        buffers_completed(d);
        if (poulsback_ws_image_jobs(r->image, &busy))
            busy = false;
    }
    pthread_mutex_unlock(&d->lock);
    return busy;
}
/* Takes a spare of ALLOC bytes that no frame holds and no submitted job uses into *OUT; NULL when
 * there is none. */
static int shadow_spare_take(struct poulsback_resource_domain *d, struct poulsback_resource *r,
                             uint32_t alloc, struct poulsback_ws_image **out)
{
    *out = NULL;
    for (unsigned i = 0; i < r->shadow_spares; i++) {
        struct poulsback_ws_image *spare = r->shadow_spare[i].image;
        bool busy = r->shadow_spare[i].alloc != alloc || !poulsback_ws_image_sole(spare) ||
                    poulsback_ws_image_gpu_busy(spare);
        const int ret = busy ? 0 : poulsback_ws_image_jobs(spare, &busy);
        if (ret)
            return ret;
        if (!busy) {
            memmove(&r->shadow_spare[i], &r->shadow_spare[i + 1u],
                    sizeof(r->shadow_spare[0]) * (--r->shadow_spares - i));
            r->shadow_spare[r->shadow_spares].image = NULL;
            *out = spare;
            return 0;
        }
    }
    return 0;
}
/* The target of an open frame or of a job, queued or about to be, a queued one's 2D source, or a
 * slice or staged level that owns R. */
static bool written_by_jobs(struct poulsback_resource_domain *d, const struct poulsback_resource *r)
{
    return r->slice_owner || r->stage_owner || p_atomic_read(&r->targets) ||
           (buffers_completed(d), poulsback_ws_image_gpu_busy(r->image));
}
/* Why R's storage cannot be renamed; RENAMED when it can. */
static enum poulsback_metrics_rename rename_refusal(struct poulsback_resource_domain *d,
                                                    struct poulsback_resource *r, uint64_t bytes,
                                                    bool discard, uint64_t budget)
{
    if (r->external || (r->base.bind & SHARED_BINDS) || r->native_depth ||
        r->storage_bytes > UINT32_MAX)
        return POULSBACK_METRICS_RENAME_OTHER;
    if ((!discard && bytes > RENAME_BYTES) || r->storage_bytes > budget)
        return POULSBACK_METRICS_RENAME_SIZE;
    if (has_transfer_locked(d, r))
        return POULSBACK_METRICS_RENAME_TRANSFER;
    if (written_by_jobs(d, r))
        return POULSBACK_METRICS_RENAME_BUSY;
    return POULSBACK_METRICS_RENAMED;
}
int poulsback_resource_texture_rename(struct pipe_resource *base, uint64_t budget, bool discard,
                                      uint64_t *charged)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = lock_image_resource(base, &d);
    struct poulsback_ws_image *fresh = NULL, *old;
    struct poulsback_image_info info = {0};
    uint64_t bytes;
    enum poulsback_metrics_rename outcome;
    int ret;
    if (!r) { /* depth planes */
        poulsback_metrics_rename(POULSBACK_METRICS_RENAME_OTHER, 0);
        return -EINVAL;
    }
    bytes = r->texture ? r->texture->size : r->storage_bytes;
    outcome = rename_refusal(d, r, bytes, discard, budget);
    ret = outcome == POULSBACK_METRICS_RENAMED ? 0 : -EOPNOTSUPP;
    if (ret)
        goto done;
    outcome = POULSBACK_METRICS_RENAME_ALLOC;
    bool busy = !poulsback_ws_image_sole(r->image_spare);
    if (!busy && (ret = poulsback_ws_image_jobs(r->image_spare, &busy)))
        goto done;
    poulsback_ws_creation_nowait(d->ws, true);
    if (!busy) {
        fresh = take_image_spare(d, r);
    } else if (r->texture) {
        ret = poulsback_ws_image_create_storage(d->ws, (uint32_t)r->storage_bytes,
                                                POULSBACK_WS_PLACEMENT_WB, &fresh);
    } else {
        const struct poulsback_ws_layout layout = {
            r->info.width, r->info.height, r->info.stride, r->info.format, 0, 0};
        ret = poulsback_ws_image_create(d->ws, &layout, POULSBACK_WS_PLACEMENT_WB, &fresh);
    }
    poulsback_ws_creation_nowait(d->ws, false);
    if (!ret && !r->texture) {
        ret = poulsback_ws_image_info(fresh, &info);
        if (!ret && (info.stride != r->info.stride || info.size != r->info.size))
            ret = -EOPNOTSUPP;
    }
    if (ret)
        goto done;
    /* every byte, unless the write replaces them all */
    outcome = POULSBACK_METRICS_RENAME_OTHER;
    if (!discard && (ret = storage_copy(fresh, r->image, bytes)))
        goto done;
    /* the frame's own reference keeps the old image and its shadow */
    outcome = POULSBACK_METRICS_RENAMED;
    old = r->image;
    r->image = fresh;
    fresh = NULL;
    if (!r->texture)
        r->info = info;
    *charged = r->storage_bytes;
    r->shadow_changed |= r->has_shadow; /* the write follows */
    (void)drop_shadow_storage(r);
    /* a changed texture stays write-back, so write-combined storage is no spare */
    if (!drop_image_spare(d, r) && !poulsback_ws_image_write_combined(old)) {
        if (d->image_spare_bytes + r->storage_bytes > IMAGE_SPARE_MAX)
            drop_image_spares(d);
        r->image_spare = old;
        d->image_spare_bytes += r->storage_bytes;
    } else {
        (void)poulsback_ws_image_unref(old);
    }
done:
    if (fresh)
        (void)poulsback_ws_image_unref(fresh);
    poulsback_metrics_rename(outcome, outcome == POULSBACK_METRICS_RENAMED ? r->storage_bytes : 0);
    pthread_mutex_unlock(&d->lock);
    return ret;
}
bool poulsback_resource_texture_move(struct pipe_resource *base,
                                     struct poulsback_texture_moves *moves, bool target)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = (struct poulsback_resource *)base;
    if (!r->move_due || !(r = lock_image_resource(base, &d)))
        return false;
    const uint64_t bytes = MAX2(r->storage_bytes, MOVE_BYTES_LEAST);
    if (!target && !r->move_asked)
        r->move_asked = moves->picture;
    /* A move pays over many pictures: a texture of one picture never moves. A target does not wait:
     * a later picture may always find a job that writes it. */
    const bool waits = !target && (r->move_asked == moves->picture ||
                                   (moves->bytes && moves->bytes + bytes > PICTURE_MOVE_BYTES));
    if (r->move_due && !waits && !has_transfer_locked(d, r) && !written_by_jobs(d, r)) {
        /* A refusal of memory is for good, and none of the picture's other textures asks. The
         * picture's first move takes a BO of its own: a shared one would have room for others that
         * may never come. */
        const bool group = !target && moves->bytes && (moves->pressure || moves->pack);
        moves->bytes += storage_move(d, r, POULSBACK_WS_PLACEMENT_WC, false, group)
                            ? PICTURE_MOVE_BYTES
                            : bytes;
        r->move_due = false;
    }
    const bool due = r->move_due;
    pthread_mutex_unlock(&d->lock);
    return due;
}
/* A crowded job predicts the next picture's working set. Handles are hints,
 * never references: check the current resource and image under the domain lock.
 * Do not add slow copies to a picture already paying for ordinary moves. */
void poulsback_resource_pack_held(struct poulsback_texture_moves *moves, struct pipe_resource **rs,
                                  struct poulsback_ws_image **images, uint32_t count)
{
    uint32_t next[ARRAY_SIZE(moves->sampled)] = {0};
    uint64_t room = moves->bytes ? 0 : (256u << 10);
    moves->pressure = true;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t handle;
        uint64_t va;
        if (!images[i] || poulsback_ws_packed(images[i]) ||
            poulsback_ws_image_gpu(images[i], &handle, &va))
            continue;
        const unsigned at = handle % ARRAY_SIZE(next);
        next[at] = handle;
        if (!moves->pack || moves->sampled[at] != handle || room < MOVE_BYTES_LEAST)
            continue;
        /* the application has deleted it: the frame's reference is the last */
        if (p_atomic_read(&rs[i]->reference.count) == 1)
            continue;
        struct poulsback_resource_domain *d;
        struct poulsback_resource *r = lock_image_resource(rs[i], &d);
        if (!r)
            continue;
        const uint64_t bytes = MAX2(r->storage_bytes, MOVE_BYTES_LEAST);
        const bool tiny = r->storage_bytes <= CHIP_ONLY_BYTES_MIN && !r->move_asked;
        if (r->image == images[i] && r->texture && !r->move_due && !r->external && !r->unpacked &&
            (tiny || (r->move_asked && poulsback_ws_image_write_combined(images[i]))) &&
            r->base.target == PIPE_TEXTURE_2D && r->storage_bytes <= POULSBACK_SAMPLE_MAX &&
            (r->base.bind & ~(unsigned)PIPE_BIND_RENDER_TARGET) == PIPE_BIND_SAMPLER_VIEW &&
            bytes <= room && !has_transfer_locked(d, r) && !written_by_jobs(d, r)) {
            if (tiny)
                r->move_asked = moves->picture;
            if (storage_move(d, r, POULSBACK_WS_PLACEMENT_WC, false, true))
                room = 0;
            else {
                room -= bytes;
                moves->bytes += bytes;
            }
        }
        pthread_mutex_unlock(&d->lock);
    }
    memcpy(moves->sampled, next, sizeof(next));
}
int poulsback_resource_shadow_retire(struct pipe_resource *base,
                                     struct poulsback_ws_image *const *held, uint32_t count,
                                     uint64_t budget, uint64_t *charged)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r = lock_image_resource(base, &d);
    bool own = false, shadow = false, busy;
    int ret;
    if (!r)
        return -EOPNOTSUPP;
    for (uint32_t i = 0; i < count; i++) {
        own |= held[i] == r->image;
        shadow |= r->shadow_image && held[i] == r->shadow_image;
    }
    /* the write in place must not wait */
    busy = own || !shadow || r->shadow_alloc > budget || has_transfer_locked(d, r) ||
           written_by_jobs(d, r);
    ret = busy ? 0 : poulsback_ws_image_jobs(r->image, &busy);
    if (ret) {
        error(d, ret);
        /* a failed fence export never means "rename instead" */
        if (ret == -EOPNOTSUPP)
            ret = -EIO;
    } else if (busy)
        ret = -EOPNOTSUPP;
    if (!ret) {
        /* The frame's own reference keeps the shadow its draws read. */
        r->shadow_changed = true; /* the write follows */
        (void)drop_shadow_storage(r);
        *charged = r->shadow_alloc;
        poulsback_metrics_rename(POULSBACK_METRICS_SHADOW_RETIRED, 0);
    }
    pthread_mutex_unlock(&d->lock);
    return ret;
}

/* An apron rebuilt twice within this many completed jobs of its previous build is dropped for good:
 * the texture changes every frame, and its reads take the USE filter. */
#define APRON_HOT_JOBS 8u
#define APRON_STRIKES 2u

/* ROWS rows from FIRST of the (w + 2) x (h + 2) apron, packed tightly into *OUT, which the caller
 * frees. */
static int apron_stage(const struct poulsback_resource *r, const void *src_map, uint64_t src_bytes,
                       uint32_t first, uint32_t rows, void **out, uint32_t *out_stride)
{
    const uint32_t w = r->base.width0, h = r->base.height0, row = (w + 2u) * 4u;
    if (src_bytes < (uint64_t)(h - 1u) * r->info.stride + (uint64_t)w * 4u)
        return -EPROTO;
    uint8_t *staged = malloc((size_t)row * rows);
    if (!staged)
        return -ENOMEM;
    for (uint32_t y = first; y < first + rows; y++) {
        const uint8_t *src = (const uint8_t *)src_map + (size_t)((y + h - 1u) % h) * r->info.stride;
        uint8_t *dst = staged + (size_t)(y - first) * row;
        memcpy(dst, src + (size_t)(w - 1u) * 4u, 4u);
        memcpy(dst + 4u, src, (size_t)w * 4u);
        memcpy(dst + 4u + (size_t)w * 4u, src, 4u);
    }
    *out = staged;
    *out_stride = row;
    return 0;
}

/* The parts of the shadow that level 0's written boxes map to, their number; 0: rebuild it whole,
 * also where the parts have as many texels. An apron has one part, the rows around all boxes. Its
 * rows 0 and h + 1 repeat rows h - 1 and 0, so a box on an edge row is not enough. */
static unsigned shadow_parts(const struct poulsback_resource *r, bool apron,
                             struct sgx535_texture_box out[SHADOW_BOXES])
{
    const uint32_t w = r->base.width0, h = r->base.height0;
    unsigned count = r->shadow_dirty_count;
    uint64_t texels = 0;
    if (!r->has_shadow || !r->shadow_image || r->shadow_dirty_mask != 1u || r->texture ||
        r->shadow_texture.levels != 1u)
        return 0;
    if (apron) {
        struct sgx535_texture_box b = r->shadow_dirty[0];
        for (unsigned i = 1; i < count; i++)
            b = boxes_joined(&b, &r->shadow_dirty[i]);
        if (!b.y || b.y + b.height >= h)
            return 0;
        out[0] = (struct sgx535_texture_box){0, b.y + 1u, 0, w + 2u, b.height, 1};
        count = 1;
    } else {
        if (r->shadow_texture.width != w || r->shadow_texture.height != h)
            return 0;
        memcpy(out, r->shadow_dirty, count * sizeof(*out));
    }
    for (unsigned i = 0; i < count; i++)
        texels += box_texels(&out[i]);
    return texels < (uint64_t)r->shadow_texture.width * r->shadow_texture.height ? count : 0;
}
/* The placement of R's next shadow. The CPU writes the first one once, whole, from the texture's
 * rows. It reads a shadow only to copy it for a refresh of parts, which it does from a write-back
 * one alone. An import's copy is refreshed so within its frame. */
static enum poulsback_ws_placement shadow_placement(const struct poulsback_resource *r,
                                                    uint64_t bytes)
{
    return r->shadow_changed || r->shadow_copy ? POULSBACK_WS_PLACEMENT_WB : chip_only(bytes);
}
/* Copies the shadow, write-back and sampled by a submitted job, into fresh storage for a refresh of
 * parts; the job keeps the old one. */
static int shadow_copy_forward(struct poulsback_resource_domain *d, struct poulsback_resource *r,
                               bool apron)
{
    const uint64_t bytes = r->shadow_texture.size;
    const uint32_t alloc = (uint32_t)((bytes + 127u) & ~UINT64_C(127));
    struct poulsback_ws_image *fresh = NULL;
    int ret = shadow_spare_take(d, r, alloc, &fresh);
    bool made = false;
    if (!ret && !fresh) {
        poulsback_ws_creation_nowait(d->ws, true);
        ret = poulsback_ws_image_create_storage(d->ws, alloc, shadow_placement(r, alloc), &fresh);
        poulsback_ws_creation_nowait(d->ws, false);
        made = !ret;
    }
    if (!ret)
        ret = storage_copy(fresh, r->shadow_image, bytes);
    if (ret) {
        if (fresh)
            (void)poulsback_ws_image_unref(fresh);
        return ret;
    }
    if (retire_shadow_image(r))
        (void)poulsback_ws_image_unref(r->shadow_image);
    r->shadow_image = fresh;
    r->shadow_alloc = alloc;
    if (!++r->shadow_gen)
        r->shadow_gen = 1u;
    if (apron && made)
        d->apron_bytes += alloc;
    poulsback_metrics_shadow_copy(bytes);
    return 0;
}

/* R has a shadow of another kind than the one asked for. */
static bool shadow_other_kind(const struct poulsback_resource *r, bool apron, bool copy,
                              bool container)
{
    return r->has_shadow &&
           (r->shadow_apron != apron || r->shadow_copy != copy || r->shadow_container != container);
}

static int shadow_acquire(struct pipe_resource *base, bool apron, bool copy, bool container,
                          uint64_t frame, struct sgx535_texture_layout *out_layout,
                          uint64_t *out_gen, struct poulsback_ws_image **out)
{
    struct poulsback_resource_domain *d;
    struct poulsback_resource *r;
    int ret = 0;

    if (!base || !out)
        return -EINVAL;
    *out = NULL;
    if (out_gen)
        *out_gen = 0;
    d = lock_domain(base);
    if (!d)
        return -EINVAL;
    r = find_resource(d, base);
    if (!r) {
        pthread_mutex_unlock(&d->lock);
        return -EINVAL;
    }
    /* Whatever rules a shadow out later drops it, except these owners and maps: a clean one of the
     * kind passes the checks below. */
    if (r->has_shadow && !copy && !r->shadow_dirty_mask &&
        !shadow_other_kind(r, apron, copy, container) && !r->slice_owner && !r->stage_owner &&
        !has_transfer_locked(d, r))
        goto clean;
    /* one-level BGRA stride images: for a twiddled shadow with sides that the core has it for, for
     * an apron with others, within 2048 with the border */
    const bool any_size = poulsback_texture_facts(d->core)->any_size;
    const uint32_t w = r->base.width0, h = r->base.height0;
    const bool image_2d =
        !r->texture && r->base.target == PIPE_TEXTURE_2D && !r->base.last_level &&
        r->base.depth0 == 1u && r->base.array_size == 1u &&
        (r->format == PIPE_FORMAT_B8G8R8A8_UNORM || r->format == PIPE_FORMAT_B8G8R8X8_UNORM) && w &&
        h && r->info.width == w && r->info.height == h && r->info.stride >= w * 4u &&
        (uint64_t)(h - 1u) * r->info.stride + (uint64_t)w * 4u <= r->storage_bytes;
    const bool pot_sides = !(w & (w - 1u)) && !(h & (h - 1u));
    const bool linear_2d = image_2d && (pot_sides || any_size) && w <= SGX535_TEXTURE_MAX_SIZE &&
                           h <= SGX535_TEXTURE_MAX_SIZE;
    const bool apron_eligible = image_2d && !pot_sides && w + 2u <= SGX535_TEXTURE_MAX_SIZE &&
                                h + 2u <= SGX535_TEXTURE_MAX_SIZE;
    /* No texture words take an import at another pitch than the stride layout's (width padded to 32
     * texels). Its producer may write it at any time, so its copy ignores the binds and the
     * disqualification that rule out other shadows. */
    const bool copy_eligible = copy && image_2d && r->external && !r->plane &&
                               w <= SGX535_TEXTURE_MAX_SIZE && h <= SGX535_TEXTURE_MAX_SIZE &&
                               r->info.stride != ((w * 4u + 127u) & ~127u);
    const bool refused = copy ? !copy_eligible : r->shadow_disqualified;
    const bool texture_eligible =
        !apron && r->texture && r->texture->target == SGX535_TEXTURE_2D &&
        r->texture->levels >= 1u && r->texture->depth == 1u &&
        r->texture->type == SGX535_TEXTYPE_STRIDE && r->texture->levels <= 30u &&
        (r->texture->format == SGX535_TEXEL_R8G8B8A8_UNORM ||
         poulsback_texture_filters(r->texture)) &&
        ((any_size || ((r->texture->width & (r->texture->width - 1u)) == 0u &&
                       (r->texture->height & (r->texture->height - 1u)) == 0u))
             ? (r->texture->levels == 1u && r->texture->width <= SGX535_TEXTURE_MAX_SIZE &&
                r->texture->height <= SGX535_TEXTURE_MAX_SIZE)
             : (r->texture->levels > 1u));
    /* A container and a resampled shadow share the storage. A filtered read resamples it for good,
     * and nearest reads then take that one, so that the two kinds never rebuild it in turn. */
    if (container && r->shadow_resampled) {
        pthread_mutex_unlock(&d->lock);
        return -EOPNOTSUPP;
    }
    if (!container && !apron && !copy && r->has_shadow && r->shadow_container &&
        !has_transfer_locked(d, r)) {
        r->shadow_resampled = true;
        if ((ret = drop_shadow_storage(r))) {
            pthread_mutex_unlock(&d->lock);
            return ret;
        }
    }
    if (refused || !r->image || r->native_depth || r->slice_owner || r->stage_owner ||
        util_format_is_depth_or_stencil(r->format) ||
        (!copy &&
         (r->base.bind & (PIPE_BIND_SCANOUT | PIPE_BIND_SHARED | PIPE_BIND_DISPLAY_TARGET))) ||
        (!copy && (apron ? !apron_eligible : !linear_2d && !texture_eligible)) ||
        shadow_other_kind(r, apron, copy, container) || has_transfer_locked(d, r)) {
        pthread_mutex_unlock(&d->lock);
        return -EOPNOTSUPP;
    }
    /* The first sampling draw of another frame rebuilds a copy whole, after every job on the BO,
     * any process's (implicit sync). */
    if (copy && r->has_shadow && r->copy_frame != frame) {
        r->shadow_dirty_mask = 1u;
        dirty_whole(r);
    }
    if (copy && (!r->has_shadow || r->shadow_dirty_mask)) {
        struct pipe_fence_handle *fence = NULL;
        buffers_completed(d);
        ret = poulsback_ws_storage_fence(d->ws, r->image, NULL, NULL, &fence);
        if (ret)
            goto fail;
        if (fence) {
            pthread_mutex_unlock(&d->lock);
            ret = poulsback_ws_fence_wait(d->screen, fence);
            pthread_mutex_lock(&d->lock);
            if (ret)
                goto fail;
            r = find_resource(d, base);
            if (!r || !r->image || r->slice_owner || r->stage_owner || has_transfer_locked(d, r) ||
                shadow_other_kind(r, apron, copy, container)) {
                pthread_mutex_unlock(&d->lock);
                return r ? -EOPNOTSUPP : -EINVAL;
            }
        }
    }

    if (!r->has_shadow || r->shadow_dirty_mask) {
        bool idle = false, waited = false;
        while (r && (copy || !r->shadow_disqualified) && r->image && !r->slice_owner &&
               !r->stage_owner && !has_transfer_locked(d, r) &&
               (buffers_completed(d), poulsback_ws_image_gpu_busy(r->image))) {
            struct pipe_fence_handle *fence = NULL;
            ret = poulsback_ws_storage_fence(d->ws, r->image, NULL, NULL, &fence);
            if (ret)
                goto fail;
            if (!fence) {
                if (idle) {
                    pthread_mutex_unlock(&d->lock);
                    return -EOPNOTSUPP;
                }
                idle = true;
                continue;
            }
            idle = false;
            waited = true;
            pthread_mutex_unlock(&d->lock);
            ret = poulsback_ws_fence_wait(d->screen, fence);
            pthread_mutex_lock(&d->lock);
            if (ret)
                goto fail;
            r = find_resource(d, base);
        }
        if (!r) {
            pthread_mutex_unlock(&d->lock);
            return -EINVAL;
        }
        /* Another context may have made another kind during the wait: ask anew. That ends: a
         * resampled shadow never becomes a container again, and any other kind is refused. */
        if (waited &&
            (shadow_other_kind(r, apron, copy, container) || (container && r->shadow_resampled))) {
            pthread_mutex_unlock(&d->lock);
            return shadow_acquire(base, apron, copy, container, frame, out_layout, out_gen, out);
        }
        if ((!copy && r->shadow_disqualified) || !r->image || r->slice_owner || r->stage_owner ||
            has_transfer_locked(d, r)) {
            pthread_mutex_unlock(&d->lock);
            return -EOPNOTSUPP;
        }
        buffers_completed(d);
        if (r->shadow_image && r->shadow_dirty_mask) {
            bool busy = poulsback_ws_image_gpu_busy(r->shadow_image);
            if (!busy && (ret = poulsback_ws_image_jobs(r->shadow_image, &busy)))
                goto fail;
            /* The jobs that sample it keep it. The rebuild takes fresh storage: a copy when only
             * boxes of level 0 changed. A write-combined one is given up in any case. */
            struct sgx535_texture_box parts[SHADOW_BOXES];
            if ((poulsback_ws_image_write_combined(r->shadow_image) ||
                 (busy && (!shadow_parts(r, apron, parts) || shadow_copy_forward(d, r, apron)))) &&
                (ret = drop_shadow_storage(r)))
                goto fail;
        }
        const uint32_t src_w = r->texture ? r->texture->width : r->base.width0;
        const uint32_t src_h = r->texture ? r->texture->height : r->base.height0;
        const uint32_t src_levels = r->texture ? r->texture->levels : 1u;
        const enum sgx535_texel_format src_fmt = r->texture ? r->texture->format
                                                 : r->format == PIPE_FORMAT_B8G8R8X8_UNORM
                                                     ? SGX535_TEXEL_B8G8R8X8_UNORM
                                                     : SGX535_TEXEL_B8G8R8A8_UNORM;
        const uint32_t shadow_w = any_size ? src_w : next_pot(src_w);
        const uint32_t shadow_h = any_size ? src_h : next_pot(src_h);
        if (!r->has_shadow) {
            const struct sgx_frame_core *const core = sgx_frame_core_of(d->core);
            /* DOUTT names no pitch: the unit derives it from the width, align(width * 4, 128)
             * bytes. An apron and a copy must have it. */
            if ((copy ? core->texture_layout(&r->shadow_texture, SGX535_TEXTURE_2D, src_fmt, src_w,
                                             src_h, 1u, 0u, true) != SGX535_TEXTURE_OK ||
                            r->shadow_texture.type != SGX535_TEXTYPE_STRIDE ||
                            r->shadow_texture.level_pitch[0] != (src_w * 4u + 127u) / 128u * 128u
                 : apron ? core->texture_layout(&r->shadow_texture, SGX535_TEXTURE_2D, src_fmt,
                                                src_w + 2u, src_h + 2u, 1u, 0u,
                                                true) != SGX535_TEXTURE_OK ||
                               r->shadow_texture.type != SGX535_TEXTYPE_STRIDE ||
                               r->shadow_texture.level_pitch[0] !=
                                   ((src_w + 2u) * 4u + 127u) / 128u * 128u
                         : core->texture_layout(&r->shadow_texture, SGX535_TEXTURE_2D, src_fmt,
                                                shadow_w, shadow_h, 1u, src_levels - 1u,
                                                false) != SGX535_TEXTURE_OK) ||
                !r->shadow_texture.size || r->shadow_texture.levels > 30u ||
                r->shadow_texture.levels < src_levels) {
                r->shadow_disqualified = true;
                pthread_mutex_unlock(&d->lock);
                return -EOPNOTSUPP;
            }
            const uint64_t shadow_bytes =
                ((uint64_t)r->shadow_texture.size + 127u) & ~UINT64_C(127);
            if (shadow_bytes > POULSBACK_IMAGE_TOTAL_BYTES || shadow_bytes > UINT32_MAX) {
                r->shadow_disqualified = true;
                pthread_mutex_unlock(&d->lock);
                return -EOPNOTSUPP;
            }
            r->shadow_dirty_mask = (1u << r->shadow_texture.levels) - 1u;
            dirty_whole(r);
            r->has_shadow = true;
            r->shadow_apron = apron;
            r->shadow_container = container;
            r->shadow_copy = copy;
        }
        uint32_t dirty = r->shadow_dirty_mask;
        const uint64_t clock = apron && dirty ? poulsback_ws_completed_seen(d->ws) : 0u;
        /* counted once it is made: a refused allocation asks again */
        const bool strike =
            apron && dirty && r->apron_built && clock - r->apron_clock <= APRON_HOT_JOBS;
        if (strike && r->apron_strikes + 1u >= APRON_STRIKES) {
            r->shadow_disqualified = true;
            ret = drop_shadow_storage(r);
            if (ret)
                goto fail;
            pthread_mutex_unlock(&d->lock);
            return -EOPNOTSUPP;
        }
        struct sgx535_texture_box part[SHADOW_BOXES];
        const unsigned parts = dirty ? shadow_parts(r, apron, part) : 0;
        if (dirty) {
            void *src_map = NULL, *shadow_map = NULL;
            void *staged[30] = {0};
            /* level 0's rows in the image's own map, which stays open until the shadow is
             * written */
            const uint8_t *direct = NULL;
            uint32_t staged_stride[30] = {0};
            uint64_t src_bytes = 0, shadow_bytes = 0;

            if (dirty & (1u << (src_levels - 1u))) {
                for (unsigned lv = src_levels; lv < r->shadow_texture.levels; lv++)
                    dirty |= 1u << lv;
            }
            storage_to_cpu(d, r, true, false);
            ret =
                poulsback_ws_image_cpu_begin(r->image, POULSBACK_WS_CPU_READ, &src_map, &src_bytes);
            if (ret) {
                (void)drop_shadow_storage(r);
                goto fail;
            }
            if (apron) {
                ret = parts ? apron_stage(r, src_map, src_bytes, part[0].y, part[0].height,
                                          &staged[0], &staged_stride[0])
                            : apron_stage(r, src_map, src_bytes, 0u, src_h + 2u, &staged[0],
                                          &staged_stride[0]);
            } else if (copy || (src_levels == 1u && shadow_w == src_w && shadow_h == src_h)) {
                if (dirty & 1u) {
                    if (!r->texture) {
                        const uint64_t needed =
                            (uint64_t)(src_h - 1u) * r->info.stride + src_w * 4u;
                        if (src_bytes < needed)
                            ret = -EPROTO;
                        else
                            direct = src_map;
                    } else {
                        const struct pipe_box src_box = {
                            .width = (int)src_w, .height = (int)src_h, .depth = 1};
                        unsigned tmp_stride = 0;
                        uintptr_t unused_layer = 0;
                        if (src_bytes < r->texture->size) {
                            ret = -EPROTO;
                        } else if (!(staged[0] = poulsback_texture_staging(
                                         r->texture, src_map, 0, &src_box, true, &tmp_stride,
                                         &unused_layer, NULL, 0))) {
                            ret = -ENOMEM;
                        } else {
                            staged_stride[0] = tmp_stride;
                        }
                    }
                }
            } else {
                for (unsigned lv = 0; lv < r->shadow_texture.levels; lv++) {
                    if (!(dirty & (1u << lv)))
                        continue;
                    const unsigned src_lv = lv < src_levels ? lv : (unsigned)src_levels - 1u;
                    ret =
                        poulsback_texture_pot_level(r->texture, src_map, src_lv, &r->shadow_texture,
                                                    lv, container, &staged[lv], &staged_stride[lv]);
                    if (ret)
                        break;
                }
            }
            if (!direct || ret) {
                poulsback_ws_image_cpu_end(r->image);
                direct = NULL;
            }
            if (ret)
                goto dirty_fail;

            if (!r->shadow_image) {
                const uint32_t shadow_alloc =
                    (uint32_t)(((uint64_t)r->shadow_texture.size + 127u) & ~UINT64_C(127));
                ret = shadow_spare_take(d, r, shadow_alloc, &r->shadow_image);
                const bool spare = !ret && r->shadow_image;
                for (unsigned attempt = 0; !spare && attempt < 2 && (!ret || ret == -ENOSPC);
                     attempt++) {
                    poulsback_ws_creation_nowait(d->ws, !attempt);
                    ret = poulsback_ws_image_create_storage(
                        d->ws, shadow_alloc, shadow_placement(r, shadow_alloc), &r->shadow_image);
                    if (ret != -ENOSPC || attempt)
                        break;
                    reclaim(d);
                }
                poulsback_ws_creation_nowait(d->ws, false);
                if (!ret)
                    r->shadow_alloc = shadow_alloc;
                if (!ret && !++r->shadow_gen)
                    r->shadow_gen = 1u;
                if (!ret && apron && !spare)
                    d->apron_bytes += shadow_alloc;
                if (ret)
                    goto dirty_fail;
            }
            ret = poulsback_ws_image_cpu_begin(r->shadow_image, POULSBACK_WS_CPU_WRITE, &shadow_map,
                                               &shadow_bytes);
            if (ret)
                goto dirty_fail;
            if (shadow_bytes < r->shadow_texture.size) {
                ret = -E2BIG;
            } else {
                for (unsigned lv = 0; lv < r->shadow_texture.levels; lv++) {
                    const uint8_t *from = !lv && direct ? direct : staged[lv];
                    const uint32_t stride = !lv && direct ? r->info.stride : staged_stride[lv];
                    if (!from)
                        continue;
                    for (unsigned i = 0; !ret && i < (!lv && parts ? parts : 1u); i++) {
                        const struct sgx535_texture_box whole = {
                            0,
                            0,
                            0,
                            u_minify(r->shadow_texture.width, lv),
                            u_minify(r->shadow_texture.height, lv),
                            1};
                        const struct sgx535_texture_box *b = !lv && parts ? &part[i] : &whole;
                        const struct pipe_box to = {.x = (int)b->x,
                                                    .y = (int)b->y,
                                                    .width = (int)b->width,
                                                    .height = (int)b->height,
                                                    .depth = 1};
                        /* the image's own map starts at its first texel, a stage at its part's */
                        const size_t at =
                            !lv && direct ? (size_t)b->y * stride + (size_t)b->x * 4u : 0;
                        if (!poulsback_texture_write(&r->shadow_texture, shadow_map, lv, &to,
                                                     from + at, stride, 0))
                            ret = -EINVAL;
                    }
                }
            }
            poulsback_ws_image_cpu_end(r->shadow_image);
            if (direct) {
                poulsback_ws_image_cpu_end(r->image);
                direct = NULL;
            }
            if (ret) {
            dirty_fail:
                if (direct)
                    poulsback_ws_image_cpu_end(r->image);
                for (unsigned lv = 0; lv < sizeof(staged) / sizeof(staged[0]); lv++)
                    free(staged[lv]);
                if (ret == -EOPNOTSUPP || ret == -E2BIG)
                    r->shadow_disqualified = true;
                const int drop = drop_shadow_storage(r);
                if (drop) {
                    ret = drop;
                    goto fail;
                }
                if (ret == -EOPNOTSUPP || ret == -E2BIG || ret == -ENOSPC || ret == -ENOMEM) {
                    pthread_mutex_unlock(&d->lock);
                    return ret == -ENOSPC || ret == -ENOMEM ? -EAGAIN : -EOPNOTSUPP;
                }
                goto fail;
            }
            for (unsigned lv = 0; lv < sizeof(staged) / sizeof(staged[0]); lv++)
                free(staged[lv]);
            r->shadow_dirty_mask = 0;
            if (copy)
                r->copy_frame = frame;
            else if (!apron)
                d->pot_rebuilds++;
            else if (r->apron_built)
                d->apron_rebuilds++;
            r->apron_strikes += strike;
            r->apron_built |= apron;
            r->apron_clock = clock;
        }
    }

clean:
    ret = poulsback_ws_image_ref(r->shadow_image);
    if (ret)
        goto fail;
    *out = r->shadow_image;
    if (out_gen)
        *out_gen = r->shadow_gen;
    if (out_layout)
        *out_layout = r->shadow_texture;
    if (apron)
        d->apron_hits++;
    else if (!copy)
        d->pot_hits++;
    pthread_mutex_unlock(&d->lock);
    return 0;

fail:
    error(d, ret);
    pthread_mutex_unlock(&d->lock);
    return ret;
}

int poulsback_resource_pot_acquire(struct pipe_resource *base,
                                   struct sgx535_texture_layout *out_layout, uint64_t *out_gen,
                                   struct poulsback_ws_image **out)
{
    return shadow_acquire(base, false, false, false, 0, out_layout, out_gen, out);
}

int poulsback_resource_container_acquire(struct pipe_resource *base,
                                         struct sgx535_texture_layout *out_layout,
                                         uint64_t *out_gen, struct poulsback_ws_image **out)
{
    return shadow_acquire(base, false, false, true, 0, out_layout, out_gen, out);
}

int poulsback_resource_apron_acquire(struct pipe_resource *base,
                                     struct sgx535_texture_layout *out_layout, uint64_t *out_gen,
                                     struct poulsback_ws_image **out)
{
    return shadow_acquire(base, true, false, false, 0, out_layout, out_gen, out);
}

int poulsback_resource_copy_acquire(struct pipe_resource *base, uint64_t frame,
                                    struct sgx535_texture_layout *out_layout, uint64_t *out_gen,
                                    struct poulsback_ws_image **out)
{
    return shadow_acquire(base, false, true, false, frame, out_layout, out_gen, out);
}
