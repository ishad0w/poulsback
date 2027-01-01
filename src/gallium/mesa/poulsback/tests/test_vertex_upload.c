// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU-only join of the real uploader, canonical resource, slab, WS reservation
 * accounting and frame discard. Fake BOs replace GEM allocation; the engine's
 * one-line discard adapter calls the real writer. No SUBMIT is issued. */
#define align frame_private_align
#include "poulsback_frame_private.h"
#undef align
#include "test_frame_fakes.h"
#include <errno.h>
#include <pthread.h>
#include "poulsback_metrics.h"
/* What an interval of the metrics' clock is counted as. */
static unsigned elapsed[POULSBACK_METRICS_STAGES];
static uint64_t fixture_clock(void)
{
    return poulsback_metrics_active();
}
static void fixture_elapsed(enum poulsback_metrics_stage stage, uint64_t start)
{
    elapsed[stage] += start != 0;
}
#define poulsback_metrics_clock fixture_clock
#define poulsback_metrics_elapsed fixture_elapsed
#include "poulsback_image.c"
#include "poulsback_resource.c"
#undef poulsback_metrics_elapsed
#undef poulsback_metrics_clock
#include "util/u_upload_mgr.h"
#include <linux/sync_file.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/eventfd.h>
#include <unistd.h>

void __wrap_poulsback_engine_discard(struct poulsback_engine *);
void __wrap_poulsback_engine_discard(struct poulsback_engine *engine)
{
    poulsback_frame_discard((struct poulsback_frame_writer *)engine);
}
uint32_t __wrap_poulsback_engine_draws(const struct poulsback_engine *);
uint32_t __wrap_poulsback_engine_draws(const struct poulsback_engine *engine)
{
    return poulsback_frame_draws((const struct poulsback_frame_writer *)engine);
}
/* The model's engine runs no witness programs: nothing to read. */
void __wrap_poulsback_engine_witnesses_done(struct poulsback_engine *);
void __wrap_poulsback_engine_witnesses_done(struct poulsback_engine *engine)
{
    (void)engine;
}
int __wrap_poulsback_engine_destroy(struct poulsback_engine *, int *);
int __wrap_poulsback_engine_destroy(struct poulsback_engine *engine, int *status)
{
    poulsback_frame_writer_destroy((struct poulsback_frame_writer *)engine);
    *status = 1;
    return 0;
}
static int model_fence = -1, model_status, model_query_error;
static bool storage_running; /* a job still writes the storage whose fence is exported */
int ioctl(int fd, unsigned long request, ...)
{
    va_list args;
    CHECK(fd == model_fence && request == SYNC_IOC_FILE_INFO);
    va_start(args, request);
    struct sync_file_info *info = va_arg(args, struct sync_file_info *);
    va_end(args);
    if (model_query_error) {
        errno = model_query_error;
        return -1;
    }
    info->num_fences = 1;
    info->status = model_status;
    return 0;
}
static unsigned large_live, large_allocs, large_frees;
static bool no_space; /* the kernel's BO budget refuses a creation */
static unsigned nowait_refusals, waited_refusals;
static bool fail_frame, tested_oom;
static int frame_alloc(void *data, uint32_t cls, uint64_t bytes, struct poulsback_frame_bo *out)
{
    return fail_frame ? -ENOMEM : fake_alloc(data, cls, bytes, out);
}
int drmIoctl(int fd, unsigned long request, void *arg)
{
    CHECK(fd >= 0);
    if (request == DRM_IOCTL_PB_BO_CREATE) {
        struct poulsback_bo_create *bo = arg;
        CHECK(bo->abi == POULSBACK_BO_ABI && bo->bo_class == POULSBACK_BO_CLASS_GENERAL &&
              !(bo->flags & ~POULSBACK_BO_NO_WAIT) &&
              (bo->size == (32u << 20) || bo->size == POULSBACK_SLAB_BYTES)); /* or a slab's */
        if (no_space) {
            (bo->flags & POULSBACK_BO_NO_WAIT) ? nowait_refusals++ : waited_refusals++;
            errno = ENOSPC;
            return -1;
        }
        large_live++;
        bo->handle = 100u + ++large_allocs;
        bo->gpu_va = 0x70000000u + (large_allocs - 1u) * (64u << 20);
        bo->mmap_offset = 0; /* /dev/zero supplies CPU-only test mappings. */
        return 0;
    }
    if (request == DMA_BUF_IOCTL_EXPORT_SYNC_FILE) {
        /* Storage busy with no job of its own (another context's open frame reads it): a
         * signalled fence, so wait_idle finds none to wait for. */
        struct dma_buf_export_sync_file *sync = arg;
        CHECK(sync->flags == DMA_BUF_SYNC_RW);
        model_fence = sync->fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        CHECK(sync->fd >= 0);
        model_status = !storage_running;
        return 0;
    }
    CHECK(request == DRM_IOCTL_GEM_CLOSE && large_live);
    const struct drm_gem_close *bo = arg;
    CHECK(bo->handle > 100u && bo->handle <= 100u + large_allocs);
    large_live--;
    large_frees++;
    return 0;
}
/* A flush submits the open frame of FLUSH_ENDS, which then holds nothing. */
static struct poulsback_ws_render *flush_ends;
static unsigned flushes;
static void model_flush(struct pipe_context *ctx, struct pipe_fence_handle **fence, unsigned flags)
{
    CHECK(ctx && !fence && !flags);
    flushes++;
    if (flush_ends)
        flush_ends->open_sequence = 0;
}
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
    CHECK(fd >= 0 && handle && flags == DRM_CLOEXEC && prime_fd);
    *prime_fd = open("/dev/null", O_RDONLY | O_CLOEXEC); /* the caller closes it */
    return *prime_fd < 0 ? -1 : 0;
}
#define BUFFER_BYTES 4096
static void *map_range(struct pipe_context *ctx, struct pipe_resource *buffer, unsigned usage,
                       int x, int width, struct pipe_transfer **transfer)
{
    const struct pipe_box box = {.x = x, .width = width, .height = 1, .depth = 1};
    *transfer = NULL;
    return ctx->buffer_map(ctx, buffer, 0, usage, &box, transfer);
}
static unsigned open_transfers(const struct poulsback_resource_domain *d)
{
    unsigned n = 0;
    for (const struct poulsback_transfer *t = d->transfers; t; t = t->next)
        n++;
    return n;
}
/* A mapped buffer's other ranges stay reachable (glClearBufferSubData): a map or
 * clear of a range no open transfer overlaps is admitted and the others refuse, bytes
 * unchanged; a buffer with an open transfer is never renamed, so its pointer stays valid. */
static void two_transfers(struct pipe_context *ctx, struct pipe_screen *screen,
                          struct poulsback_resource_domain *d, struct poulsback_ws *ws)
{
    const struct pipe_resource t = {.target = PIPE_BUFFER,
                                    .format = PIPE_FORMAT_R8_UNORM,
                                    .width0 = BUFFER_BYTES,
                                    .height0 = 1,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_VERTEX_BUFFER};
    const unsigned rw = PIPE_MAP_READ | PIPE_MAP_WRITE;
    const uint8_t pattern[4] = {1, 2, 3, 4};
    uint8_t model[BUFFER_BYTES];
    struct pipe_resource *buffer = screen->resource_create(screen, &t);
    struct poulsback_resource *r = (struct poulsback_resource *)buffer;
    struct pipe_transfer *t1, *t2, *t3;
    CHECK(buffer && !d->error);
    memset(model, 0xaa, sizeof(model));
    ctx->buffer_subdata(ctx, buffer, 0, 0, BUFFER_BYTES, model);
    uint8_t *p1 = map_range(ctx, buffer, rw, 64, 16, &t1);
    CHECK(p1 == r->cpu + 64 && t1 && r->mapped == 1);
    memset(p1, 0x11, 16);
    memset(model + 64, 0x11, 16);
    /* every way to overlap [64, 80): inside, around, across either end, equal, whole */
    static const int overlap[][2] = {{64, 16}, {70, 4}, {60, 8}, {72, 16}, {0, BUFFER_BYTES},
                                     {63, 2},  {79, 2}, {0, 65}, {79, 100}};
    for (unsigned i = 0; i < sizeof(overlap) / sizeof(overlap[0]); i++) {
        CHECK(!map_range(ctx, buffer, rw, overlap[i][0], overlap[i][1], &t2) && !t2);
        CHECK(d->error == -EBUSY && r->mapped == 1 && open_transfers(d) == 1);
        d->error = 0;
        CHECK(!memcmp(r->cpu, model, BUFFER_BYTES) && p1 == r->cpu + 64);
    }
    /* a whole-resource discard overlaps every transfer, its box aside: it would empty the valid range */
    CHECK(!map_range(ctx, buffer, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_WHOLE_RESOURCE, 0, 16, &t2));
    CHECK(!t2 && d->error == -EBUSY && r->mapped == 1 && open_transfers(d) == 1);
    CHECK(util_ranges_intersect(&r->valid, 64, 80) && !memcmp(r->cpu, model, BUFFER_BYTES));
    d->error = 0;
    /* disjoint ranges, touching or not, before, after and at the end: own pointer, same storage */
    static const int disjoint[][2] = {{48, 16}, {80, 16}, {0, 16}, {BUFFER_BYTES - 16, 16}};
    for (unsigned i = 0; i < sizeof(disjoint) / sizeof(disjoint[0]); i++) {
        uint8_t *p = map_range(ctx, buffer, rw, disjoint[i][0], 16, &t2);
        CHECK(p == r->cpu + disjoint[i][0] && p != p1 && t2 && r->mapped == 2 &&
              open_transfers(d) == 2 && !d->error);
        memset(p, 0x40 + (int)i, 16);
        memset(model + disjoint[i][0], 0x40 + (int)i, 16);
        ctx->buffer_unmap(ctx, t2);
        CHECK(r->mapped == 1 && open_transfers(d) == 1 && p1 == r->cpu + 64);
    }
    /* either transfer may go first; the other keeps its bytes and its flush */
    uint8_t *p2 = map_range(ctx, buffer, rw | PIPE_MAP_FLUSH_EXPLICIT, 16, 16, &t2);
    CHECK(p2 == r->cpu + 16 && t2 && r->mapped == 2);
    memset(p2, 0x22, 16);
    memset(model + 16, 0x22, 16);
    ctx->buffer_unmap(ctx, t1);
    CHECK(r->mapped == 1 && open_transfers(d) == 1 && &d->transfers->base == t2);
    const struct pipe_box part = {.x = 8, .width = 8, .height = 1, .depth = 1};
    ctx->transfer_flush_region(ctx, t2, &part);
    CHECK(!d->error && !memcmp(r->cpu, model, BUFFER_BYTES));
    p1 = map_range(ctx, buffer, rw, 64, 16, &t1); /* the freed range maps again, the held one not */
    CHECK(p1 == r->cpu + 64 && r->mapped == 2);
    CHECK(!map_range(ctx, buffer, rw, 24, 16, &t3) && d->error == -EBUSY);
    d->error = 0;
    ctx->buffer_unmap(ctx, t2);
    CHECK(r->mapped == 1 && &d->transfers->base == t1 && p1 == r->cpu + 64);
    memset(p1, 0x33, 16);
    memset(model + 64, 0x33, 16);
    ctx->buffer_unmap(ctx, t1);
    CHECK(!r->mapped && !d->transfers && !memcmp(r->cpu, model, BUFFER_BYTES));

