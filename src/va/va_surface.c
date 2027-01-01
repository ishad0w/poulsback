// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_va.h"
#include <drm_fourcc.h>
#include <emmintrin.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va_version.h>

static struct pb_va_driver *drv_of(VADriverContextP ctx)
{
    return ctx ? (struct pb_va_driver *)ctx->pDriverData : NULL;
}

struct pb_va_surface *pb_va_lookup_surface(struct pb_va_driver *drv, VASurfaceID id)
{
    return (struct pb_va_surface *)PB_VA_LOOKUP(drv, surfaces, PB_VA_ID_TAG_SURFACE, id);
}

struct pb_va_surface *pb_va_lookup_ref(struct pb_va_driver *drv, const struct pb_va_surface *target,
                                       VASurfaceID id, uint32_t min_height)
{
    struct pb_va_surface *s = pb_va_lookup_surface(drv, id);
    return s && s->stride == target->stride && s->aligned_height >= min_height ? s : NULL;
}

int pb_va_shared_view(struct pb_va_driver *drv, struct pb_va_shared_bo *sb)
{
    return sb->view.handle ? 0
                           : drv->ops.bo_view_2d(drv->ops.user, drv->drm_fd, sb->bo.handle,
                                                 sb->bo.size, &sb->view);
}

struct pb_va_buffer *pb_va_lookup_buffer(struct pb_va_driver *drv, VABufferID id)
{
    return (struct pb_va_buffer *)PB_VA_LOOKUP(drv, buffers, PB_VA_ID_TAG_BUFFER, id);
}

static struct pb_va_image *lookup_image(struct pb_va_driver *drv, VAImageID id)
{
    return (struct pb_va_image *)PB_VA_LOOKUP(drv, images, PB_VA_ID_TAG_IMAGE, id);
}

void pb_va_destroy_surface_slot(struct pb_va_driver *drv, struct pb_va_surface *s)
{
    if (!s->hdr.in_use)
        return;
    pb_va_overlay_forget(drv, s);
    if (s->syncobj)
        drv->ops.syncobj_destroy(drv->ops.user, drv->drm_fd, s->syncobj);
    for (uint32_t i = 0; i < s->part_cap; ++i)
        if (s->part_syncobjs[i])
            drv->ops.syncobj_destroy(drv->ops.user, drv->drm_fd, s->part_syncobjs[i]);
    free(s->part_syncobjs);
    pb_va_bo_free(drv, &s->colocated_view);
    pb_va_bo_free(drv, &s->colocated_bo);
    pb_va_shared_bo_put(drv, &s->shared_bo);
    memset(s, 0, sizeof(*s));
}

/* At least NEED bytes for an image or a snapshot, contents undefined: the driver's spare when it is
 * big enough. Players take and drop such memory per frame, and on 32-bit glibc each allocation this
 * large is an mmap of fresh pages, which the first writes fault in. */
static uint8_t *take_cpu(struct pb_va_driver *drv, uint32_t need, uint32_t *capacity)
{
    uint8_t *mem;
    if (drv->spare_cpu && drv->spare_cpu_bytes >= need) {
        mem = drv->spare_cpu;
        *capacity = drv->spare_cpu_bytes;
        drv->spare_cpu = NULL;
        drv->spare_cpu_bytes = 0;
        return mem;
    }
    mem = (uint8_t *)malloc(need);
    *capacity = mem ? need : 0u;
    return mem;
}

/* Keeps the larger of MEM and the spare for the next take_cpu; frees the other. */
static void park_cpu(struct pb_va_driver *drv, uint8_t *mem, uint32_t capacity)
{
    if (mem && capacity > drv->spare_cpu_bytes) {
        free(drv->spare_cpu);
        drv->spare_cpu = mem;
        drv->spare_cpu_bytes = capacity;
    } else {
        free(mem);
    }
}

/* A refusal of a staged read that leaves staging on. */
static bool read_2d_passes(int rc)
{
    return rc == -ENOSPC || rc == -ENOMEM || rc == -EINTR || rc == -EAGAIN;
}

/* Why staged reads start on: docs/internals/video/va-driver.md#reading-decoded-surfaces. */
bool pb_va_read_2d_default(const char *env)
{
    if (env && !strcmp(env, "cpu"))
        return false;
    return true;
}

void pb_va_stage_free(struct pb_va_driver *drv, struct pb_va_stage *st)
{
    pb_va_bo_free(drv, &st->bo);
    if (st->syncobj)
        drv->ops.syncobj_destroy(drv->ops.user, drv->drm_fd, st->syncobj);
    memset(st, 0, sizeof(*st));
}

static bool take_stage(struct pb_va_driver *drv, uint32_t need, struct pb_va_stage *st)
{
    if (drv->spare_stage.bo.handle && drv->spare_stage.bo.size >= need) {
        *st = drv->spare_stage;
        memset(&drv->spare_stage, 0, sizeof(drv->spare_stage));
        return true;
    }
    memset(st, 0, sizeof(*st));
    if (!drv->ops.bo_alloc_stage(drv->ops.user, drv->drm_fd, need, &st->bo) || !st->bo.cpu ||
        !drv->ops.syncobj_create(drv->ops.user, drv->drm_fd, &st->syncobj)) {
        pb_va_stage_free(drv, st);
        return false;
    }
    return true;
}

/* Keeps the larger of ST and the spare stage; frees the other, and a failed ST. */
static void park_stage(struct pb_va_driver *drv, struct pb_va_stage *st)
{
    if (!st->bo.handle)
        return;
    if (st->failed) {
        pb_va_stage_free(drv, st);
    } else if (st->bo.size > drv->spare_stage.bo.size) {
        pb_va_stage_free(drv, &drv->spare_stage);
        drv->spare_stage = *st;
        memset(st, 0, sizeof(*st));
    } else {
        pb_va_stage_free(drv, st);
    }
}

void pb_va_destroy_buffer_slot(struct pb_va_driver *drv, struct pb_va_buffer *b)
{
    if (!b->hdr.in_use)
        return;
    if (b->export_refs)
        close(b->export_fd);
    if (b->is_gpu_bo) {
        park_cpu(drv, b->snapshot, b->snapshot_bytes);
        park_stage(drv, &b->stage);
        if (b->shared_bo)
            pb_va_shared_bo_put(drv, &b->shared_bo);
        else if (b->bo.handle)
            drv->ops.bo_free(drv->ops.user, drv->drm_fd, &b->bo);
    } else if (b->cpu_spare) {
        park_cpu(drv, b->cpu_data, b->cpu_capacity);
    } else {
        free(b->cpu_data);
    }
    memset(b, 0, sizeof(*b));
}

void pb_va_destroy_image_slot(struct pb_va_driver *drv, struct pb_va_image *im)
{
    struct pb_va_buffer *b;
    if (!im->hdr.in_use)
        return;
    b = pb_va_lookup_buffer(drv, im->buf_id);
    if (b && b->cpu_readers) { /* a read into it runs: it goes when the read ends */
        if (!b->destroy_pending) {
            b->destroy_pending = true;
            ++drv->pending_buffers;
        }
    } else if (b) {
        pb_va_destroy_buffer_slot(drv, b);
    }
    memset(im, 0, sizeof(*im));
}

struct surface_attr_spec {
    VASurfaceAttribType type;
    uint32_t flags;
    int value;
};

static const struct surface_attr_spec surface_attr_specs[6] = {
    {VASurfaceAttribPixelFormat, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
     (int)VA_FOURCC_NV12},
    /* GETTABLE only: SETTABLE would say that vaCreateSurfaces imports these (va.h), which it
     * refuses. GStreamer takes its DMABuf caps from the DRM_PRIME_2 bit, not from the flags. */
    {VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_GETTABLE,
     (int)(VA_SURFACE_ATTRIB_MEM_TYPE_VA | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)},
    {VASurfaceAttribMinWidth, VA_SURFACE_ATTRIB_GETTABLE, (int)PB_VA_MIN_WIDTH},
    {VASurfaceAttribMaxWidth, VA_SURFACE_ATTRIB_GETTABLE, (int)PB_VA_MAX_WIDTH},
    {VASurfaceAttribMinHeight, VA_SURFACE_ATTRIB_GETTABLE, (int)PB_VA_MIN_HEIGHT},
    {VASurfaceAttribMaxHeight, VA_SURFACE_ATTRIB_GETTABLE, (int)PB_VA_MAX_HEIGHT},
};

static VAStatus pb_query_surface_attrs(VADriverContextP dpy, VAConfigID config,
                                       VASurfaceAttrib *attrib_list, unsigned int *num_attribs)
{
    struct pb_va_driver *drv = drv_of(dpy);
    const struct pb_va_config *cfg;
    uint32_t min_width = PB_VA_MIN_WIDTH;
    unsigned int i;
    if (!drv || !num_attribs)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!attrib_list) {
        *num_attribs = 6u;
        return VA_STATUS_SUCCESS;
    }
    if (*num_attribs < 6u) {
        *num_attribs = 6u;
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    /* The configs differ in the smallest width alone: a player that reads it decodes a narrower
     * H.264 film in software. */
    pthread_mutex_lock(&drv->lock);
    cfg = (const struct pb_va_config *)PB_VA_LOOKUP(drv, configs, PB_VA_ID_TAG_CONFIG, config);
    if (cfg)
        min_width = pb_va_min_width(cfg->profile);
    pthread_mutex_unlock(&drv->lock);
    for (i = 0; i < 6u; ++i) {
        memset(&attrib_list[i], 0, sizeof(attrib_list[i]));
        attrib_list[i].type = surface_attr_specs[i].type;
        attrib_list[i].flags = surface_attr_specs[i].flags;
        attrib_list[i].value.type = VAGenericValueTypeInteger;
        attrib_list[i].value.value.i = surface_attr_specs[i].type == VASurfaceAttribMinWidth
                                           ? (int)min_width
                                           : surface_attr_specs[i].value;
    }
    *num_attribs = 6u;
    return VA_STATUS_SUCCESS;
}

/* The NV12 layout of a WIDTH x HEIGHT surface; 0: no stride fits. The chroma plane follows
 * 32-aligned rows, so an interlaced or MBAFF frame always fits (720 rows take 736). vaCreateImage
 * must use the same layout: GStreamer's va allocator takes its buffer metas from it and maps the
 * data through vaDeriveImage. */
static uint32_t nv12_layout(const struct pb_va_driver *drv, uint32_t width, uint32_t height,
                            uint8_t *stride_mode, uint32_t *chroma_offset)
{
    const uint32_t stride =
        pb_va_pick_stride((width + 15u) & ~15u, drv->info.stride_mask, stride_mode);
    *chroma_offset = stride * ((height + 31u) & ~31u);
    return stride;
}

/* The 3D core samples a surface, so without a 2D core it lies among the images. With one it is of
 * the general class, where MSVDX may write, and the 2D core gets a view. */
static struct pb_va_shared_bo *surface_bo_alloc(struct pb_va_driver *drv, uint32_t bytes)
{
    const struct pb_va_ops *ops = &drv->ops;
    struct pb_va_shared_bo *sb = (struct pb_va_shared_bo *)calloc(1u, sizeof(*sb));
    if (!sb)
        return NULL;
    if (!(drv->info.no_2d_core ? ops->bo_alloc_image(ops->user, drv->drm_fd, bytes, &sb->bo)
                               : ops->bo_alloc(ops->user, drv->drm_fd, bytes, true, &sb->bo))) {
        free(sb);
        return NULL;
    }
    sb->refs = 1u;
    return sb;
}

static VAStatus surface_orphan_bo_locked(struct pb_va_driver *drv, struct pb_va_surface *s)
{
    struct pb_va_shared_bo *sb = surface_bo_alloc(drv, s->bo.size);
    struct pb_va_shared_bo *old_sb;
    if (!sb)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    pb_va_overlay_detach_pixmap(drv, s);
    old_sb = s->shared_bo;
    s->shared_bo = sb;
    s->bo = sb->bo;
    pb_va_shared_bo_put(drv, &old_sb);
    drv->overlay.counters.orphans++;
    return VA_STATUS_SUCCESS;
}

static VAStatus pb_create_surfaces2(VADriverContextP ctx, unsigned int format, unsigned int width,
                                    unsigned int height, VASurfaceID *surfaces,
                                    unsigned int num_surfaces, VASurfaceAttrib *attrib_list,
                                    unsigned int num_attribs)
{
    struct pb_va_driver *drv = drv_of(ctx);
    uint32_t aligned_w, aligned_h, stride, chroma_off, total_bytes, i;
    uint8_t stride_mode = 0;
    VAStatus st = VA_STATUS_SUCCESS;
    if (!drv || !surfaces || !num_surfaces || (num_attribs > 0u && !attrib_list))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&drv->lock);
    if (format != VA_RT_FORMAT_YUV420) {
        ++drv->counters.refused_format;
        st = VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        goto out;
    }
    for (i = 0; i < num_attribs; ++i) {
        switch (attrib_list[i].type) {
        case VASurfaceAttribPixelFormat:
            if ((uint32_t)attrib_list[i].value.value.i != VA_FOURCC_NV12) {
                ++drv->counters.refused_format;
                st = VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
                goto out;
            }
            break;
        case VASurfaceAttribMemoryType: {
            uint32_t mt = (uint32_t)attrib_list[i].value.value.i;
            if (mt != VA_SURFACE_ATTRIB_MEM_TYPE_VA &&
                mt != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
                ++drv->counters.refused_op;
                st = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
                goto out;
            }
            break;
        }
        case VASurfaceAttribUsageHint:
            break;
        case VASurfaceAttribExternalBufferDescriptor: /* an import, as a memory type would be */
            ++drv->counters.refused_op;
            st = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
            goto out;
        default:
            ++drv->counters.refused_op;
            st = VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
            goto out;
        }
    }
    if (width < PB_VA_MIN_WIDTH || width > PB_VA_MAX_WIDTH || height < PB_VA_MIN_HEIGHT ||
        height > PB_VA_MAX_HEIGHT) {
        ++drv->counters.refused_dims;
        st = VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
        goto out;
    }
    aligned_w = (width + 15u) & ~15u;
    aligned_h = (height + 31u) & ~31u;
    stride = nv12_layout(drv, width, height, &stride_mode, &chroma_off);
    if (!stride) {
        ++drv->counters.refused_dims;
        st = VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
        goto out;
    }
    total_bytes = (chroma_off * 3u) / 2u;

    for (i = 0; i < num_surfaces; ++i) {
        struct pb_va_surface *s =
            (struct pb_va_surface *)PB_VA_ALLOC(drv, surfaces, PB_VA_ID_TAG_SURFACE, &surfaces[i]);
        if (!s)
            goto unwind;
        s->width = width;
        s->height = height;
        s->aligned_width = aligned_w;
        s->aligned_height = aligned_h;
        s->stride = stride;
        s->stride_mode = stride_mode;
        s->chroma_offset = chroma_off;
        s->shared_bo = surface_bo_alloc(drv, total_bytes);
        if (!s->shared_bo || !drv->ops.syncobj_create(drv->ops.user, drv->drm_fd, &s->syncobj)) {
            pb_va_destroy_surface_slot(drv, s);
            goto unwind;
        }
        s->bo = s->shared_bo->bo;
    }
out:
    pthread_mutex_unlock(&drv->lock);
    return st;

unwind:
    for (unsigned int j = i; j < num_surfaces; ++j)
        surfaces[j] = VA_INVALID_SURFACE;
    while (i > 0u) {
        struct pb_va_surface *s = pb_va_lookup_surface(drv, surfaces[--i]);
        if (s)
            pb_va_destroy_surface_slot(drv, s);
        surfaces[i] = VA_INVALID_SURFACE;
    }
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus pb_create_surfaces(VADriverContextP ctx, int width, int height, int format,
                                   int num_surfaces, VASurfaceID *surfaces)
{
    if (width < 0 || height < 0 || format < 0 || num_surfaces <= 0)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    return pb_create_surfaces2(ctx, (unsigned int)format, (unsigned int)width, (unsigned int)height,
                               surfaces, (unsigned int)num_surfaces, NULL, 0u);
}

/* With PENDING the surface's job may still read its slots' buffers: the slots let go of them, the
 * kernel keeps them alive until the job ends, and the next picture there allocates its own. */
static void clear_surface_ring_refs(struct pb_va_driver *drv, VASurfaceID id, bool pending)
{
    uint32_t ci, ri;
    for (ci = 0; ci < PB_VA_MAX_CONTEXTS; ++ci) {
        struct pb_va_context *c = &drv->contexts[ci];
        if (!c->hdr.in_use)
            continue;
        for (ri = 0; ri < PB_VA_CMDBUF_RING_LEN; ++ri) {
            if (c->cmd_ring_surface[ri] != id)
                continue;
            c->cmd_ring_surface[ri] = VA_INVALID_SURFACE;
            if (pending) {
                pb_va_bo_free(drv, &c->bs_ring[ri]);
                pb_va_bo_free(drv, &c->vc1_bp_ring[ri]);
            }
        }
    }
}