    /* Reads share bytes: feedback maps an interleaved buffer once for each array. A write over
     * either read refuses, and so does a read over a write. */
    p1 = map_range(ctx, buffer, PIPE_MAP_READ, 0, 96, &t1);
    p2 = map_range(ctx, buffer, PIPE_MAP_READ, 16, 96, &t2);
    CHECK(p1 == r->cpu && p2 == r->cpu + 16 && !d->error && r->mapped == 2);
    static const unsigned writes[] = {PIPE_MAP_WRITE, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE,
                                      PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED,
                                      PIPE_MAP_WRITE | PIPE_MAP_DISCARD_WHOLE_RESOURCE};
    for (unsigned i = 0; i < ARRAY_SIZE(writes); i++) {
        CHECK(!map_range(ctx, buffer, writes[i], 100, 4, &t3) && d->error == -EBUSY);
        d->error = 0;
    }
    ctx->buffer_unmap(ctx, t1);
    ctx->buffer_unmap(ctx, t2);
    p1 = map_range(ctx, buffer, PIPE_MAP_WRITE, 0, 16, &t1);
    CHECK(p1 && !map_range(ctx, buffer, PIPE_MAP_READ, 8, 16, &t2) && d->error == -EBUSY);
    d->error = 0;
    ctx->buffer_unmap(ctx, t1);
    CHECK(!r->mapped && !d->transfers && !memcmp(r->cpu, model, BUFFER_BYTES));