static VAStatus pb_destroy_surfaces(VADriverContextP ctx, VASurfaceID *surface_list,
                                    int num_surfaces)
{
    struct pb_va_driver *drv = drv_of(ctx);
    VAStatus st = VA_STATUS_SUCCESS;
    int i;
    if (!drv || num_surfaces < 0)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (num_surfaces > 0 && !surface_list)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&drv->lock);
    for (i = 0; i < num_surfaces; ++i) {
        struct pb_va_surface *s = pb_va_lookup_surface(drv, surface_list[i]);
        if (!s) {
            ++drv->counters.refused_op;
            st = VA_STATUS_ERROR_INVALID_SURFACE;
            break;
        }
        /* Waits at most 2 s: the kernel keeps a running job's BOs alive. */
        if (s->submitted) {
            (void)pb_va_sync_surface_locked(drv, surface_list[i], UINT64_C(2000000000));
            if (drv->terminating)
                break;
            s = pb_va_lookup_surface(drv, surface_list[i]);
            if (!s)
                continue;
        }
        clear_surface_ring_refs(drv, surface_list[i], s->submitted);
        pb_va_destroy_surface_slot(drv, s);
    }
    pthread_mutex_unlock(&drv->lock);
    return st;
}

void pb_va_unlock_for_wait(struct pb_va_driver *drv)
{
    ++drv->active_waiters;
    pthread_mutex_unlock(&drv->lock);
}

void pb_va_relock_after_wait(struct pb_va_driver *drv)
{
    pthread_mutex_lock(&drv->lock);
    --drv->active_waiters;
    if (drv->terminating && drv->active_waiters == 0u)
        pthread_cond_broadcast(&drv->term_cond);
}

void pb_va_reset_probe(struct pb_va_driver *drv, struct pb_va_shared_bo *sb, bool failure)
{
    struct pb_va_info info;
    bool ready;
    memset(&info, 0, sizeof(info));
    ready = drv->ops.probe_info(drv->ops.user, drv->drm_fd, &info) && info.present &&
            info.fw_ready && !info.wedged;
    if (info.wedged) {
        sb->retained = true;
        sb->reset_wait = false;
        return;
    }
    if (!info.present) { /* no answer: a failure may be a HOLD's */
        sb->retained |= failure;
        return;
    }
    if (failure) {
        /* Ready with nothing retained: the reset is over already. */
        if (!ready || info.reset_pending) {
            sb->reset_wait = true;
            sb->reset_gen = info.reset_gen;
        }
        return;
    }
    if (sb->reset_wait && (info.reset_gen != sb->reset_gen || (ready && !info.reset_pending)))
        sb->reset_wait = false;
}

int pb_va_surface_add_part(struct pb_va_driver *drv, struct pb_va_surface *s, uint32_t src)
{
    uint32_t *slot;
    int rc;
    if (s->part_count == s->part_cap) {
        const uint32_t cap = s->part_cap ? s->part_cap * 2u : 4u;
        uint32_t *parts = realloc(s->part_syncobjs, cap * sizeof(*parts));
        if (!parts)
            return -ENOMEM;
        memset(parts + s->part_cap, 0, (cap - s->part_cap) * sizeof(*parts));
        s->part_syncobjs = parts;
        s->part_cap = cap;
    }
    slot = &s->part_syncobjs[s->part_count];
    if (!*slot && !drv->ops.syncobj_create(drv->ops.user, drv->drm_fd, slot))
        return -ENOMEM;
    rc = drv->ops.syncobj_transfer(drv->ops.user, drv->drm_fd, *slot, src);
    if (rc == 0)
        ++s->part_count;
    return rc;
}

/* The error of the picture's other fences (part_syncobjs) once its last one signalled. 1: *PENDING
 * has not signalled. MSVDX jobs finish in order, but a skipped picture's forward fences may be
 * another engine's. */
static int surface_parts_error(struct pb_va_driver *drv, const struct pb_va_surface *s,
                               uint32_t *pending)
{
    int err = 0;
    for (uint32_t i = 0; i < s->part_count; ++i) {
        const int rc = drv->ops.syncobj_wait(drv->ops.user, drv->drm_fd, s->part_syncobjs[i], 0u);
        if (rc > 0) {
            *pending = s->part_syncobjs[i];
            return 1;
        }
        if (rc < 0 && !err)
            err = rc;
    }
    return err;
}

VAStatus pb_va_sync_surface_locked(struct pb_va_driver *drv, VASurfaceID render_target,
                                   uint64_t timeout_ns)
{
    struct pb_va_surface *s = pb_va_lookup_surface(drv, render_target);
    uint32_t syncobj, seq;
    bool incomplete = false;
    int rc;
    if (!s || drv->terminating)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (!s->submitted)
        return s->last_failed ? VA_STATUS_ERROR_DECODING_ERROR : VA_STATUS_SUCCESS;
    syncobj = s->syncobj;
    seq = s->submit_seq;
    const bool whole = !s->picture_incomplete && !s->part_count;
    /* All waits share the caller's one limit. */
    const bool timed = drv->ops.clock_ns && timeout_ns != UINT64_MAX;
    const uint64_t start = timed ? drv->ops.clock_ns(drv->ops.user) : 0u;
    uint64_t wait_ns = timeout_ns;
    for (;;) {
        pb_va_unlock_for_wait(drv);
        rc = drv->ops.syncobj_wait(drv->ops.user, drv->drm_fd, syncobj, wait_ns);
        pb_va_relock_after_wait(drv);
        if (rc > 0)
            return VA_STATUS_ERROR_TIMEDOUT;
        s = pb_va_lookup_surface(drv, render_target);
        /* Another waiter settled this picture meanwhile and took its parts: its answer is the
         * picture's, also when the surface holds a later picture by now. */
        if (s && s->settled_seq == seq && !(s->submitted && s->submit_seq == seq))
            return s->settled_failed ? VA_STATUS_ERROR_DECODING_ERROR : VA_STATUS_SUCCESS;
        if (!s || s->submit_seq != seq || rc != 0 ||
            (rc = surface_parts_error(drv, s, &syncobj)) <= 0)
            break;
        if (timed) {
            const uint64_t spent = drv->ops.clock_ns(drv->ops.user) - start;
            wait_ns = spent < timeout_ns ? timeout_ns - spent : 0u;
        }
    }
    if (s && s->submit_seq == seq) {
        s->part_count = 0u;
        incomplete = s->picture_incomplete;
        s->submitted = false;
        s->last_failed = rc < 0 || s->picture_incomplete;
        s->settled_seq = seq;
        s->settled_failed = s->last_failed;
        /* A HOLD fails the active job's fence after the unit is marked wedged, for good, so a
         * failure seen while the unit is not ready may be the HOLD's, and the engine may still
         * access the BOs. After a CMD_FAILED the job's buffers stay owned until the next reset; a
         * later job that succeeded ran after that reset. */
        if (rc < 0 && !s->shared_bo->retained)
            pb_va_reset_probe(drv, s->shared_bo, true);
        else if (rc == 0)
            s->shared_bo->reset_wait = false;
    } else {
        /* The surface is gone or holds a later picture, and this one's result went with its parts:
         * the fence waited for here vouches only for a picture of one submission. */
        incomplete = !whole;
    }
    return rc == 0 && !incomplete ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR;
}

/* Waits at most 2 s for the GPU's readers and writers of a BO the CPU is about to write; keeps
 * DRV's lock. */
static VAStatus cpu_write_wait_locked(struct pb_va_driver *drv, uint32_t handle)
{
    const struct pb_va_submit_bo wait = {handle, true};
    const int rc = drv->ops.bo_wait(drv->ops.user, drv->drm_fd, &wait, 1u, 2000u);
    if (!rc)
        return VA_STATUS_SUCCESS;
    ++drv->counters.refused_op;
    return rc > 0 ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_OPERATION_FAILED;
}

VAStatus pb_va_surface_writable_locked(struct pb_va_driver *drv, VASurfaceID id,
                                       enum pb_va_writer writer, uint64_t timeout_ns)
{
    struct pb_va_surface *s = pb_va_lookup_surface(drv, id);
    const bool sync = writer != PB_VA_WRITER_DECODE;
    VAStatus st;
    if (!s)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (sync && s->submitted) {
        st = pb_va_sync_surface_locked(drv, id, timeout_ns);
        if (st == VA_STATUS_ERROR_TIMEDOUT && timeout_ns)
            return st;
        if (!(s = pb_va_lookup_surface(drv, id)))
            return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (!s->shared_bo->retained && (s->overlay_shown || drv->overlay.sending == id)) {
        const bool can_orphan = !sync && s->shared_bo->refs == 1u;
        st = pb_va_overlay_release_locked(drv, id, can_orphan);
        if (!(s = pb_va_lookup_surface(drv, id))) /* the wait dropped the lock */
            return VA_STATUS_ERROR_INVALID_SURFACE;
        if (st == VA_STATUS_ERROR_SURFACE_BUSY && !sync && !s->shared_bo->retained) {
            if (s->shared_bo->refs == 1u) {
                st = surface_orphan_bo_locked(drv, s);
                if (st != VA_STATUS_SUCCESS) {
                    ++drv->counters.refused_op;
                    return st;
                }
            } else {
                if (can_orphan)
                    drv->overlay.counters.refused_while_shown++;
                ++drv->counters.refused_op;
                return VA_STATUS_ERROR_SURFACE_BUSY;
            }
        } else if (st != VA_STATUS_SUCCESS) {
            ++drv->counters.refused_op;
            return st;
        }
    }
    /* Asked again at every writer, under the lock the write then keeps. A decode needs no wait: the
     * kernel resets the unit before it feeds the next job. */
    if (sync && s->shared_bo->reset_wait && !s->shared_bo->retained)
        pb_va_reset_probe(drv, s->shared_bo, false);
    if (s->shared_bo->retained || (sync && s->shared_bo->reset_wait)) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_SURFACE_BUSY;
    }
    /* The kernel orders GPU writers behind the BO's readers, but not CPU stores. The lock is kept,
     * so no new reader is queued before the write. */
    return writer == PB_VA_WRITER_CPU ? cpu_write_wait_locked(drv, s->bo.handle)
                                      : VA_STATUS_SUCCESS;
}