    /* clear_buffer is u_default_clear_buffer over buffer_map: beside a mapped range it writes
     * exactly its pattern (a partial last element too) and leaves the mapped bytes, whose
     * pointer stays valid; over it, it writes nothing. */
    p1 = map_range(ctx, buffer, rw, 64, 16, &t1);
    CHECK(p1 == r->cpu + 64);
    static const unsigned clears[][2] = {{128, 25}, {48, 16}, {80, 16}, {0, 64}, {96, 3000}};
    for (unsigned i = 0; i < sizeof(clears) / sizeof(clears[0]); i++) {
        for (unsigned k = 0; k < clears[i][1]; k++)
            model[clears[i][0] + k] = pattern[k % 4];
        ctx->clear_buffer(ctx, buffer, clears[i][0], clears[i][1], pattern, 4);
        CHECK(!d->error && !memcmp(r->cpu, model, BUFFER_BYTES) && p1 == r->cpu + 64);
        CHECK(r->mapped == 1 && open_transfers(d) == 1);
    }
    static const unsigned refused[][2] = {{60, 8}, {64, 16}, {70, 4}, {79, 20}, {0, BUFFER_BYTES}};
    for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        ctx->clear_buffer(ctx, buffer, refused[i][0], refused[i][1], pattern, 4);
        CHECK(d->error == -EBUSY && !memcmp(r->cpu, model, BUFFER_BYTES) && r->mapped == 1);
        d->error = 0;
    }
    ctx->buffer_unmap(ctx, t1);
    ctx->clear_buffer(ctx, buffer, 60, 8, pattern, 4); /* nothing open: the same range clears */
    for (unsigned k = 0; k < 8; k++)
        model[60 + k] = pattern[k % 4];
    CHECK(!d->error && !r->mapped && !memcmp(r->cpu, model, BUFFER_BYTES));

    /* Whichever read map ends first, no write joins the one still open, and an invalidation leaves
     * the storage and its bytes while one is open. */
    const struct poulsback_slab_entry *shared = r->storage;
    for (unsigned first = 0; first < 2; first++) {
        const uint8_t *whole = map_range(ctx, buffer, PIPE_MAP_READ, 0, BUFFER_BYTES, &t1);
        const uint8_t *some = map_range(ctx, buffer, PIPE_MAP_READ, 60, 8, &t2);
        struct pipe_transfer *const pair[2] = {t1, t2};
        CHECK(whole && whole == r->cpu && some == whole + 60 && r->mapped == 2 && !d->error);
        for (unsigned open = 2; open; open--) {
            static const unsigned writes[] = {PIPE_MAP_READ | PIPE_MAP_WRITE, PIPE_MAP_WRITE,
                                              PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED,
                                              PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE,
                                              PIPE_MAP_WRITE | PIPE_MAP_DISCARD_WHOLE_RESOURCE};
            for (unsigned i = 0; i < sizeof(writes) / sizeof(writes[0]); i++) {
                CHECK(!map_range(ctx, buffer, writes[i], 64, 16, &t3) && d->error == -EBUSY);
                d->error = 0;
            }
            poulsback_resource_buffer_invalidate(ctx, buffer);
            CHECK(r->mapped == open && open_transfers(d) == open && r->storage == shared &&
                  util_ranges_intersect(&r->valid, 0, BUFFER_BYTES) &&
                  !memcmp(whole, model, BUFFER_BYTES));
            ctx->buffer_unmap(ctx, pair[open == 2 ? first : !first]);
        }
        CHECK(!r->mapped && !d->error);
    }
    pipe_resource_reference(&buffer, NULL);

    /* Busy storage (B's open frame reads it) beside an open transfer is waited for and never
     * renamed; the same writes to buffers with no transfer rename them, as before. */
    struct poulsback_ws_render *b = calloc(1, sizeof(*b));
    struct pipe_resource *buffers[3];
    struct poulsback_resource_gpu pinned[3];
    struct poulsback_resource *rs[3];
    uint8_t fresh[BUFFER_BYTES];
    CHECK(b);
    b->ws = ws;
    b->next = ws->renders;
    ws->renders = b;
    ctx->flush = model_flush;
    memset(fresh, 0xaa, sizeof(fresh));
    for (unsigned i = 0; i < 3; i++) {
        buffers[i] = screen->resource_create(screen, &t);
        rs[i] = (struct poulsback_resource *)buffers[i];
        CHECK(buffers[i]);
        ctx->buffer_subdata(ctx, buffers[i], 0, 0, BUFFER_BYTES, fresh);
        CHECK(!poulsback_resource_buffer_gpu(buffers[i], poulsback_ws_render_frame_sequence(b),
                                             &pinned[i]));
        CHECK(!pthread_mutex_lock(&d->lock) && storage_busy(d, rs[i]) &&
              !pthread_mutex_unlock(&d->lock));
    }
    const struct poulsback_slab_entry *held = rs[0]->storage;
    uint8_t *q1 = map_range(ctx, buffers[0], PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED, 0, 16, &t1);
    CHECK(q1 == pinned[0].cpu && t1 && rs[0]->mapped == 1);
    memset(q1, 0x11, 16);
    memcpy(model, fresh, sizeof(model));
    memset(model, 0x11, 16);
    /* A discard with DONTBLOCK is refused at once, with no flush and no rename;
     * with no transfer it renames. */
    const unsigned discard = PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE | PIPE_MAP_DONTBLOCK;
    CHECK(!map_range(ctx, buffers[0], discard, 32, 16, &t2) && d->error == -EBUSY && !flushes);
    d->error = 0;
    CHECK(rs[0]->storage == held && rs[0]->cpu == q1 && !memcmp(q1, model, 16) &&
          rs[0]->mapped == 1);
    uint8_t *q = map_range(ctx, buffers[1], discard, 32, 16, &t2);
    CHECK(q && q != pinned[1].cpu + 32 && !flushes && !d->error);
    ctx->buffer_unmap(ctx, t2);
    /* A write that keeps the bytes flushes and waits; the frame stays open and no fence is
     * to be had, so it is refused beside the transfer, and renames without one. */
    CHECK(!map_range(ctx, buffers[0], rw, 32, 16, &t2) && d->error == -EBUSY && flushes == 1);
    d->error = 0;
    CHECK(rs[0]->storage == held && rs[0]->cpu == q1 && !memcmp(q1, model, 16) &&
          rs[0]->mapped == 1 && open_transfers(d) == 1);
    const struct poulsback_slab_entry *old = rs[2]->storage;
    q = map_range(ctx, buffers[2], rw, 32, 16, &t2);
    CHECK(q && q == rs[2]->cpu + 32 && rs[2]->storage != old && flushes == 2 && !d->error);
    CHECK(!memcmp(rs[2]->cpu, fresh, BUFFER_BYTES));
    ctx->buffer_unmap(ctx, t2);
    /* The flush submits the frame: the discard waited for it, found the storage idle and
     * wrote in place beside the transfer, whose pointer and bytes held. */
    flush_ends = b;
    q = map_range(ctx, buffers[0], PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, 32, 16, &t2);
    CHECK(q == pinned[0].cpu + 32 && t2 && flushes == 3 && !b->open_sequence && !d->error);
    CHECK(rs[0]->storage == held && rs[0]->cpu == q1 && !memcmp(q1, model, 16));
    ctx->buffer_unmap(ctx, t2);
    ctx->buffer_unmap(ctx, t1);
    CHECK(!rs[0]->mapped && !d->transfers && !memcmp(rs[0]->cpu, model, 16));
    flush_ends = NULL;
    ctx->flush = NULL;
    /* A direct index list's bytes count as written from the draw on. Bytes the client never
     * wrote are written in place while B's open frame uses the storage; the bytes a list of
     * that frame reads are not: their write takes other storage, in every context. */
    {
        struct pipe_resource *ib = screen->resource_create(screen, &t);
        struct poulsback_resource *ir = (struct poulsback_resource *)ib;
        struct poulsback_resource_gpu g;
        const uint64_t seq = poulsback_ws_render_frame_sequence(b);
        const unsigned flushed = flushes;
        CHECK(ib && seq);
        ctx->buffer_subdata(ctx, ib, 0, 0, 64, fresh);
        CHECK(!poulsback_resource_buffer_gpu(ib, seq, &g));
        const struct poulsback_slab_entry *used = ir->storage;
        ctx->buffer_subdata(ctx, ib, 0, 256, 64, fresh);
        CHECK(ir->storage == used && !d->error);
        CHECK(!poulsback_resource_buffer_read(ib, seq, 1024, 64, &g) && g.handle == used->handle &&
              g.gpu_va == used->gpu_va && ir->storage == used);
        memset(model, 0x33, 16);
        ctx->buffer_subdata(ctx, ib, 0, 1024 + 32, 16, model);
        CHECK(ir->storage != used && !d->error && flushes == flushed &&
              !memcmp((const uint8_t *)ir->cpu + 1024 + 32, model, 16) &&
              ((const uint8_t *)g.cpu)[1024 + 32] != 0x33);
        pipe_resource_reference(&ib, NULL);
    }
    /* Stream through a fully initialised buffer. A later, shorter fetch must not
     * hide the end of an earlier one. A write over the last byte still renames. */
    {
        struct pipe_resource *vb = screen->resource_create(screen, &t);
        struct poulsback_resource *vr = (struct poulsback_resource *)vb;
        struct poulsback_resource_gpu g;
        const uint64_t seq = poulsback_ws_render_frame_sequence(b);
        CHECK(vb && seq);
        ctx->buffer_subdata(ctx, vb, 0, 0, BUFFER_BYTES, fresh);
        /* The first write of a part after a job's read renames. From then on the storage notes
         * what jobs read. */
        CHECK(!poulsback_resource_buffer_fetch(vb, seq, 0, 16, &g));
        ctx->buffer_subdata(ctx, vb, 0, 0, 16, fresh);
        CHECK(vr->cpu != g.cpu && !d->error);
        CHECK(!poulsback_resource_buffer_fetch(vb, seq, 64, 128, &g));
        CHECK(!poulsback_resource_buffer_fetch(vb, seq, 0, 64, &g));
        memset(model, 0x55, 16);
        ctx->buffer_subdata(ctx, vb, 0, 128, 16, model);
        CHECK(vr->cpu == g.cpu && !d->error && !memcmp(vr->cpu + 128, model, 16));
        ctx->buffer_subdata(ctx, vb, 0, 127, 16, model);
        CHECK(vr->cpu != g.cpu && !d->error && ((const uint8_t *)g.cpu)[127] == 0xaa &&
              vr->cpu[127] == 0x55 && vr->cpu[143] == 0x55);
        CHECK(!poulsback_resource_buffer_fetch(vb, seq, 0, 32, &g));
        ctx->buffer_subdata(ctx, vb, 0, 32, 16, model);
        CHECK(vr->cpu == g.cpu && !d->error);
        /* A direct index list in the same storage also keeps its bytes. */
        CHECK(!poulsback_resource_buffer_read(vb, seq, 256, 64, &g));
        CHECK(!poulsback_resource_buffer_fetch(vb, seq, 0, 32, &g));
        ctx->buffer_subdata(ctx, vb, 0, 256, 16, model);
        CHECK(vr->cpu != g.cpu && !d->error && ((const uint8_t *)g.cpu)[256] == 0xaa &&
              vr->cpu[256] == 0x55);
        pipe_resource_reference(&vb, NULL);
    }
    ws->renders = b->next;
    free(b);
    for (unsigned i = 0; i < 3; i++)
        pipe_resource_reference(&buffers[i], NULL);
}
/* A buffer of BYTES bytes, all VALUE, which the open frame of B reads (B NULL: idle). */
static struct pipe_resource *orphan(struct pipe_context *ctx, uint32_t bytes, uint8_t value,
                                    struct poulsback_ws_render *b,
                                    struct poulsback_resource_gpu *read)
{
    const struct pipe_resource t = {.target = PIPE_BUFFER,
                                    .format = PIPE_FORMAT_R8_UNORM,
                                    .width0 = bytes,
                                    .height0 = 1,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_VERTEX_BUFFER};
    struct pipe_resource *buffer = ctx->screen->resource_create(ctx->screen, &t);
    CHECK(buffer);
    ctx->clear_buffer(ctx, buffer, 0, bytes, &value, 1);
    CHECK(!poulsback_resource_buffer_get(buffer, b ? poulsback_ws_render_frame_sequence(b) : 0,
                                         read));
    return buffer;
}
static bool all(const void *bytes, size_t count, uint8_t value)
{
    const uint8_t *p = bytes;
    for (size_t i = 0; i < count; i++)
        if (p[i] != value)
            return false;
    return true;
}
/* The storage's allocations so far. */
static uint64_t allocations(const struct poulsback_resource_domain *d)
{
    struct poulsback_slab_stats stats;
    poulsback_slab_read_stats(d->slab, 0, &stats);
    return stats.allocs;
}
/* Whether invalidating a buffer that a frame reads, whose new storage lands on bytes that CTX wrote
 * into another buffer, clears them. */
static bool orphan_cleared(struct pipe_context *ctx, struct pipe_context *caller,
                           struct poulsback_ws_render *b)
{
    struct poulsback_resource_gpu gone, read;
    struct pipe_resource *before = orphan(ctx, BUFFER_BYTES, 0x5c, NULL, &gone);
    struct pipe_resource *x = orphan(ctx, BUFFER_BYTES, 0x11, b, &read);
    const struct poulsback_resource *r = (const struct poulsback_resource *)x;
    pipe_resource_reference(&before, NULL);
    poulsback_resource_buffer_invalidate(caller, x);
    CHECK(r->storage->gpu_va == gone.gpu_va && r->cpu == gone.cpu);
    const bool cleared = all(r->cpu, BUFFER_BYTES, 0);
    CHECK(cleared || all(r->cpu, BUFFER_BYTES, 0x5c));
    pipe_resource_reference(&x, NULL);
    return cleared;
}
/* glBufferData without data on a buffer of the same size: idle storage is used again, storage that
 * a frame reads is replaced and keeps its bytes, and a buffer that cannot be replaced keeps its
 * bytes from the unsynchronized writes that follow. */
static void orphaned(struct pipe_context *ctx, struct poulsback_resource_domain *d,
                     struct poulsback_ws *ws)
{
    const unsigned unsync = PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED;
    const uint32_t large = 32u << 20;
    struct poulsback_ws_render *b = calloc(1, sizeof(*b));
    struct poulsback_resource_gpu read, now;
    struct pipe_transfer *t1, *t2;
    struct pipe_resource *x;
    struct poulsback_resource *r;
    uint64_t made, serial[2];
    uint32_t writes[2];
    uint8_t *map;
    CHECK(b && !d->error);
    b->ws = ws;
    b->next = ws->renders;
    ws->renders = b;
    ctx->flush = model_flush;
    unsigned flushed = flushes;

    /* Idle: the same storage, no allocation. What was computed from the bytes is out of date. */
    x = orphan(ctx, BUFFER_BYTES, 0x11, NULL, &read);
    r = (struct poulsback_resource *)x;
    CHECK(poulsback_resource_buffer_writes(x, &serial[0], &writes[0]));
    made = allocations(d);
    poulsback_resource_buffer_invalidate(ctx, x);
    CHECK(r->cpu == read.cpu && allocations(d) == made && r->valid.start >= r->valid.end);
    CHECK(poulsback_resource_buffer_writes(x, &serial[1], &writes[1]));
    CHECK(serial[0] == serial[1] && writes[0] != writes[1]);
    /* nothing written since: a second call and a frame's read change nothing */
    CHECK(!poulsback_resource_buffer_get(x, poulsback_ws_render_frame_sequence(b), &read));
    poulsback_resource_buffer_invalidate(ctx, x);
    CHECK(r->cpu == read.cpu && allocations(d) == made);
    pipe_resource_reference(&x, NULL);

    /* Busy: other storage, at once. The frame's bytes stay through the writes that follow, and the
     * next draw's lookup of the same resource gives the new address. */
    x = orphan(ctx, BUFFER_BYTES, 0x22, b, &read);
    r = (struct poulsback_resource *)x;
    CHECK(poulsback_resource_buffer_writes(x, &serial[0], &writes[0]));
    made = allocations(d);
    poulsback_resource_buffer_invalidate(ctx, x);
    CHECK(allocations(d) == made + 1u && r->cpu != read.cpu && r->valid.start >= r->valid.end);
    CHECK(poulsback_resource_buffer_writes(x, &serial[1], &writes[1]) && writes[0] != writes[1]);
    map = map_range(ctx, x, unsync, 0, BUFFER_BYTES, &t1);
    CHECK(map == r->cpu && t1);
    memset(map, 0x33, BUFFER_BYTES);
    ctx->buffer_unmap(ctx, t1);
    CHECK(all(read.cpu, BUFFER_BYTES, 0x22));
    CHECK(!poulsback_resource_buffer_get(x, poulsback_ws_render_frame_sequence(b), &now));
    CHECK(now.gpu_va != read.gpu_va && now.cpu == map && all(now.cpu, BUFFER_BYTES, 0x33));
    pipe_resource_reference(&x, NULL);

    /* Mapped: the pointer, the bytes and the written range stay, idle or busy. After the call the
     * frontend writes unsynchronized, so the first such write takes other storage while the frame
     * reads this one; the writes after it go in place. */
    x = orphan(ctx, BUFFER_BYTES, 0x44, NULL, &read);
    r = (struct poulsback_resource *)x;
    CHECK(map_range(ctx, x, unsync, 0, 16, &t1) == read.cpu);
    poulsback_resource_buffer_invalidate(ctx, x);
    CHECK(r->cpu == read.cpu && r->valid.end == BUFFER_BYTES);
    ctx->buffer_unmap(ctx, t1);
    CHECK(!poulsback_resource_buffer_get(x, poulsback_ws_render_frame_sequence(b), &read));
    CHECK(map_range(ctx, x, unsync, 0, 16, &t1) == read.cpu);
    poulsback_resource_buffer_invalidate(ctx, x);
    CHECK(r->cpu == read.cpu && r->valid.end == BUFFER_BYTES);
    ctx->buffer_unmap(ctx, t1);
    CHECK(flushes == flushed);
    map = map_range(ctx, x, unsync | PIPE_MAP_DISCARD_RANGE, 32, 16, &t1);
    CHECK(map && r->cpu != read.cpu && map == r->cpu + 32);
    memset(map, 0x55, 16);
    ctx->buffer_unmap(ctx, t1);
    CHECK(all(read.cpu, BUFFER_BYTES, 0x44) && all(r->cpu, 32, 0x44));
    CHECK(!poulsback_resource_buffer_get(x, poulsback_ws_render_frame_sequence(b), &read));
    CHECK(map_range(ctx, x, unsync, 0, 16, &t1) == read.cpu && r->cpu == read.cpu);
    ctx->buffer_unmap(ctx, t1);
    /* A write that does not discard, beside the transfer: refused while a frame that its flush does
     * not submit reads the storage. */
    CHECK(map_range(ctx, x, unsync, 0, 16, &t1) == read.cpu);
    poulsback_resource_buffer_invalidate(ctx, x);
    CHECK(!map_range(ctx, x, unsync, 32, 16, &t2) && !t2 && r->cpu == read.cpu);
    CHECK(d->error == -EBUSY && flushes == ++flushed);
    d->error = 0;
    ctx->buffer_unmap(ctx, t1);
    /* Once the flush submits that frame, the write finds the storage idle and goes in place. The
     * writes after it are unsynchronized again: no flush, whatever later frames read. */
    flush_ends = b;
    for (unsigned i = 0; i < 3; i++) {
        CHECK(map_range(ctx, x, unsync, 0, 16, &t1) == read.cpu && flushes == flushed + 1u);
        ctx->buffer_unmap(ctx, t1);
        CHECK(!poulsback_resource_buffer_get(x, poulsback_ws_render_frame_sequence(b), &read));
    }
    flush_ends = NULL;
    flushed++;
    pipe_resource_reference(&x, NULL);

    /* Over 1 MiB, a BO of its own: idle it is used again, busy it is replaced. */
    x = orphan(ctx, large, 0x66, NULL, &read);
    r = (struct poulsback_resource *)x;
    const unsigned bos = large_allocs;
    poulsback_resource_buffer_invalidate(ctx, x);
    CHECK(r->cpu == read.cpu && large_allocs == bos);
    ctx->clear_buffer(ctx, x, 0, 64, &(uint8_t){0x77}, 1);
    CHECK(!poulsback_resource_buffer_get(x, poulsback_ws_render_frame_sequence(b), &read));
    /* No memory: the storage and its bytes stay, and no error is kept, since nothing is lost. An
     * unsynchronized write is refused rather than put under the frame, until there is memory. */
    no_space = true;
    poulsback_resource_buffer_invalidate(ctx, x);
    CHECK(r->cpu == read.cpu && r->valid.end == 64 && !d->error);
    CHECK(!map_range(ctx, x, unsync | PIPE_MAP_DISCARD_RANGE, 0, 16, &t1) && !t1);
    CHECK(d->error == -ENOSPC && r->cpu == read.cpu && all(read.cpu, 64, 0x77));
    CHECK(!map_range(ctx, x, unsync, 0, 16, &t1) && !t1 && flushes == flushed + 1u);
    d->error = 0;
    no_space = false;
    poulsback_resource_buffer_invalidate(ctx, x);
    CHECK(r->cpu != read.cpu && large_allocs == bos + 1u && all(r->cpu, large, 0));
    CHECK(all(read.cpu, 64, 0x77) && !d->error);
    pipe_resource_reference(&x, NULL);

    /* A context sees bytes of its own at most: with one context that writes buffers the new storage
     * is not cleared; it is for a caller that wrote none, for a context made at the writer's
     * address, and for every caller once two contexts have written. */
    struct pipe_context other = {.screen = ctx->screen};
    poulsback_resource_context_init(&other);
    CHECK(!orphan_cleared(ctx, ctx, b) && orphan_cleared(ctx, &other, b));
    CHECK(!orphan_cleared(ctx, ctx, b));
    poulsback_resource_context_init(ctx);
    CHECK(orphan_cleared(ctx, ctx, b));
    d->writers = false;
    CHECK(!orphan_cleared(ctx, ctx, b));
    x = orphan(&other, 16, 0x12, NULL, &read);
    pipe_resource_reference(&x, NULL);
    CHECK(orphan_cleared(ctx, ctx, b) && orphan_cleared(ctx, &other, b));