static VAStatus pb_sync_surface2(VADriverContextP ctx, VASurfaceID render_target,
                                 uint64_t timeout_ns)
{
    const uint64_t start = ctx ? pb_va_time_start(ctx->pDriverData) : 0;
    struct pb_va_driver *drv = pb_va_lock_ctx(ctx);
    VAStatus st;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    st = pb_va_sync_surface_locked(drv, render_target, timeout_ns);
    (void)pb_va_time_locked(drv, PB_VA_TIME_SYNC, start);
    pb_va_unlock(drv);
    return st;
}

static VAStatus pb_sync_surface(VADriverContextP ctx, VASurfaceID render_target)
{
    return pb_sync_surface2(ctx, render_target, UINT64_C(2000000000));
}

static VAStatus pb_query_surface_status(VADriverContextP ctx, VASurfaceID render_target,
                                        VASurfaceStatus *status)
{
    struct pb_va_driver *drv;
    VAStatus st;
    if (!status)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    drv = pb_va_lock_ctx(ctx);
    if (!drv)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    st = pb_va_sync_surface_locked(drv, render_target, 0u);
    pb_va_unlock(drv);
    if (st == VA_STATUS_ERROR_INVALID_SURFACE)
        return st;
    if (st == VA_STATUS_ERROR_TIMEDOUT)
        *status = VASurfaceRendering;
    else if (st == VA_STATUS_ERROR_DECODING_ERROR)
        *status = VASurfaceSkipped;
    else
        *status = VASurfaceReady;
    return VA_STATUS_SUCCESS;
}

static struct pb_va_buffer *alloc_buffer_slot(struct pb_va_driver *drv, VABufferID *id_out)
{
    return (struct pb_va_buffer *)PB_VA_ALLOC(drv, buffers, PB_VA_ID_TAG_BUFFER, id_out);
}

/* SPARE: a vaCreateImage buffer, whose memory may be the spare and is not zeroed. */
static VAStatus create_buffer_locked(struct pb_va_driver *drv, VABufferType type, unsigned int size,
                                     unsigned int num_elements, void *data, bool spare,
                                     VABufferID *buf_id)
{
    struct pb_va_buffer *b;
    uint32_t total;
    uint64_t total64;
    if (!buf_id || !size || !num_elements) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    total64 = (uint64_t)size * (uint64_t)num_elements;
    if (total64 > (UINT32_C(16) << 20)) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    total = (uint32_t)total64;
    b = alloc_buffer_slot(drv, buf_id);
    if (!b) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    b->type = type;
    b->elem_size = size;
    b->num_elements = num_elements;
    b->alloc_bytes = total;
    b->cpu_spare = spare && !data;
    if (b->cpu_spare) {
        b->cpu_data = take_cpu(drv, total, &b->cpu_capacity);
    } else {
        b->cpu_data = (uint8_t *)(data ? malloc(total) : calloc(1u, total));
        b->cpu_capacity = b->cpu_data ? total : 0u;
    }
    if (!b->cpu_data) {
        memset(b, 0, sizeof(*b));
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (data)
        memcpy(b->cpu_data, data, total);
    return VA_STATUS_SUCCESS;
}

static VAStatus pb_create_buffer(VADriverContextP ctx, VAContextID context, VABufferType type,
                                 unsigned int size, unsigned int num_elements, void *data,
                                 VABufferID *buf_id)
{
    struct pb_va_driver *drv = pb_va_lock_ctx(ctx);
    VAStatus st;
    (void)context;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    st = create_buffer_locked(drv, type, size, num_elements, data, false, buf_id);
    pb_va_unlock(drv);
    return st;
}

static struct pb_va_buffer *lock_buffer(VADriverContextP ctx, VABufferID id,
                                        struct pb_va_driver **drv_out)
{
    struct pb_va_driver *drv = pb_va_lock_ctx(ctx);
    struct pb_va_buffer *b = pb_va_lookup_buffer(drv, id);
    if (!b) {
        if (drv)
            pb_va_unlock(drv);
        return NULL;
    }
    *drv_out = drv;
    return b;
}

static VAStatus pb_buffer_set_num_elements(VADriverContextP ctx, VABufferID buf_id,
                                           unsigned int num_elements)
{
    struct pb_va_driver *drv;
    struct pb_va_buffer *b = lock_buffer(ctx, buf_id, &drv);
    VAStatus st = VA_STATUS_SUCCESS;
    if (!b)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!num_elements || (uint64_t)b->elem_size * num_elements > b->alloc_bytes)
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
    else
        b->num_elements = num_elements;
    pb_va_unlock(drv);
    return st;
}

/* Copies N bytes out of write-combined memory. A CPU load from it is one uncached bus read whatever
 * its width, so 16-byte loads are the fastest, on the Atom Z5xx by far
 * (docs/internals/video/va-driver.md#reading-decoded-surfaces). The first and last aligned blocks
 * may reach outside the range, never outside its pages. The attribute lets the i686 host suites
 * build it. */
__attribute__((target("sse2"))) static void *read_wc(void *dst, const void *src, size_t n)
{
    const size_t head = (uintptr_t)src & 15u;
    const volatile __m128i *p = (const volatile __m128i *)((const uint8_t *)src - head);
    uint8_t *d = dst;
    __m128i block;
    if (n && head) {
        const size_t k = 16u - head < n ? 16u - head : n;
        block = *p++;
        memcpy(d, (const uint8_t *)&block + head, k);
        d += k;
        n -= k;
    }
    for (; n >= 16u; n -= 16u, d += 16u)
        _mm_storeu_si128((__m128i *)d, *p++);
    if (n) {
        block = *p;
        memcpy(d, &block, n);
    }
    return dst;
}

/* The Atom Z5xx beside GMA 500 reads WC memory slowly with the `rep movs` that consumers copy with,
 * so a read-only map of a derived image takes a snapshot there. The Atom Z670 beside GMA 600
 * reads it as fast as read_wc does, and a snapshot would only add a pass; the Atom E6xx is taken to do
 * the same. */
static bool gma500(const struct pb_va_driver *drv)
{
    return drv->info.chip_id == 0x8108u || drv->info.chip_id == 0x8109u;
}

/* A staged read's copy is itself the snapshot, on every chip. */
static bool snapshot_reads(const struct pb_va_driver *drv)
{
    return gma500(drv) || drv->read_2d;
}

/* The lock is held again. B goes now if its destruction waited for this read; a map waiting to read
 * into B goes on. */
static void end_cpu_read(struct pb_va_driver *drv, struct pb_va_buffer *b)
{
    --b->cpu_readers;
    pthread_cond_broadcast(&drv->pic_cond);
    if (!b->cpu_readers && b->destroy_pending)
        pb_va_free_released_buffers(drv);
}

static void read_wc_rows(uint8_t *dst, const uint8_t *src, uint32_t stride, uint32_t width,
                         uint32_t rows)
{
    uint32_t row;
    for (row = 0; row < rows; ++row)
        read_wc(dst + (size_t)row * stride, src + (size_t)row * stride, width);
}

/* A staged read (docs/internals/video/va-driver.md#reading-decoded-surfaces): the 2D core copies
 * luma rows Y to Y + H, columns X to X + W rounded out to 4 bytes, and their chroma rows into ST,
 * at the surface's layout. Drops the lock for the copy; a reference keeps SB's BO and view, and ST
 * is the caller's alone. False: the caller reads the WC pages. Refused before the submission, ST
 * stays usable; failed after it, no read uses ST again and staged reads are off. */