    CHECK(!d->error && !open_transfers(d));
    ctx->flush = NULL;
    ws->renders = b->next;
    free(b);
}
static struct u_upload_mgr *raw_upload(struct pipe_context *ctx, struct poulsback_ws_render *r,
                                       bool referenced, bool retain_uploader)
{
    const unsigned bytes = 32u << 20;
    struct u_upload_mgr *u = u_upload_create_default(ctx);
    struct pipe_resource *buffer = NULL;
    struct poulsback_resource_gpu gpu;
    unsigned offset;
    void *map = NULL;
    CHECK(u);
    u_upload_alloc_ref(u, 0, bytes, 16, &offset, &buffer, &map);
    CHECK(map && buffer && buffer->width0 == bytes && !offset);
    memset(map, 0x7b, bytes);
    u_upload_unmap(u);
    uint64_t sequence = poulsback_ws_render_frame_sequence(r);
    CHECK(!poulsback_resource_buffer_gpu(buffer, sequence, &gpu));
    CHECK(gpu.bytes == bytes && gpu.gpu_va >= 0x70000000u && gpu.gpu_va + bytes <= 0xd0000000u &&
          ((const uint8_t *)gpu.cpu)[0] == 0x7b && ((const uint8_t *)gpu.cpu)[bytes - 1u] == 0x7b);
    /* A rejected frame after marking the allocation has no submitted owner. */
    struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    const struct poulsback_frame_gpu_draw invalid = {0};
    CHECK(poulsback_frame_draw_gpu((struct poulsback_frame_writer *)r->engine, &s, &invalid) ==
          -EINVAL);
    CHECK(!poulsback_frame_draws((struct poulsback_frame_writer *)r->engine));
    struct poulsback_frame_gpu_program p = program(false, 9000);
    const uint32_t constants[] = {0, 0, 0x3f800000u};
    struct poulsback_frame_gpu_draw draw = {.program = &p,
                                            .element_count = 1,
                                            .element = {{gpu.handle, gpu.gpu_va, 4, 16}},
                                            .constants = constants,
                                            .constant_count = 3,
                                            .index_handle = gpu.handle,
                                            .index_address = gpu.gpu_va,
                                            .count = 3};
    if (!tested_oom) {
        fail_frame = true;
        CHECK(prepared_draw_gpu((struct poulsback_frame_writer *)r->engine, &s, &draw) == -ENOMEM);
        fail_frame = false;
        tested_oom = true;
        CHECK(!poulsback_frame_draws((struct poulsback_frame_writer *)r->engine));
    }
    if (referenced) {
        CHECK(!prepared_draw_gpu((struct poulsback_frame_writer *)r->engine, &s, &draw));
        CHECK(poulsback_frame_draws((struct poulsback_frame_writer *)r->engine) == 1);
    }
    pipe_resource_reference(&buffer, NULL);
    if (retain_uploader)
        return u;
    u_upload_destroy(u);
    return NULL;
}
/* Snapshot and copy callbacks share the canonical buffer owner, including map
 * exclusion and overlapping copies. No submission is needed to observe bytes. */
static void buffer_ranges(struct pipe_context *p, struct poulsback_resource_domain *d)
{
    const struct pipe_resource t = {.target = PIPE_BUFFER,
                                    .format = PIPE_FORMAT_R8_UNORM,
                                    .width0 = 32u << 20,
                                    .height0 = 1,
                                    .depth0 = 1,
                                    .array_size = 1};
    struct pipe_resource *a = p->screen->resource_create(p->screen, &t);
    struct pipe_resource *b = p->screen->resource_create(p->screen, &t);
    uint8_t bytes[64];
    for (unsigned i = 0; i < sizeof(bytes); i++)
        bytes[i] = (uint8_t)(3 * i + 7);
    CHECK(a && b);
    p->buffer_subdata(p, a, 0, 0, sizeof(bytes), bytes);
    const struct pipe_box box = {.x = 5, .width = 17, .height = 1, .depth = 1};
    p->resource_copy_region(p, b, 0, 9, 0, 0, a, 0, &box);
    const void *borrowed = NULL;
    size_t size = 0;
    CHECK(!poulsback_resource_buffer_borrow(b, &borrowed, &size) && size == t.width0);
    CHECK(!memcmp((const uint8_t *)borrowed + 9, bytes + 5, 17));
    p->clear_buffer(p, b, 9, 17, &(uint8_t){0}, 1);
    CHECK(!poulsback_resource_buffer_borrow(b, &borrowed, &size) &&
          !memcmp((const uint8_t *)borrowed + 9, (const uint8_t[17]){0}, 17));
    p->resource_copy_region(p, a, 0, 10, 0, 0, a, 0, &box);
    memmove(bytes + 10, bytes + 5, 17);
    CHECK(!poulsback_resource_buffer_borrow(a, &borrowed, &size) &&
          !memcmp(borrowed, bytes, sizeof(bytes)));
    struct pipe_transfer *transfer = NULL;
    CHECK(p->buffer_map(p, a, 0, PIPE_MAP_READ, &box, &transfer));
    CHECK(poulsback_resource_buffer_borrow(a, &borrowed, &size) == -EBUSY);
    p->buffer_unmap(p, transfer);
    CHECK(!poulsback_resource_domain_error(d));
    p->resource_copy_region(p, b, 0, t.width0 - 1, 0, 0, a, 0, &box);
    CHECK(poulsback_resource_domain_error(d) == -EINVAL);
    d->error = 0; /* the domain keeps its first error; the expected one is not the next case's */
    pipe_resource_reference(&a, NULL);
    pipe_resource_reference(&b, NULL);
}

/* A texture map whose bytes are a buffer's. */
static struct pipe_resource *texture_bytes;
static void *texture_map(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                         unsigned usage, const struct pipe_box *box, struct pipe_transfer **out)
{
    CHECK(r->target == PIPE_TEXTURE_2D && !level && box->width == 4 && box->height == 1);
    const struct pipe_box bytes = {.width = 16, .height = 1, .depth = 1};
    return p->buffer_map(p, texture_bytes, 0, usage, &bytes, out);
}
/* With metrics on a subdata counts as one upload with the unmap it ends with, an unmap of the
 * application's own as one; a context made without them counts nothing. */
static void metered_uploads(struct pipe_screen *screen)
{
    static const uint32_t data[4] = {1, 2, 3, 4};
    const struct pipe_resource t = {.target = PIPE_BUFFER,
                                    .format = PIPE_FORMAT_R8_UNORM,
                                    .width0 = 64,
                                    .height0 = 1,
                                    .depth0 = 1,
                                    .array_size = 1};
    struct pipe_resource texture = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8A8_UNORM};
    const struct pipe_box row = {.width = 4, .height = 1, .depth = 1};
    const int state = poulsback_metrics_state;
    for (unsigned on = 0; on < 2; on++) {
        struct pipe_context p = {.screen = screen};
        struct pipe_transfer *transfer = NULL;
        const void *borrowed = NULL;
        size_t size = 0;
        poulsback_metrics_state = (int)on;
        poulsback_resource_context_init(&p);
        p.texture_map = texture_map;
        struct pipe_resource *r = screen->resource_create(screen, &t);
        CHECK(r);
        memset(elapsed, 0, sizeof(elapsed));
        p.buffer_subdata(&p, r, PIPE_MAP_WRITE, 0, sizeof(data), data);
        CHECK(elapsed[POULSBACK_METRICS_NS_UPLOAD] == on);
        CHECK(!poulsback_resource_buffer_borrow(r, &borrowed, &size) &&
              !memcmp(borrowed, data, sizeof(data)));
        texture_bytes = r;
        p.texture_subdata(&p, &texture, 0, PIPE_MAP_WRITE, &row, data, sizeof(data), sizeof(data));
        CHECK(elapsed[POULSBACK_METRICS_NS_UPLOAD] == 2u * on);
        CHECK(p.buffer_map(&p, r, 0, PIPE_MAP_READ, &row, &transfer));
        p.buffer_unmap(&p, transfer);
        CHECK(p.buffer_map(&p, r, 0, PIPE_MAP_READ, &row, &transfer));
        p.texture_unmap(&p, transfer);
        CHECK(elapsed[POULSBACK_METRICS_NS_UPLOAD] == 4u * on);
        pipe_resource_reference(&r, NULL);
    }
    poulsback_metrics_state = state;
}

/* Another thread's transfer of HELD, open until STAY is false and then for AFTER microseconds. */
struct copy_hold {
    struct pipe_context *context;
    struct pipe_resource *held;
    atomic_bool open, stay;
    useconds_t after;
};
static void *copy_holder(void *data)
{
    struct copy_hold *h = data;
    struct pipe_transfer *t = NULL;
    uint8_t *cpu = map_range(h->context, h->held, PIPE_MAP_WRITE, 512, 4, &t);
    CHECK(cpu && t);
    memset(cpu, 0xee, 4);
    atomic_store(&h->open, true);
    while (atomic_load(&h->stay))
        usleep(1000);
    usleep(h->after);
    h->context->buffer_unmap(h->context, t);
    return NULL;
}
/* A copy while another thread writes other bytes of the source or the destination
 * (glBufferSubData in a shared context) waits for that transfer and is made. One that does not end
 * (a glMapBuffer the application keeps) refuses it after the readers' two seconds, which the wait
 * for the other buffer, open for 1.8 s of them, does not lengthen: a second limit after that wait
 * would end at 3.8 s, and the check allows 3.7 s for a loaded machine. */