static bool stage_rows_locked(struct pb_va_driver *drv, struct pb_va_shared_bo *sb, uint32_t stride,
                              uint32_t chroma_offset, uint32_t x, uint32_t y, uint32_t w,
                              uint32_t h, struct pb_va_stage *st)
{
    const struct pb_va_ops *ops = &drv->ops;
    struct pb_va_shared_bo *pin;
    struct pb_va_copy_2d copy;
    uint32_t x0, x1, context;
    uint64_t start;
    bool queued;
    int rc;
    if (!drv->read_2d || !sb || !w || !h || st->failed)
        return false;
    if (!ops->bo_view_2d || !ops->bo_alloc_stage || !ops->context_2d_create || !ops->copy_2d) {
        drv->read_2d = false;
        return false;
    }
    x0 = x & ~3u;
    x1 = (x + w + 3u) & ~3u;
    /* MSVDX may still write a retained surface: only the CPU reads it. */
    if (sb->retained || sb->reset_wait || !stride || chroma_offset % stride || x1 > stride ||
        y + h > chroma_offset / stride)
        goto refused;
    if (!sb->view.handle) {
        rc = pb_va_shared_view(drv, sb);
        /* EBUSY: another file has a view of this surface; it passes, like capacity. */
        if (rc && rc != -EBUSY && !read_2d_passes(rc))
            drv->read_2d = false;
        if (rc)
            goto refused;
    }
    if (!drv->ctx_2d && !(drv->ctx_2d = ops->context_2d_create(ops->user, drv->drm_fd))) {
        drv->read_2d = false;
        goto refused;
    }
    if (!st->bo.handle && !take_stage(drv, chroma_offset + chroma_offset / 2u, st))
        goto refused;
    copy = (struct pb_va_copy_2d){.src = sb->view.handle,
                                  .dst = st->bo.handle,
                                  .stride = stride,
                                  .chroma_offset = chroma_offset,
                                  .x = x0,
                                  .y = y,
                                  .width = x1 - x0,
                                  .height = h};
    context = drv->ctx_2d;
    pin = sb;
    ++pin->refs;
    start = pb_va_time_start(drv);
    pb_va_unlock_for_wait(drv);
    rc = ops->copy_2d(ops->user, drv->drm_fd, context, st->syncobj, &copy);
    queued = !pb_va_submit_not_queued(rc);
    if (!rc)
        rc = ops->syncobj_wait(ops->user, drv->drm_fd, st->syncobj, 3000000000ull);
    pb_va_relock_after_wait(drv);
    (void)pb_va_time_locked(drv, PB_VA_TIME_READ_2D, start);
    pb_va_shared_bo_put(drv, &pin);
    if (!rc) {
        ++drv->counters.read_2d;
        return true;
    }
    if (queued) {
        /* Failed, timed out or unknown after the submission: the kernel keeps what the job holds.
         * The stage is never read or reused, but stays mapped, as an earlier read map of its buffer
         * may still point into it. The WC pages, which the job only read, serve the reads from now
         * on. */
        ++drv->counters.read_2d_failed;
        drv->read_2d = false;
        st->failed = true;
        return false;
    }
    if (!read_2d_passes(rc))
        drv->read_2d = false;
refused:
    ++drv->counters.read_2d_refused;
    return false;
}

/* A read-only map of a derived image: its rows copied into the buffer's snapshot (bytes past a
 * row's width are undefined). Drops the lock for the copy; cpu_readers keeps the buffer, its
 * snapshot and its BO reference until the read ends. One snapshot of a buffer is taken at a time,
 * and a buffer destroyed meanwhile fails the map. */
static VAStatus map_snapshot_locked(struct pb_va_driver *drv, VABufferID buf_id, void **pbuf)
{
    struct pb_va_buffer *b = pb_va_lookup_buffer(drv, buf_id);
    const struct pb_va_image *im;
    uint32_t width, height, stride, chroma;
    uint8_t *dst;
    const uint8_t *src;
    while (b && b->cpu_readers && !drv->terminating) {
        pb_va_wait_pic_locked(drv);
        b = pb_va_lookup_buffer(drv, buf_id);
    }
    if (!b || b->destroy_pending || drv->terminating)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    im = lookup_image(drv, b->derived_image);
    if (!im)
        return VA_STATUS_ERROR_INVALID_IMAGE;
    if (drv->read_2d && b->shared_bo) {
        bool staged;
        ++b->cpu_readers;
        staged = stage_rows_locked(drv, b->shared_bo, im->stride, im->chroma_offset, 0u, 0u,
                                   im->width, im->height, &b->stage);
        if (b->destroy_pending) {
            end_cpu_read(drv, b);
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        end_cpu_read(drv, b);
        if (staged) {
            *pbuf = b->stage.bo.cpu;
            return VA_STATUS_SUCCESS;
        }
        if (!gma500(drv)) { /* as fast as a snapshot (gma500) */
            *pbuf = b->bo.cpu;
            return VA_STATUS_SUCCESS;
        }
        im = lookup_image(drv, b->derived_image);
        if (!im)
            return VA_STATUS_ERROR_INVALID_IMAGE;
    }
    if (!b->snapshot)
        b->snapshot = take_cpu(drv, im->data_size, &b->snapshot_bytes);
    if (!b->snapshot)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    width = im->width;
    height = im->height;
    stride = im->stride;
    chroma = im->chroma_offset;
    dst = b->snapshot;
    src = (const uint8_t *)b->bo.cpu;
    ++b->cpu_readers;
    pb_va_unlock_for_wait(drv);
    read_wc_rows(dst, src, stride, width, height);
    read_wc_rows(dst + chroma, src + chroma, stride, (width + 1u) & ~1u, (height + 1u) / 2u);
    pb_va_relock_after_wait(drv);
    if (b->destroy_pending) {
        end_cpu_read(drv, b);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    end_cpu_read(drv, b);
    *pbuf = dst;
    return VA_STATUS_SUCCESS;
}

/* Before the CPU writes buffer BUF_ID: a derived image's buffer is the surface's BO, which a display
 * plane may read or MSVDX retain. Any other buffer passes. May drop the lock, so the caller looks
 * its objects up again. */
static VAStatus derived_writable_locked(struct pb_va_driver *drv, VABufferID buf_id)
{
    struct pb_va_buffer *b = pb_va_lookup_buffer(drv, buf_id);
    VAStatus st;
    if (!b)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!b->derived_surface)
        return VA_STATUS_SUCCESS;
    /* A destroyed surface's BO keeps its retention in the shared BO and its GPU readers in the
     * reservation. */
    if (pb_va_lookup_surface(drv, b->derived_surface)) {
        st = pb_va_surface_writable_locked(drv, b->derived_surface, PB_VA_WRITER_CPU, 0);
    } else {
        st = cpu_write_wait_locked(drv, b->bo.handle);
    }
    b = pb_va_lookup_buffer(drv, buf_id); /* the wait dropped the lock */
    if (!b)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (st == VA_STATUS_SUCCESS && b->shared_bo && b->shared_bo->reset_wait &&
        !b->shared_bo->retained)
        pb_va_reset_probe(drv, b->shared_bo, false);
    if (st == VA_STATUS_SUCCESS && b->shared_bo &&
        (b->shared_bo->retained || b->shared_bo->reset_wait)) {
        ++drv->counters.refused_op;
        st = VA_STATUS_ERROR_SURFACE_BUSY;
    }
    return st;
}

/* WRITE: vaMapBuffer has no access mode, so only a vaMapBuffer2 for reading skips the check of a
 * derived image. */
static VAStatus map_buffer(VADriverContextP ctx, VABufferID buf_id, void **pbuf, bool write)
{
    struct pb_va_driver *drv;
    struct pb_va_buffer *b = lock_buffer(ctx, buf_id, &drv);
    VAStatus st = VA_STATUS_SUCCESS;
    if (!b)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (write) {
        st = derived_writable_locked(drv, buf_id);
        if (st != VA_STATUS_SUCCESS) {
            pb_va_unlock(drv);
            return st;
        }
        b = pb_va_lookup_buffer(drv, buf_id);
    }
    if (!pbuf) {
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
    } else if (b->derived_surface) {
        const uint64_t start = pb_va_time_start(drv);
        const bool snapshot = !write && snapshot_reads(drv);
        *pbuf = NULL;
        if (snapshot)
            st = map_snapshot_locked(drv, buf_id, pbuf);
        else
            *pbuf = b->bo.cpu;
        (void)pb_va_time_locked(drv, snapshot ? PB_VA_TIME_MAP_READ : PB_VA_TIME_MAP_DIRECT, start);
    } else {
        *pbuf = b->is_gpu_bo ? b->bo.cpu : (void *)b->cpu_data;
    }
    pb_va_unlock(drv);
    return st;
}

static VAStatus pb_map_buffer(VADriverContextP ctx, VABufferID buf_id, void **pbuf)
{
    return map_buffer(ctx, buf_id, pbuf, true);
}

#if VA_CHECK_VERSION(1, 21, 0)
static VAStatus pb_map_buffer2(VADriverContextP ctx, VABufferID buf_id, void **pbuf, uint32_t flags)
{
    return map_buffer(ctx, buf_id, pbuf, flags != VA_MAPBUFFER_FLAG_READ);
}
#endif

static VAStatus pb_unmap_buffer(VADriverContextP ctx, VABufferID buf_id)
{
    struct pb_va_driver *drv;
    if (!lock_buffer(ctx, buf_id, &drv))
        return VA_STATUS_ERROR_INVALID_BUFFER;
    pb_va_unlock(drv);
    return VA_STATUS_SUCCESS;
}

static VAStatus pb_destroy_buffer(VADriverContextP ctx, VABufferID buffer_id)
{
    return pb_va_destroy_object(ctx, buffer_id, PB_VA_ID_TAG_BUFFER,
                                VA_STATUS_ERROR_INVALID_BUFFER);
}

static VAStatus pb_query_image_formats(VADriverContextP ctx, VAImageFormat *format_list,
                                       int *num_formats)
{
    (void)ctx;
    if (!num_formats)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (format_list) {
        memset(&format_list[0], 0, sizeof(format_list[0]));
        format_list[0].fourcc = VA_FOURCC_NV12;
        format_list[0].byte_order = VA_LSB_FIRST;
        format_list[0].bits_per_pixel = 12u;
    }
    *num_formats = 1;
    return VA_STATUS_SUCCESS;
}

static void fill_va_image_desc(VAImage *out, VAImageID id, const struct pb_va_image *im)
{
    memset(out, 0, sizeof(*out));
    out->image_id = id;
    out->format.fourcc = VA_FOURCC_NV12;
    out->format.byte_order = VA_LSB_FIRST;
    out->format.bits_per_pixel = 12u;
    out->buf = im->buf_id;
    out->width = (uint16_t)im->width;
    out->height = (uint16_t)im->height;
    out->data_size = im->data_size;
    out->num_planes = 2u;
    out->pitches[0] = im->stride;
    out->pitches[1] = im->stride;
    out->offsets[0] = 0u;
    out->offsets[1] = im->chroma_offset;
}

static struct pb_va_image *alloc_image_slot(struct pb_va_driver *drv, VAImageID *id_out)
{
    struct pb_va_image *im =
        (struct pb_va_image *)PB_VA_ALLOC(drv, images, PB_VA_ID_TAG_IMAGE, id_out);
    if (im)
        im->derived_surface = VA_INVALID_SURFACE;
    return im;
}

static VAStatus sync_surface_for_read_locked(struct pb_va_driver *drv, VASurfaceID surface,
                                             struct pb_va_surface **out)
{
    struct pb_va_surface *s = pb_va_lookup_surface(drv, surface);
    if (!s)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (s->submitted) {
        VAStatus st = pb_va_sync_surface_locked(drv, surface, UINT64_C(2000000000));
        if (st != VA_STATUS_SUCCESS)
            return st;
        s = pb_va_lookup_surface(drv, surface);
        if (!s)
            return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    *out = s;
    return VA_STATUS_SUCCESS;
}

static VAStatus pb_create_image(VADriverContextP ctx, VAImageFormat *format, int width, int height,
                                VAImage *image)
{
    struct pb_va_driver *drv;
    struct pb_va_image *im;
    VAImageID img_id;
    VABufferID buf_id;
    uint32_t stride, chroma_off, bytes;
    uint8_t stride_mode;
    VAStatus st = VA_STATUS_SUCCESS;
    if (!format || !image || width < (int)PB_VA_MIN_WIDTH || width > (int)PB_VA_MAX_WIDTH ||
        height < (int)PB_VA_MIN_HEIGHT || height > (int)PB_VA_MAX_HEIGHT)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    drv = pb_va_lock_ctx(ctx);
    if (!drv)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (format->fourcc != VA_FOURCC_NV12) {
        ++drv->counters.refused_format;
        st = VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
        goto out;
    }
    stride = nv12_layout(drv, (uint32_t)width, (uint32_t)height, &stride_mode, &chroma_off);
    if (!stride) {
        ++drv->counters.refused_dims;
        st = VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
        goto out;
    }
    bytes = (chroma_off * 3u) / 2u;
    im = alloc_image_slot(drv, &img_id);
    if (!im) {
        st = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }
    st = create_buffer_locked(drv, VAImageBufferType, bytes, 1u, NULL, true, &buf_id);
    if (st != VA_STATUS_SUCCESS) {
        memset(im, 0, sizeof(*im));
        goto out;
    }
    im->width = (uint32_t)width;
    im->height = (uint32_t)height;
    im->stride = stride;
    im->chroma_offset = chroma_off;
    im->data_size = bytes;
    im->buf_id = buf_id;
    fill_va_image_desc(image, img_id, im);
out:
    pb_va_unlock(drv);
    return st;
}

static VAStatus pb_derive_image(VADriverContextP ctx, VASurfaceID surface, VAImage *image)
{
    struct pb_va_driver *drv;
    struct pb_va_surface *s = NULL;
    struct pb_va_image *im;
    struct pb_va_buffer *b;
    VAImageID img_id;
    VABufferID buf_id;
    VAStatus st;
    if (!image)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    drv = pb_va_lock_ctx(ctx);
    if (!drv)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    /* Never waits for a display plane, as most callers only read: a writable map of the buffer
     * does. */
    st = sync_surface_for_read_locked(drv, surface, &s);
    if (st != VA_STATUS_SUCCESS)
        goto out;
    im = alloc_image_slot(drv, &img_id);
    if (!im) {
        st = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }
    b = alloc_buffer_slot(drv, &buf_id);
    if (!b) {
        memset(im, 0, sizeof(*im));
        st = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }
    b->type = VAImageBufferType;
    b->elem_size = s->bo.size;
    b->num_elements = 1u;
    b->alloc_bytes = s->bo.size;
    b->is_gpu_bo = true;
    b->bo = s->bo;
    b->shared_bo = s->shared_bo;
    ++b->shared_bo->refs;
    b->derived_surface = surface;
    b->derived_image = img_id;

    im->width = s->width;
    im->height = s->height;
    im->stride = s->stride;
    im->chroma_offset = s->chroma_offset;
    im->data_size = (s->chroma_offset * 3u) / 2u;
    im->buf_id = buf_id;
    im->derived_surface = surface;
    fill_va_image_desc(image, img_id, im);
out:
    pb_va_unlock(drv);
    return st;
}

static VAStatus pb_destroy_image(VADriverContextP ctx, VAImageID image)
{
    return pb_va_destroy_object(ctx, image, PB_VA_ID_TAG_IMAGE, VA_STATUS_ERROR_INVALID_IMAGE);
}

/* The 4:2:0 chroma rows (or CbCr pairs) that N luma rows (columns) from source start S and
 * destination start D touch, both ends rounded outward: the shorter of the two spans. */
static uint32_t chroma_span(uint32_t s, uint32_t d, uint32_t n)
{
    const uint32_t src = n ? (s + n + 1u) / 2u - s / 2u : 0u;
    const uint32_t dst = n ? (d + n + 1u) / 2u - d / 2u : 0u;
    return src < dst ? src : dst;
}

/* Copies a box between a surface and an image, whose writer the caller has checked. A read out of
 * the surface drops the lock for the copy, unless the image is a surface's BO. */
static VAStatus transfer_nv12_locked(struct pb_va_driver *drv, VASurfaceID surface, VAImageID image,
                                     bool to_surface, int sx, int sy, int dx, int dy,
                                     unsigned int w, unsigned int h,
                                     const struct pb_va_stage *stage)
{
    struct pb_va_surface *s = pb_va_lookup_surface(drv, surface);
    struct pb_va_image *im = lookup_image(drv, image);
    struct pb_va_buffer *b;
    uint8_t *img_mem, *surf_mem, *dst_y, *dst_uv;
    const uint8_t *src_y, *src_uv;
    uint32_t dst_stride, src_stride, row, uv_h, uv_pairs, src_w, src_h, dst_w, dst_h;
    uint32_t sx_u, sy_u, dx_u, dy_u;
    struct pb_va_shared_bo *pin;
    /* Writes to a WC surface combine; reads from it take read_wc. A stage is write-back memory. */
    void *(*const copy)(void *, const void *, size_t) = to_surface || stage ? memcpy : read_wc;
    if (!s)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (!im)
        return VA_STATUS_ERROR_INVALID_IMAGE;
    if (sx < 0 || sy < 0 || dx < 0 || dy < 0 || w > UINT32_MAX - 1u) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    sx_u = (uint32_t)sx;
    sy_u = (uint32_t)sy;
    dx_u = (uint32_t)dx;
    dy_u = (uint32_t)dy;
    src_w = to_surface ? im->width : s->width;
    src_h = to_surface ? im->height : s->height;
    dst_w = to_surface ? s->width : im->width;
    dst_h = to_surface ? s->height : im->height;
    if (sx_u > src_w || w > src_w - sx_u || sy_u > src_h || h > src_h - sy_u || dx_u > dst_w ||
        w > dst_w - dx_u || dy_u > dst_h || h > dst_h - dy_u) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    b = pb_va_lookup_buffer(drv, im->buf_id);
    if (!b) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    img_mem = b->is_gpu_bo ? (uint8_t *)b->bo.cpu : b->cpu_data;
    surf_mem = stage && !to_surface ? (uint8_t *)stage->bo.cpu : (uint8_t *)s->bo.cpu;
    if (to_surface) {
        dst_y = surf_mem;
        dst_uv = surf_mem + s->chroma_offset;
        dst_stride = s->stride;
        src_y = img_mem;
        src_uv = img_mem + im->chroma_offset;
        src_stride = im->stride;
    } else {
        dst_y = img_mem;
        dst_uv = img_mem + im->chroma_offset;
        dst_stride = im->stride;
        src_y = surf_mem;
        src_uv = surf_mem + s->chroma_offset;
        src_stride = s->stride;
    }
    /* Every chroma row and CbCr pair that a copied luma row or column touches. With unequal parity
     * of the starts the shorter span wins, so no chroma outside the destination rectangle's own is
     * written. */
    uv_h = w ? chroma_span(sy_u, dy_u, h) : 0u;
    uv_pairs = chroma_span(sx_u, dx_u, w);
    /* With PIN the copy runs without the lock: the reference keeps the surface's BO, cpu_readers the
     * image's buffer. */
    pin = to_surface || b->derived_surface ? NULL : s->shared_bo;
    if (pin) {
        ++pin->refs;
        ++b->cpu_readers;
        pb_va_unlock_for_wait(drv);
    }
    for (row = 0; row < h; ++row)
        copy(dst_y + (size_t)(dy_u + row) * dst_stride + dx_u,
             src_y + (size_t)(sy_u + row) * src_stride + sx_u, w);
    for (row = 0; row < uv_h; ++row)
        copy(dst_uv + (size_t)(dy_u / 2u + row) * dst_stride + (dx_u & ~1u),
             src_uv + (size_t)(sy_u / 2u + row) * src_stride + (sx_u & ~1u), (size_t)uv_pairs * 2u);
    if (pin) {
        pb_va_relock_after_wait(drv);
        pb_va_shared_bo_put(drv, &pin);
        end_cpu_read(drv, b);
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus pb_get_image(VADriverContextP ctx, VASurfaceID surface, int x, int y,
                             unsigned int width, unsigned int height, VAImageID image)
{
    struct pb_va_driver *drv = pb_va_lock_ctx(ctx);
    struct pb_va_surface *s = NULL;
    uint64_t start;
    VAStatus st;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    start = pb_va_time_start(drv);
    st = sync_surface_for_read_locked(drv, surface, &s);
    if (st == VA_STATUS_SUCCESS) {
        struct pb_va_stage stage = {0};
        const bool staged = drv->read_2d && x >= 0 && y >= 0 && width <= s->width &&
                            (unsigned int)x <= s->width - width && height <= s->height &&
                            (unsigned int)y <= s->height - height &&
                            stage_rows_locked(drv, s->shared_bo, s->stride, s->chroma_offset,
                                              (uint32_t)x, (uint32_t)y, width, height, &stage);
        const struct pb_va_image *im = lookup_image(drv, image);
        /* last, as the staged read drops the lock */
        st = im ? derived_writable_locked(drv, im->buf_id) : VA_STATUS_ERROR_INVALID_IMAGE;
        if (st == VA_STATUS_SUCCESS)
            st = transfer_nv12_locked(drv, surface, image, false, x, y, 0, 0, width, height,
                                      staged ? &stage : NULL);
        park_stage(drv, &stage);
    }
    (void)pb_va_time_locked(drv, PB_VA_TIME_GET_IMAGE, start);
    pb_va_unlock(drv);
    return st;
}

static VAStatus pb_put_image(VADriverContextP ctx, VASurfaceID surface, VAImageID image, int src_x,
                             int src_y, unsigned int src_width, unsigned int src_height, int dest_x,
                             int dest_y, unsigned int dest_width, unsigned int dest_height)
{
    struct pb_va_driver *drv;
    VAStatus st;
    if (src_width != dest_width || src_height != dest_height)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    drv = pb_va_lock_ctx(ctx);
    if (!drv)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    /* A failed decode that the kernel retired may be overwritten, a retained or shown surface
     * not. */
    st = pb_va_surface_writable_locked(drv, surface, PB_VA_WRITER_CPU, UINT64_C(2000000000));
    if (st == VA_STATUS_SUCCESS)
        st = transfer_nv12_locked(drv, surface, image, true, src_x, src_y, dest_x, dest_y,
                                  src_width, src_height, NULL);
    pb_va_unlock(drv);
    return st;
}

static void set_prime_plane(VADRMPRIMESurfaceDescriptor *d, uint32_t layer, uint32_t plane,
                            uint32_t offset, uint32_t pitch)
{
    d->layers[layer].object_index[plane] = 0u;
    d->layers[layer].offset[plane] = offset;
    d->layers[layer].pitch[plane] = pitch;
}

static VAStatus pb_export_surface_handle(VADriverContextP ctx, VASurfaceID surface_id,
                                         uint32_t mem_type, uint32_t flags, void *descriptor)
{
    struct pb_va_driver *drv = drv_of(ctx);
    struct pb_va_surface *s;
    VADRMPRIMESurfaceDescriptor *d = (VADRMPRIMESurfaceDescriptor *)descriptor;
    bool composed;
    VAStatus st = VA_STATUS_SUCCESS;
    int fd;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (!d)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&drv->lock);
    s = pb_va_lookup_surface(drv, surface_id);
    if (!s) {
        st = VA_STATUS_ERROR_INVALID_SURFACE;
        goto out;
    }
    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        ++drv->counters.refused_op;
        st = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        goto out;
    }
    /* No layer flag is SEPARATE and no access mode a read, as the Mesa, i965 and iHD drivers
     * take them: VLC 3.0's EGL converter exports with flags 0 and imports one plane per layer. */
    composed = (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) != 0u;
    if (composed && (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS)) {
        ++drv->counters.refused_op;
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
        goto out;
    }
    if (flags & VA_EXPORT_SURFACE_WRITE_ONLY) {
        /* The importer may write the BO. A write after a later vaPutSurface of the surface is the
         * caller's race, as with any mapping. */
        st = pb_va_surface_writable_locked(drv, surface_id, PB_VA_WRITER_CPU, 0);
        if (st != VA_STATUS_SUCCESS)
            goto out;
        s = pb_va_lookup_surface(drv, surface_id); /* the wait dropped the lock */
        if (!s) {
            st = VA_STATUS_ERROR_INVALID_SURFACE;
            goto out;
        }
    }
    fd = drv->ops.bo_export_dmabuf(drv->ops.user, drv->drm_fd, s->bo.handle);
    if (fd < 0) {
        ++drv->counters.refused_op;
        st = VA_STATUS_ERROR_OPERATION_FAILED;
        goto out;
    }
    memset(d, 0, sizeof(*d));
    d->fourcc = VA_FOURCC_NV12;
    d->width = s->width;
    d->height = s->height;
    d->num_objects = 1u;
    d->objects[0].fd = fd;
    d->objects[0].size = s->bo.size;
    d->objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
    if (!composed) {
        d->num_layers = 2u;
        d->layers[0].drm_format = DRM_FORMAT_R8;
        d->layers[0].num_planes = 1u;
        set_prime_plane(d, 0u, 0u, 0u, s->stride);
        d->layers[1].drm_format = DRM_FORMAT_GR88;
        d->layers[1].num_planes = 1u;
        set_prime_plane(d, 1u, 0u, s->chroma_offset, s->stride);
    } else {
        d->num_layers = 1u;
        d->layers[0].drm_format = DRM_FORMAT_NV12;
        d->layers[0].num_planes = 2u;
        set_prime_plane(d, 0u, 0u, 0u, s->stride);
        set_prime_plane(d, 0u, 1u, s->chroma_offset, s->stride);
    }
out:
    pthread_mutex_unlock(&drv->lock);
    return st;
}

/* One DRM PRIME fd of the surface's whole BO; the image's pitches and offsets place the planes.
 * Waits for a pending decode as vaSyncSurface does. The importer only reads: writers are checked by
 * vaMapBuffer and by writable exports. Acquires of one buffer share its fd, which the driver closes
 * at the last release or at the buffer's destruction. */
static VAStatus pb_acquire_buffer_handle(VADriverContextP ctx, VABufferID buf_id,
                                         VABufferInfo *info)
{
    struct pb_va_driver *drv;
    struct pb_va_buffer *b = lock_buffer(ctx, buf_id, &drv);
    struct pb_va_surface *s;
    VAStatus st = VA_STATUS_SUCCESS;
    if (!b)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!info)
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
    else if (b->type != VAImageBufferType)
        st = VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    else if (!b->derived_surface) /* vaCreateImage's buffer is CPU memory */
        st = VA_STATUS_ERROR_INVALID_BUFFER;
    else if (info->mem_type && !(info->mem_type & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME))
        st = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    else if (pb_va_lookup_surface(drv, b->derived_surface) && /* a destroyed one was waited */
             (st = sync_surface_for_read_locked(drv, b->derived_surface, &s)) ==
                 VA_STATUS_SUCCESS &&
             !(b = pb_va_lookup_buffer(drv, buf_id))) /* the wait dropped the lock */
        st = VA_STATUS_ERROR_INVALID_BUFFER;
    if (st == VA_STATUS_SUCCESS && !b->export_refs) {
        b->export_fd = drv->ops.bo_export_dmabuf(drv->ops.user, drv->drm_fd, b->bo.handle);
        if (b->export_fd < 0)
            st = VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (st != VA_STATUS_SUCCESS) {
        ++drv->counters.refused_op;
    } else {
        ++b->export_refs;
        info->handle = (uintptr_t)b->export_fd;
        info->type = VAImageBufferType;
        info->mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
        info->mem_size = b->alloc_bytes;
    }
    pb_va_unlock(drv);
    return st;
}

static VAStatus pb_release_buffer_handle(VADriverContextP ctx, VABufferID buf_id)
{
    struct pb_va_driver *drv;
    struct pb_va_buffer *b = lock_buffer(ctx, buf_id, &drv);
    VAStatus st = VA_STATUS_SUCCESS;
    if (!b)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!b->export_refs) {
        ++drv->counters.refused_op;
        st = VA_STATUS_ERROR_INVALID_BUFFER;
    } else if (!--b->export_refs) {
        close(b->export_fd);
    }
    pb_va_unlock(drv);
    return st;
}

static VAStatus pb_buffer_info(VADriverContextP ctx, VABufferID buf_id, VABufferType *type,
                               unsigned int *size, unsigned int *num_elements)
{
    struct pb_va_driver *drv;
    struct pb_va_buffer *b = lock_buffer(ctx, buf_id, &drv);
    VAStatus st = VA_STATUS_SUCCESS;
    if (!b)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!type || !size || !num_elements) {
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
    } else {
        *type = b->type;
        *size = b->elem_size;
        *num_elements = b->num_elements;
    }
    pb_va_unlock(drv);
    return st;
}