static void copy_beside_transfers(struct pipe_context *p, struct poulsback_resource_domain *d)
{
    const struct pipe_resource t = {.target = PIPE_BUFFER,
                                    .format = PIPE_FORMAT_R8_UNORM,
                                    .width0 = BUFFER_BYTES,
                                    .height0 = 1,
                                    .depth0 = 1,
                                    .array_size = 1};
    const struct pipe_box box = {.x = 16, .width = 8, .height = 1, .depth = 1};
    struct pipe_resource *a = p->screen->resource_create(p->screen, &t);
    struct pipe_resource *b = p->screen->resource_create(p->screen, &t);
    CHECK(a && b);
    for (unsigned k = 0; k < 3; k++) { /* the source, the destination; one that stays open */
        struct copy_hold h = {.context = p, .held = k == 1 ? b : a, .stay = k == 2, .after = 20000};
        struct copy_hold first = {.context = p, .held = b, .after = 1800000};
        struct timespec start, end;
        const uint8_t bytes[8] = {1, 2, 3, 4, 5, 6, 7, (uint8_t)k}, before[8] = {0};
        const void *cpu = NULL;
        size_t size = 0;
        pthread_t thread, other;
        p->buffer_subdata(p, a, 0, 16, sizeof(bytes), bytes);
        p->buffer_subdata(p, b, 0, 32, sizeof(before), before);
        CHECK(!poulsback_resource_domain_error(d));
        CHECK(!pthread_create(&thread, NULL, copy_holder, &h));
        while (!atomic_load(&h.open))
            usleep(100);
        if (k == 2) {
            CHECK(!pthread_create(&other, NULL, copy_holder, &first));
            while (!atomic_load(&first.open))
                usleep(100);
        }
        clock_gettime(CLOCK_MONOTONIC, &start);
        p->resource_copy_region(p, b, 0, 32, 0, 0, a, 0, &box);
        clock_gettime(CLOCK_MONOTONIC, &end);
        CHECK((end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000 < 3700);
        if (k == 2)
            CHECK(!pthread_join(other, NULL));
        CHECK(poulsback_resource_domain_error(d) == (k == 2 ? -EBUSY : 0));
        atomic_store(&h.stay, false);
        CHECK(!pthread_join(thread, NULL));
        d->error = 0;
        CHECK(!poulsback_resource_buffer_borrow(b, &cpu, &size) &&
              !memcmp((const uint8_t *)cpu + 32, k == 2 ? before : bytes, sizeof(bytes)));
        CHECK(!poulsback_resource_buffer_borrow(h.held, &cpu, &size) &&
              ((const uint8_t *)cpu)[512] == 0xee);
    }
    pipe_resource_reference(&a, NULL);
    pipe_resource_reference(&b, NULL);
}

/* The vertex fetch beside open transfers (poulsback_resource_buffer_fetch, _fetch_borrow): served
 * beside an unsynchronized write-only map whose box is disjoint from it or whose flushes name its
 * writes, refused when the box meets
 * it by one byte, beside a map that may read, a synchronized one and a whole discard; a flush
 * keeps the transfer's claim on its box, an unmap ends it. Every other reader of a mapped buffer
 * (get, borrow, read, a snapshot, a copy) keeps -EBUSY. */
static void fetch_beside_maps(struct pipe_context *p, struct poulsback_resource_domain *d)
{
    const struct pipe_resource t = {.target = PIPE_BUFFER,
                                    .format = PIPE_FORMAT_R8_UNORM,
                                    .width0 = BUFFER_BYTES,
                                    .height0 = 1,
                                    .depth0 = 1,
                                    .array_size = 1};
    struct pipe_resource *a = p->screen->resource_create(p->screen, &t);
    struct pipe_resource *b = p->screen->resource_create(p->screen, &t);
    CHECK(a && b);
    struct poulsback_resource_gpu g = {0};
    const void *cpu = NULL;
    size_t bytes = 0;
    struct pipe_transfer *tail = NULL, *other = NULL;
    const unsigned part = PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_DISCARD_RANGE;
    CHECK(map_range(p, a, part, 1024, 1024, &tail) && tail);
    CHECK(!poulsback_resource_buffer_fetch(a, 0, 0, 1024, &g) && g.cpu && g.bytes == BUFFER_BYTES);
    CHECK(!poulsback_resource_buffer_fetch(a, 0, 2048, 4096, &g));
    CHECK(!poulsback_resource_buffer_fetch_borrow(a, 0, 1024, &cpu, &bytes) && cpu == g.cpu &&
          bytes == BUFFER_BYTES);
    CHECK(poulsback_resource_buffer_fetch(a, 0, 512, 1025, &g) == -EBUSY);
    CHECK(poulsback_resource_buffer_fetch(a, 0, 2047, 2048, &g) == -EBUSY);
    CHECK(poulsback_resource_buffer_fetch_borrow(a, 1500, 1600, &cpu, &bytes) == -EBUSY);
    /* the other readers */
    CHECK(poulsback_resource_buffer_get(a, 0, &g) == -EBUSY);
    CHECK(poulsback_resource_buffer_read(a, 0, 0, 4, &g) == -EBUSY);
    CHECK(poulsback_resource_buffer_borrow(a, &cpu, &bytes) == -EBUSY);
    p->resource_copy_region(p, b, 0, 0, 0, 0, a, 0,
                            &(struct pipe_box){.width = 16, .height = 1, .depth = 1});
    CHECK(poulsback_resource_domain_error(d) == -EBUSY);
    d->error = 0;
    /* a flush keeps the claim; an unmap ends it */
    p->transfer_flush_region(p, tail, &(struct pipe_box){.width = 16, .height = 1, .depth = 1});
    CHECK(!poulsback_resource_domain_error(d));
    CHECK(poulsback_resource_buffer_fetch(a, 0, 1024, 1040, &g) == -EBUSY);
    p->buffer_unmap(p, tail);
    CHECK(!poulsback_resource_buffer_fetch(a, 0, 0, BUFFER_BYTES, &g));
    CHECK(!poulsback_resource_buffer_get(a, 0, &g));
    /* beside these, no fetch is served, however far from their box */
    static const unsigned refused[] = {
        PIPE_MAP_READ | PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED,
        PIPE_MAP_READ | PIPE_MAP_UNSYNCHRONIZED, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE,
        PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_DISCARD_WHOLE_RESOURCE};
    for (unsigned k = 0; k < ARRAY_SIZE(refused); k++) {
        CHECK(map_range(p, a, refused[k], 2048, 64, &other) && other);
        CHECK(poulsback_resource_buffer_fetch(a, 0, 0, 64, &g) == -EBUSY);
        CHECK(poulsback_resource_buffer_fetch_borrow(a, 0, 64, &cpu, &bytes) == -EBUSY);
        p->buffer_unmap(p, other);
    }
    /* two spared maps: both are checked */
    CHECK(map_range(p, a, part, 1024, 64, &tail) && map_range(p, a, part, 3072, 64, &other));
    CHECK(!poulsback_resource_buffer_fetch(a, 0, 1088, 3072, &g));
    CHECK(poulsback_resource_buffer_fetch(a, 0, 1088, 3073, &g) == -EBUSY);
    p->buffer_unmap(p, tail);
    p->buffer_unmap(p, other);
    /* over a map that names its writes there may be a map that only reads, and only over one that
     * discards nothing */
    const unsigned named = PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_FLUSH_EXPLICIT;
    CHECK(map_range(p, a, named, 0, BUFFER_BYTES, &tail) && tail);
    CHECK(!poulsback_resource_buffer_fetch(a, 0, 0, 64, &g));
    CHECK(map_range(p, a, PIPE_MAP_READ, 0, 64, &other) && other);
    p->buffer_unmap(p, other);
    CHECK(!map_range(p, a, named, 0, 64, &other) && poulsback_resource_domain_error(d) == -EBUSY);
    d->error = 0;
    p->buffer_unmap(p, tail);
    static const unsigned discards[] = {PIPE_MAP_DISCARD_RANGE, PIPE_MAP_DISCARD_WHOLE_RESOURCE};
    for (unsigned k = 0; k < ARRAY_SIZE(discards); k++) {
        CHECK(map_range(p, a, named | discards[k], 0, 64, &tail) && tail);
        CHECK(poulsback_resource_buffer_fetch(a, 0, 0, 64, &g) == -EBUSY);
        CHECK(!map_range(p, a, PIPE_MAP_READ, 0, 64, &other) &&
              poulsback_resource_domain_error(d) == -EBUSY);
        d->error = 0;
        p->buffer_unmap(p, tail);
    }
    CHECK(!poulsback_resource_domain_error(d) && open_transfers(d) == 0);
    pipe_resource_reference(&a, NULL);
    pipe_resource_reference(&b, NULL);
}

/* A copy of another kind appears on an image while a request waits for the job that writes it. Any
 * request then asks anew and is refused; it never takes the other kind's storage. KIND_AT is the
 * wait that ends with it. No pair of public calls makes these two kinds on one image today, so the
 * wait's end sets the state. */
static struct poulsback_resource *kind_race;
static unsigned kind_waits, kind_at;
static bool kind_finish(struct pipe_screen *screen, struct pipe_context *ctx,
                        struct pipe_fence_handle *fence, uint64_t timeout)
{
    struct poulsback_resource *r = kind_race;
    CHECK(screen && !ctx && fence && timeout == OS_TIMEOUT_INFINITE && r);
    model_status = 1;
    if (++kind_waits < kind_at)
        return true;
    storage_running = false;
    r->image->gpu_refs = 0;
    r->has_shadow = true;
    r->shadow_apron = r->external; /* the other of the two */
    r->shadow_copy = !r->external;
    return true;
}
static void shadow_kind_race(struct pipe_screen *screen, struct poulsback_resource_domain *d,
                             bool copy, unsigned at)
{
    struct poulsback_ws_image image = {.ws = d->ws, .refs = 1, .gpu_refs = 1}, other = image;
    struct poulsback_ws_image *out = NULL;
    struct sgx535_texture_layout layout;
    struct poulsback_resource *r = resource_alloc();
    uint64_t gen = 0;
    CHECK(r);
    image.storage.handle = 1;
    r->base = (struct pipe_resource){.target = PIPE_TEXTURE_2D,
                                     .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                     .width0 = 60,
                                     .height0 = 40,
                                     .depth0 = 1,
                                     .array_size = 1,
                                     .bind = PIPE_BIND_SAMPLER_VIEW,
                                     .screen = screen};
    r->format = r->base.format;
    r->info.width = 60, r->info.height = 40, r->info.stride = copy ? 512 : 256;
    r->storage_bytes = 512u * 40u;
    r->external = r->shadow_disqualified = copy;
    r->image = &image, r->shadow_image = &other;
    r->next = d->resources, d->resources = r;
    kind_race = r, kind_waits = 0, kind_at = at;
    storage_running = true;
    screen->fence_finish = kind_finish;
    CHECK((copy ? poulsback_resource_copy_acquire(&r->base, 0, &layout, &gen, &out)
                : poulsback_resource_apron_acquire(&r->base, &layout, &gen, &out)) == -EOPNOTSUPP);
    CHECK(kind_waits == at && !out && other.refs == 1 && r->shadow_image == &other);
    screen->fence_finish = NULL;
    kind_race = NULL;
    d->resources = r->next;
    FREE_CL(r);
}

/* the fixture's engine is a bare frame writer: it has no slots to wait for */
int __wrap_poulsback_engine_idle(struct poulsback_engine *e);
int __wrap_poulsback_engine_idle(struct poulsback_engine *e)
{
    (void)e;
    return 0;
}

int main(int argc, char **argv)
{
    bool destroy_order = argc == 2 && !strcmp(argv[1], "destroy");
    bool failed_fence = argc == 2 && !strcmp(argv[1], "failed-fence");
    bool stream = argc == 2 && !strcmp(argv[1], "stream");
    bool contexts = argc == 2 && !strcmp(argv[1], "contexts");
    const uint64_t bytes_kept = 32u << 20;
    CHECK(argc == 1 || destroy_order || failed_fence || stream || contexts);
    struct poulsback_slab_ops slab_ops;
    const struct poulsback_frame_bo_ops frame_ops = {NULL, frame_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *writer;
    struct poulsback_frame_bo pds, vertices;
    struct poulsback_ws *owned_ws = calloc(1, sizeof(*owned_ws));
    CHECK(owned_ws);
    struct poulsback_ws_render *owned_r = calloc(1, sizeof(*owned_r));
    CHECK(owned_r);
    owned_r->ws = owned_ws;
    struct pipe_screen screen = {0};
    /* static: what a HOLD keeps to the end of the process stays in sight of a leak checker */
    static struct poulsback_resource_domain *owned_d;
    owned_d = calloc(1, sizeof(*owned_d));
    CHECK(owned_d);
    owned_d->screen = &screen;
    owned_d->ws = owned_ws;
    struct pipe_context ctx = {.screen = &screen};
    /* ERRORCHECK: a call that takes ws->lock while the fixture holds it fails
     * the fixture's unlock (the per-draw winsys calls' check below) */
    pthread_mutexattr_t errorcheck;
    CHECK(!pthread_mutexattr_init(&errorcheck) &&
          !pthread_mutexattr_settype(&errorcheck, PTHREAD_MUTEX_ERRORCHECK));
    CHECK(!pthread_mutex_init(&owned_ws->lock, &errorcheck) &&
          !pthread_mutex_init(&owned_d->lock, NULL) && !unmapped_init(&owned_d->unmapped));
    owned_ws->fd = open("/dev/zero", O_RDWR | O_CLOEXEC);
    CHECK(owned_ws->fd >= 0);
    owned_ws->renders = owned_r;
    poulsback_ws_buffer_ops(owned_ws, &slab_ops);
    screen.winsys_priv = owned_d;
    screen.resource_create = create_resource;
    screen.resource_destroy = destroy_resource;
    poulsback_resource_context_init(&ctx);
    CHECK(!poulsback_slab_create(&slab_ops, &owned_d->slab));
    fake_reset();
    CHECK(!poulsback_frame_writer_create(&frame_ops, SGX_USE_SGX535, &writer));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &vertices));
    begin_slot(writer, &pds, &vertices);
    owned_r->engine = (struct poulsback_engine *)writer;

    if (contexts) {
        /* Another context's open frame holds only the storage it reads: B's
         * open frame pins X; Y, read only by A's dropped frame,
         * takes a synchronised write map in place, with no flush or wait. */
        const struct pipe_resource t = {.target = PIPE_BUFFER,
                                        .format = PIPE_FORMAT_R8_UNORM,
                                        .width0 = 32u << 20,
                                        .height0 = 1,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_VERTEX_BUFFER};
        const struct pipe_box box = {.width = 16, .height = 1, .depth = 1};
        struct poulsback_ws_render *b = calloc(1, sizeof(*b));
        struct pipe_resource *x = screen.resource_create(&screen, &t);
        struct pipe_resource *y = screen.resource_create(&screen, &t);
        struct poulsback_resource_gpu pinned, dropped;
        struct pipe_transfer *transfer = NULL;
        CHECK(b && x && y);
        b->ws = owned_ws;
        b->next = owned_ws->renders;
        owned_ws->renders = b;
        CHECK(!poulsback_resource_buffer_gpu(x, poulsback_ws_render_frame_sequence(b), &pinned));
        CHECK(!poulsback_resource_buffer_gpu(y, poulsback_ws_render_frame_sequence(owned_r),
                                             &dropped));
        poulsback_ws_render_discard(owned_r);
        void *map = ctx.buffer_map(&ctx, y, 0, PIPE_MAP_WRITE, &box, &transfer);
        CHECK(map == dropped.cpu && transfer);
        ctx.buffer_unmap(&ctx, transfer);
        {
            /* Valid-range tracking: a write of bytes a busy buffer never
             * held goes in place; the same bytes again, now written, are renamed. X and Y
             * live beside it: 64 MiB of live buffers refuse no further one. */
            const struct pipe_resource zt = {.target = PIPE_BUFFER,
                                             .format = PIPE_FORMAT_R8_UNORM,
                                             .width0 = 4096,
                                             .height0 = 1,
                                             .depth0 = 1,
                                             .array_size = 1,
                                             .bind = PIPE_BIND_VERTEX_BUFFER};
            struct pipe_resource *z = screen.resource_create(&screen, &zt);
            struct poulsback_resource_gpu zpin;
            struct pipe_transfer *zx = NULL;
            CHECK(z &&
                  !poulsback_resource_buffer_gpu(z, poulsback_ws_render_frame_sequence(b), &zpin));
            CHECK(!pthread_mutex_lock(&owned_d->lock));
            CHECK(storage_busy(owned_d, (struct poulsback_resource *)z));
            CHECK(!pthread_mutex_unlock(&owned_d->lock));
            map = ctx.buffer_map(&ctx, z, 0, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, &box, &zx);
            CHECK(map == zpin.cpu && zx);
            ctx.buffer_unmap(&ctx, zx);
            map = ctx.buffer_map(&ctx, z, 0, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, &box, &zx);
            CHECK(map && map != zpin.cpu && zx);
            ctx.buffer_unmap(&ctx, zx);
            pipe_resource_reference(&z, NULL);
        }
        CHECK(!pthread_mutex_lock(&owned_d->lock));
        buffers_completed(owned_d);
        CHECK(storage_busy(owned_d, (struct poulsback_resource *)x) &&
              !storage_busy(owned_d, (struct poulsback_resource *)y));
        b->open_sequence = 0; /* B's frame is dropped: X is idle at the next report */
        buffers_completed(owned_d);
        CHECK(!storage_busy(owned_d, (struct poulsback_resource *)x));
        CHECK(!pthread_mutex_unlock(&owned_d->lock));
        /* Frames that only draw (static buffers, nothing else reports) keep
         * one pinned frame each at most: a new frame's first pin settles. */
        for (unsigned frame = 0; frame < 64; frame++) {
            CHECK(
                !poulsback_resource_buffer_gpu(x, poulsback_ws_render_frame_sequence(b), &pinned));
            b->open_sequence = 0;
        }
        CHECK(!pthread_mutex_lock(&owned_d->lock));
        unsigned frames = 0;
        for (struct pinned_frame *f = owned_d->pinned; f; f = f->next)
            frames++;
        CHECK(frames == 1 && storage_busy(owned_d, (struct poulsback_resource *)x));
        buffers_completed(owned_d);
        CHECK(!owned_d->pinned && !storage_busy(owned_d, (struct poulsback_resource *)x));
        CHECK(!pthread_mutex_unlock(&owned_d->lock));
        pipe_resource_reference(&x, NULL);
        pipe_resource_reference(&y, NULL);
        owned_ws->renders = b->next;
        free(b);
        /* X's and Y's BOs are gone; the slab Z emptied is the one the screen keeps */
        CHECK(large_live == 1 && large_frees == 2);
        printf("PASS: another context's open frame holds only its own storage (%u checks)\n",
               checks);
        return 0;
    }
    if (stream) {
        /* The uploader only creates and maps UNSYNCHRONIZED, so nothing else
         * reports completion: a buffer whose job is done must not outlive the
         * next creation, or a stream ends at the BO budget (320 MiB is 10 of these). */
        for (unsigned i = 0; i < 16; i++) {
            raw_upload(&ctx, owned_r, false, false);
            CHECK(large_live == 1 && large_frees == i);
            poulsback_ws_render_discard(owned_r);
        }
        printf("PASS: a stream's completed uploads return at the next creation (%u checks)\n",
               checks);
        return 0;
    }
    raw_upload(&ctx, owned_r, false, false);
    CHECK(large_live == 1 && large_frees == 0 && !owned_d->resources);
    /* the open frame is no submitted job: it pins its storage instead */
    CHECK(poulsback_ws_completed(owned_ws) == 1);
    buffers_completed(owned_d);
    CHECK(large_live == 1 && poulsback_slab_destroy(owned_d->slab) == -EBUSY);
    poulsback_ws_render_discard(owned_r);
    CHECK(poulsback_ws_completed(owned_ws) == 1 && !owned_r->open_sequence);
    buffers_completed(owned_d);
    CHECK(!large_live && large_frees == 1);

    /* An older real WS job still fences both its storage and a later canceled
     * reservation. The eventfd models only a fence's readable transition. */
    struct render_job *job = calloc(1, sizeof(*job));
    CHECK(job);
    job->sequence = ++owned_ws->sequence;
    model_fence = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(model_fence >= 0);
    CHECK(!poulsback_fence_prepare_native(&job->fence));
    CHECK(!poulsback_fence_bind_native(job->fence, model_fence));
    struct pipe_fence_handle *held_completion = job->fence;
    owned_r->jobs = job;
    raw_upload(&ctx, owned_r, true, false);
    CHECK(owned_r->open_sequence == 3 && large_live == 1);
    poulsback_ws_render_discard(owned_r);
    CHECK(!owned_r->open_sequence && poulsback_ws_completed(owned_ws) == 1);
    CHECK(!poulsback_frame_draws(writer));
    buffers_completed(owned_d);
    CHECK(large_live == 1 && large_frees == 1);
    CHECK(poulsback_resource_domain_destroy(owned_d) == -EBUSY && owned_d->slab);
    model_query_error = EINTR;
    CHECK(poulsback_ws_completed(owned_ws) == 1 && !owned_r->held && owned_r->jobs == job);
    model_query_error = 0;
    uint64_t signal = 1;
    CHECK(write(model_fence, &signal, sizeof(signal)) == sizeof(signal));
    model_status = failed_fence ? -EIO : 1;
    /* A metrics reading queries no fence: the signalled job stays unreaped and
     * its storage kept, whatever the fence would say. */
    struct poulsback_slab_stats counts;
    CHECK(poulsback_resource_buffer_counts(&screen, &counts));
    CHECK(counts.completed == 1 && !job->retired && owned_r->jobs == job && !owned_r->held);
    CHECK(counts.kept_entries == 1 && counts.kept_bytes == bytes_kept && !counts.reclaim_bytes);
    CHECK(counts.rolls == 2 && counts.upload_bytes == 2u * bytes_kept && large_live == 1);
    buffers_completed(owned_d);
    if (failed_fence) {
        CHECK(owned_r->held && owned_r->error == -EIO && owned_r->jobs == job && !job->retired);
        CHECK(job->fence == held_completion && fcntl(model_fence, F_GETFD) >= 0 &&
              poulsback_ws_completed(owned_ws) == 1);
        CHECK(large_live == 1 && large_frees == 1);
        CHECK(poulsback_ws_render_destroy(owned_r) == -EIO && owned_r->engine == (void *)writer);
        CHECK(poulsback_slab_destroy(owned_d->slab) == -EBUSY);
        CHECK(poulsback_resource_domain_destroy(owned_d) == -EBUSY && owned_d->slab);
        printf(
            "PASS: readable negative fence keeps actual32MiB slab/job/engine in HOLD (%u checks)\n",
            checks);
        return 0;
    }
    CHECK(!owned_r->jobs && !large_live && large_frees == 2 &&
          poulsback_ws_completed(owned_ws) == 3);

    struct u_upload_mgr *retained = raw_upload(&ctx, owned_r, true, destroy_order);
    CHECK(owned_r->open_sequence == 4 && large_live == 1);
    if (destroy_order) {
        /* The real context destroy removes its render before releasing the
         * uploader. This kept storage was freed earlier under its reservation. */
        CHECK(owned_d->resources && !owned_d->resources->next);
        CHECK(!poulsback_ws_render_destroy(owned_r));
        u_upload_destroy(retained);
        CHECK(!owned_d->resources);
        CHECK(!owned_ws->renders && poulsback_ws_completed(owned_ws) == 4);
        CHECK(!poulsback_resource_domain_destroy(owned_d));
        CHECK(!large_live && large_frees == 3);
        fake_reset();
        printf("PASS: known-unsubmitted render/context destroy releases32MiB (%u checks)\n",
               checks);
        return 0;
    }
    CHECK(render_hold(owned_r, -EIO) == -EIO);
    poulsback_ws_render_discard(owned_r);
    buffers_completed(owned_d);
    CHECK(owned_r->held && owned_r->open_sequence == 4 && poulsback_ws_completed(owned_ws) == 4);
    CHECK(poulsback_frame_draws(writer) == 1);
    CHECK(large_live == 1 && large_frees == 2 && poulsback_slab_destroy(owned_d->slab) == -EBUSY);
    CHECK(poulsback_resource_domain_destroy(owned_d) == -EBUSY && owned_d->slab);
    /* The per-draw winsys calls take no screen-wide lock: a
     * slot wait under it would stall every other context's draws. */
    CHECK(!pthread_mutex_lock(&owned_ws->lock));
    CHECK(poulsback_ws_render_draws(owned_r) == poulsback_frame_draws(writer));
    CHECK(!pthread_mutex_unlock(&owned_ws->lock));
    /* Buffers above 16 MiB (up to POULSBACK_BUFFER_MAX_BYTES) copy and clear
     * like any other. */
    {
        const struct pipe_resource t = {.target = PIPE_BUFFER,
                                        .format = PIPE_FORMAT_R8_UNORM,
                                        .width0 = 32u << 20,
                                        .height0 = 1,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_VERTEX_BUFFER};
        const unsigned live = large_live, frees = large_frees;
        const uint32_t pattern = 0x5a5a1234u;
        const struct pipe_box box = {.x = 20 << 20, .width = 8, .height = 1, .depth = 1};
        struct pipe_resource *a = screen.resource_create(&screen, &t);
        struct pipe_resource *b = screen.resource_create(&screen, &t);
        const void *cpu = NULL;
        size_t size = 0;
        CHECK(a && b && large_live == live + 2);
        /* The screen keeps no buffer total of its own: beside 64 MiB of live buffers a
         * third is the kernel budget's to admit. Its refusal is the only one: one attempt
         * without a wait, one after the reap that waits, then no buffer and nothing lost. */
        {
            struct pipe_resource *c = screen.resource_create(&screen, &t);
            CHECK(c && large_live == live + 3);
            no_space = true;
            CHECK(!screen.resource_create(&screen, &t));
            no_space = false;
            CHECK(nowait_refusals == 1 && waited_refusals == 1 && large_live == live + 3);
            CHECK(poulsback_resource_domain_error(owned_d) == -ENOSPC);
            owned_d->error = 0; /* the expected refusal is not the next case's */
            pipe_resource_reference(&c, NULL);
            CHECK(large_live == live + 2 && large_frees == frees + 1);
        }
        ctx.clear_buffer(&ctx, a, 20u << 20, 8, &pattern, 4);
        ctx.resource_copy_region(&ctx, b, 0, 30u << 20, 0, 0, a, 0, &box);
        CHECK(!poulsback_resource_buffer_borrow(b, &cpu, &size) && size == (32u << 20));
        CHECK(!memcmp((const uint8_t *)cpu + (30u << 20), &pattern, 4) &&
              !memcmp((const uint8_t *)cpu + (30u << 20) + 4, &pattern, 4));
        pipe_resource_reference(&a, NULL);
        pipe_resource_reference(&b, NULL);
        CHECK(large_live == live && large_frees == frees + 3);
    }
    buffer_ranges(&ctx, owned_d);
    fetch_beside_maps(&ctx, owned_d);
    copy_beside_transfers(&ctx, owned_d);
    two_transfers(&ctx, &screen, owned_d, owned_ws);
    orphaned(&ctx, owned_d, owned_ws);
    metered_uploads(&screen);
    shadow_kind_race(&screen, owned_d, false, 1);
    shadow_kind_race(&screen, owned_d, true, 1);
    shadow_kind_race(&screen, owned_d, true, 2); /* the copy waits a second time */
    /* The held fake allocation intentionally survives until this HOST process
     * exits. No product cancel/release operation follows an unknown outcome. */
    printf(
        "PASS: actual32MiB uploader/resource/slab; rejected frame cancellation; "
        "pending job and HOLD retained; 32 MiB buffer copy and clear; two transfers of a buffer; "
        "buffers invalidated idle, busy, mapped and without memory; "
        "another kind of copy made during a wait "
        "(%u checks)\n",
        checks);
    return 0;
}