static VAStatus pb_set_image_palette(VADriverContextP ctx, VAImageID image, unsigned char *palette)
{
    (void)image;
    (void)palette;
    return pb_va_refuse_unimpl(ctx);
}

static VAStatus pb_create_subpicture(VADriverContextP ctx, VAImageID image,
                                     VASubpictureID *subpicture)
{
    (void)image;
    (void)subpicture;
    return pb_va_refuse_unimpl(ctx);
}

static VAStatus pb_destroy_subpicture(VADriverContextP ctx, VASubpictureID subpicture)
{
    (void)subpicture;
    return pb_va_refuse_unimpl(ctx);
}

static VAStatus pb_set_subpicture_image(VADriverContextP ctx, VASubpictureID subpicture,
                                        VAImageID image)
{
    (void)subpicture;
    (void)image;
    return pb_va_refuse_unimpl(ctx);
}

static VAStatus pb_set_subpicture_chromakey(VADriverContextP ctx, VASubpictureID subpicture,
                                            unsigned int cmin, unsigned int cmax,
                                            unsigned int cmask)
{
    (void)subpicture;
    (void)cmin;
    (void)cmax;
    (void)cmask;
    return pb_va_refuse_unimpl(ctx);
}

static VAStatus pb_set_subpicture_global_alpha(VADriverContextP ctx, VASubpictureID subpicture,
                                               float global_alpha)
{
    (void)subpicture;
    (void)global_alpha;
    return pb_va_refuse_unimpl(ctx);
}

static VAStatus pb_associate_subpicture(VADriverContextP ctx, VASubpictureID subpicture,
                                        VASurfaceID *target_surfaces, int num_surfaces, short sx,
                                        short sy, unsigned short sw, unsigned short sh, short dx,
                                        short dy, unsigned short dw, unsigned short dh,
                                        unsigned int flags)
{
    (void)subpicture;
    (void)target_surfaces;
    (void)num_surfaces;
    (void)sx;
    (void)sy;
    (void)sw;
    (void)sh;
    (void)dx;
    (void)dy;
    (void)dw;
    (void)dh;
    (void)flags;
    return pb_va_refuse_unimpl(ctx);
}

static VAStatus pb_deassociate_subpicture(VADriverContextP ctx, VASubpictureID subpicture,
                                          VASurfaceID *target_surfaces, int num_surfaces)
{
    (void)subpicture;
    (void)target_surfaces;
    (void)num_surfaces;
    return pb_va_refuse_unimpl(ctx);
}

static VAStatus pb_get_display_attrs(VADriverContextP ctx, VADisplayAttribute *attr_list,
                                     int num_attributes)
{
    (void)attr_list;
    (void)num_attributes;
    return pb_va_refuse_unimpl(ctx);
}

static VAStatus pb_set_display_attrs(VADriverContextP ctx, VADisplayAttribute *attr_list,
                                     int num_attributes)
{
    (void)attr_list;
    (void)num_attributes;
    return pb_va_refuse_unimpl(ctx);
}

static const struct VADriverVTable surface_vtable = {
    .vaQuerySurfaceAttributes = pb_query_surface_attrs,
    .vaCreateSurfaces = pb_create_surfaces,
    .vaCreateSurfaces2 = pb_create_surfaces2,
    .vaDestroySurfaces = pb_destroy_surfaces,
    .vaSyncSurface = pb_sync_surface,
    .vaSyncSurface2 = pb_sync_surface2,
    .vaQuerySurfaceStatus = pb_query_surface_status,
    .vaCreateBuffer = pb_create_buffer,
    .vaBufferSetNumElements = pb_buffer_set_num_elements,
    .vaMapBuffer = pb_map_buffer,
#if VA_CHECK_VERSION(1, 21, 0)
    .vaMapBuffer2 = pb_map_buffer2,
#endif
    .vaUnmapBuffer = pb_unmap_buffer,
    .vaDestroyBuffer = pb_destroy_buffer,
    .vaBufferInfo = pb_buffer_info,
    .vaAcquireBufferHandle = pb_acquire_buffer_handle,
    .vaReleaseBufferHandle = pb_release_buffer_handle,
    .vaQueryImageFormats = pb_query_image_formats,
    .vaCreateImage = pb_create_image,
    .vaDeriveImage = pb_derive_image,
    .vaDestroyImage = pb_destroy_image,
    .vaSetImagePalette = pb_set_image_palette,
    .vaGetImage = pb_get_image,
    .vaPutImage = pb_put_image,
    .vaCreateSubpicture = pb_create_subpicture,
    .vaDestroySubpicture = pb_destroy_subpicture,
    .vaSetSubpictureImage = pb_set_subpicture_image,
    .vaSetSubpictureChromakey = pb_set_subpicture_chromakey,
    .vaSetSubpictureGlobalAlpha = pb_set_subpicture_global_alpha,
    .vaAssociateSubpicture = pb_associate_subpicture,
    .vaDeassociateSubpicture = pb_deassociate_subpicture,
    .vaGetDisplayAttributes = pb_get_display_attrs,
    .vaSetDisplayAttributes = pb_set_display_attrs,
    .vaExportSurfaceHandle = pb_export_surface_handle,
};

void pb_va_fill_vtable(struct VADriverVTable *vt, const struct VADriverVTable *core)
{
    /* struct VADriverVTable has one size across VA-API 1.x (reserved[] slots), so the copy ends at
     * the highest hook the build's headers know. */
#if VA_CHECK_VERSION(1, 21, 0)
    const size_t n = offsetof(struct VADriverVTable, vaMapBuffer2) + sizeof(vt->vaMapBuffer2);
#elif VA_CHECK_VERSION(1, 9, 0)
    const size_t n = offsetof(struct VADriverVTable, vaSyncSurface2) + sizeof(vt->vaSyncSurface2);
#elif VA_CHECK_VERSION(1, 1, 0)
    const size_t n =
        offsetof(struct VADriverVTable, vaExportSurfaceHandle) + sizeof(vt->vaExportSurfaceHandle);
#else
    const size_t n = sizeof(*vt);
#endif
    /* Every slot is pointer-sized. The core table wins where both set one. */
    size_t i;
    for (i = 0; i + sizeof(uintptr_t) <= n; i += sizeof(uintptr_t)) {
        uintptr_t a, b;
        memcpy(&a, (const unsigned char *)core + i, sizeof(a));
        memcpy(&b, (const unsigned char *)&surface_vtable + i, sizeof(b));
        a = a ? a : b;
        memcpy((unsigned char *)vt + i, &a, sizeof(a));
    }
}
