// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#define _POSIX_C_SOURCE 200809L /* clock_gettime */

#include "msvdx_regs.h"
#include "msvdx_vlc_vc1.h"
#include "poulsback_refuse.h"
#include "poulsback_va.h"
#include "poulsback_video_uapi.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <va/va_drmcommon.h>
#include <va/va_version.h>

#define PB_VA_INIT_SYM_RAW(maj, min) __vaDriverInit_##maj##_##min
#define PB_VA_INIT_SYM(maj, min) PB_VA_INIT_SYM_RAW(maj, min)

static const char pb_va_vendor_str[] = "Poulsback MSVDX VA-API driver";

struct stride_bucket {
    uint32_t bytes;
    uint8_t mode;
    uint32_t bit;
};

/* No 1280 bucket, although Oak Trail's kernel offers ROW_STRIDE mode 2: at that stride its decoder
 * predicts the last macroblock column of an MBAFF picture wrongly (HW-MSVDX-009). */
static const struct stride_bucket stride_buckets[] = {
    {512u, 4u, POULSBACK_VIDEO_STRIDE_512},
    {1024u, 5u, POULSBACK_VIDEO_STRIDE_1024},
    {2048u, 6u, POULSBACK_VIDEO_STRIDE_2048},
    {4096u, 7u, POULSBACK_VIDEO_STRIDE_4096},
};

void *pb_va_table_lookup(void *base, size_t elem_size, uint32_t limit, uint32_t tag, uint32_t id)
{
    uint32_t idx;
    uint8_t *slot;
    struct pb_va_slot_hdr hdr;
    if (!base || (id & PB_VA_ID_TAG_MASK) != tag)
        return NULL;
    idx = id & PB_VA_ID_INDEX_MASK;
    if (idx >= limit)
        return NULL;
    slot = (uint8_t *)base + (size_t)idx * elem_size;
    memcpy(&hdr, slot, sizeof(hdr));
    return (hdr.in_use && hdr.id == id) ? (void *)slot : NULL;
}

void *pb_va_table_alloc(void *base, size_t elem_size, uint32_t limit, uint32_t tag,
                        uint32_t *gen_counter, uint32_t *id_out)
{
    uint32_t idx;
    struct pb_va_slot_hdr hdr;
    if (!base || !gen_counter || !id_out)
        return NULL;
    for (idx = 0; idx < limit; ++idx) {
        uint8_t *slot = (uint8_t *)base + (size_t)idx * elem_size;
        memcpy(&hdr, slot, sizeof(hdr));
        if (!hdr.in_use) {
            const uint32_t gen_max = PB_VA_ID_GEN_MASK >> PB_VA_ID_GEN_SHIFT;
            uint32_t g = (++(*gen_counter)) & gen_max;
            if (!g)
                g = (++(*gen_counter)) & gen_max;
            memset(slot, 0, elem_size);
            hdr.in_use = true;
            hdr.id = tag | (g << PB_VA_ID_GEN_SHIFT) | idx;
            memcpy(slot, &hdr, sizeof(hdr));
            *id_out = hdr.id;
            return slot;
        }
    }
    return NULL;
}

void pb_va_shared_bo_put(struct pb_va_driver *drv, struct pb_va_shared_bo **sb_ptr)
{
    struct pb_va_shared_bo *sb = sb_ptr ? *sb_ptr : NULL;
    if (!sb)
        return;
    *sb_ptr = NULL;
    if (sb->refs > 1u) {
        --sb->refs;
        return;
    }
    /* A 2D job that still holds either keeps its own references. */
    pb_va_bo_free(drv, &sb->view);
    pb_va_bo_free(drv, &sb->bo);
    free(sb);
}

uint32_t pb_va_pick_stride(uint32_t width, uint32_t stride_mask, uint8_t *mode_out)
{
    size_t i;
    if (!width)
        return 0u;
    for (i = 0; i < sizeof(stride_buckets) / sizeof(stride_buckets[0]); ++i) {
        if ((stride_mask & stride_buckets[i].bit) && stride_buckets[i].bytes >= width) {
            if (mode_out)
                *mode_out = stride_buckets[i].mode;
            return stride_buckets[i].bytes;
        }
    }
    return 0u;
}

static struct pb_va_driver *drv_of(VADriverContextP ctx)
{
    return ctx ? (struct pb_va_driver *)ctx->pDriverData : NULL;
}

uint64_t pb_va_time_start(const struct pb_va_driver *drv)
{
    struct timespec t;
    if (!drv || !drv->trace)
        return 0;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

uint64_t pb_va_time_locked(struct pb_va_driver *drv, enum pb_va_time which, uint64_t start)
{
    if (!start)
        return 0;
    const uint64_t ns = pb_va_time_start(drv) - start;
    pb_va_time_record(drv, which, ns);
    return ns;
}

void pb_va_time_record(struct pb_va_driver *drv, enum pb_va_time which, uint64_t ns)
{
    static const uint64_t bin_ms[PB_VA_TIME_BINS - 1u] = {1, 5, 10, 20, 40};
    struct pb_va_time_stat *t = &drv->times[which];
    uint32_t bin = 0;
    while (bin < PB_VA_TIME_BINS - 1u && ns > bin_ms[bin] * UINT64_C(1000000))
        bin++;
    t->count++;
    t->bins[bin]++;
    if (ns > t->max_ns)
        t->max_ns = ns;
}

static void time_entry(VADriverContextP ctx, enum pb_va_time which, uint64_t start)
{
    struct pb_va_driver *drv = drv_of(ctx);
    if (!start || !drv)
        return;
    pthread_mutex_lock(&drv->lock);
    (void)pb_va_time_locked(drv, which, start);
    pthread_mutex_unlock(&drv->lock);
}

static uint32_t profile_cap_bit(VAProfile profile)
{
    switch (profile) {
    case VAProfileMPEG2Simple:
    case VAProfileMPEG2Main:
        return PB_VA_CAP_MPEG2;
    case VAProfileH264ConstrainedBaseline:
    case VAProfileH264Main:
    case VAProfileH264High:
        return PB_VA_CAP_H264;
    case VAProfileVC1Simple:
    case VAProfileVC1Main:
    case VAProfileVC1Advanced:
        return PB_VA_CAP_VC1;
    case VAProfileMPEG4Simple:
    case VAProfileMPEG4AdvancedSimple:
        return PB_VA_CAP_MPEG4;
    default:
        return 0u;
    }
}

uint32_t pb_va_min_width(VAProfile profile)
{
    return profile_cap_bit(profile) == PB_VA_CAP_H264 ? PB_VA_H264_MIN_WIDTH : PB_VA_MIN_WIDTH;
}

static bool profile_enabled(const struct pb_va_driver *drv, VAProfile profile)
{
    if (profile == VAProfileNone)
        return pb_va_vpp_enabled(drv);
    uint32_t bit = profile_cap_bit(profile);
    return bit != 0u && (drv->info.codec_caps & bit) != 0u;
}

static VAStatus validate_profile_entrypoint(struct pb_va_driver *drv, VAProfile profile,
                                            VAEntrypoint entrypoint)
{
    if (!profile_enabled(drv, profile)) {
        ++drv->counters.refused_profile;
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    if (entrypoint != (profile == VAProfileNone ? VAEntrypointVideoProc : VAEntrypointVLD)) {
        ++drv->counters.refused_profile;
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }
    return VA_STATUS_SUCCESS;
}

void pb_va_bo_free(struct pb_va_driver *drv, struct pb_va_bo *bo)
{
    if (bo->handle)
        drv->ops.bo_free(drv->ops.user, drv->drm_fd, bo);
}

static bool pb_va_bo_alloc_zero(struct pb_va_driver *drv, uint32_t size, struct pb_va_bo *out)
{
    if (!drv->ops.bo_alloc(drv->ops.user, drv->drm_fd, size, true, out))
        return false;
    if (out->cpu)
        memset(out->cpu, 0, size);
    return true;
}

bool pb_va_ensure_bo(struct pb_va_driver *drv, struct pb_va_bo *bo, uint32_t need_bytes,
                     struct pb_va_submit_bo *bos, uint32_t *bo_count, bool write)
{
    if (!bo->handle || bo->size < need_bytes) {
        pb_va_bo_free(drv, bo);
        if (!pb_va_bo_alloc_zero(drv, need_bytes, bo))
            return false;
    }
    if (!bos || !bo_count)
        return true;
    return pb_va_bo_list_add(bos, bo_count, PB_VA_SUBMIT_MAX_BOS, bo->handle, write);
}

bool pb_va_ensure_colocated(struct pb_va_driver *drv, struct pb_va_surface *s, uint32_t need_bytes,
                            struct pb_va_submit_bo *bos, uint32_t *bo_count, bool write)
{
    if (s->colocated_bo.size < need_bytes) /* a queued job keeps the view it holds */
        pb_va_bo_free(drv, &s->colocated_view);
    return pb_va_ensure_bo(drv, &s->colocated_bo, need_bytes, bos, bo_count, write);
}

static bool ids_hold(const VABufferID *ids, uint32_t n, VABufferID id)
{
    uint32_t i;
    for (i = 0; i < n; ++i)
        if (ids[i] == id)
            return true;
    return false;
}

/* gst-vaapi destroys every buffer right after vaRenderPicture, but vaEndPicture still reads it. A
 * destroyed buffer that a picture holds stays allocated until no picture holds it. */
static bool context_holds_buffer(struct pb_va_driver *drv, const struct pb_va_context *c,
                                 VABufferID id)
{
    const struct pb_va_buffer *pb;
    if (!c->hdr.in_use || !c->in_picture)
        return false;
    if (id == c->pic_param_buf || id == c->iq_matrix_buf || id == c->bitplane_buf ||
        id == c->last_slice_data_buf || id == c->vpp_pipeline_buf ||
        ids_hold(c->slice_param_bufs, c->slice_pair_count, id) ||
        ids_hold(c->slice_data_bufs, c->slice_pair_count, id))
        return true;
    /* va_vpp.c reads filters[0] at vaEndPicture, under this same check. */
    pb = c->vpp ? pb_va_lookup_buffer(drv, c->vpp_pipeline_buf) : NULL;
    if (pb && pb->type == VAProcPipelineParameterBufferType && !pb->is_gpu_bo && pb->cpu_data &&
        pb->alloc_bytes >= sizeof(VAProcPipelineParameterBuffer)) {
        const VAProcPipelineParameterBuffer *pp =
            (const VAProcPipelineParameterBuffer *)pb->cpu_data;
        return pp->num_filters == 1u && pp->filters && pp->filters[0] == id;
    }
    return false;
}

static bool buffer_held(struct pb_va_driver *drv, VABufferID id)
{
    uint32_t i;
    for (i = 0; i < PB_VA_MAX_CONTEXTS; ++i)
        if (context_holds_buffer(drv, &drv->contexts[i], id))
            return true;
    return false;
}

void pb_va_wait_pic_locked(struct pb_va_driver *drv)
{
    ++drv->active_waiters;
    pthread_cond_wait(&drv->pic_cond, &drv->lock);
    --drv->active_waiters;
    if (drv->terminating && drv->active_waiters == 0u)
        pthread_cond_broadcast(&drv->term_cond);
}

void pb_va_free_released_buffers(struct pb_va_driver *drv)
{
    uint32_t i;
    for (i = 0; drv->pending_buffers && i < PB_VA_MAX_BUFFERS; ++i) {
        struct pb_va_buffer *b = &drv->buffers[i];
        if (b->hdr.in_use && b->destroy_pending && !b->cpu_readers &&
            !buffer_held(drv, b->hdr.id)) {
            --drv->pending_buffers;
            pb_va_destroy_buffer_slot(drv, b);
        }
    }
}

static void end_picture_locked(struct pb_va_driver *drv, struct pb_va_context *c)
{
    c->in_picture = false;
    pb_va_free_released_buffers(drv);
    pthread_cond_broadcast(&drv->pic_cond);
}

static void destroy_context_slot(struct pb_va_driver *drv, struct pb_va_context *c)
{
    uint32_t i;
    bool was_in_pic;
    if (!c->hdr.in_use)
        return;
    drv->counters.unknown_refs += c->unknown_refs;
    drv->counters.missing_refs += c->missing_refs;
    was_in_pic = c->in_picture;
    pb_va_vpp_put(drv, &c->vpp_state);
    pb_va_bo_free(drv, &c->h264_ref_cache_bo);
    pb_va_bo_free(drv, &c->vc1_aux_bo);
    free(c->vc1_vlc);
    pb_va_bo_free(drv, &c->vlc_bo);
    pb_va_bo_free(drv, &c->cmd_bo);
    for (i = 0; i < PB_VA_CMDBUF_RING_LEN; ++i) {
        pb_va_bo_free(drv, &c->bs_ring[i]);
        pb_va_bo_free(drv, &c->vc1_bp_ring[i]);
    }
    memset(c, 0, sizeof(*c));
    if (was_in_pic) {
        pb_va_free_released_buffers(drv);
        pthread_cond_broadcast(&drv->pic_cond);
    }
}

static void destroy_config_slot(struct pb_va_driver *drv, void *obj)
{
    (void)drv;
    memset(obj, 0, sizeof(struct pb_va_config));
}

static void destroy_context_cb(struct pb_va_driver *drv, void *obj)
{
    destroy_context_slot(drv, (struct pb_va_context *)obj);
}

static void destroy_buffer_cb(struct pb_va_driver *drv, void *obj)
{
    pb_va_destroy_buffer_slot(drv, (struct pb_va_buffer *)obj);
}

static void destroy_image_cb(struct pb_va_driver *drv, void *obj)
{
    pb_va_destroy_image_slot(drv, (struct pb_va_image *)obj);
}

struct pb_va_obj_kind {
    uint32_t tag, limit;
    size_t offset, elem_size;
    void (*fn)(struct pb_va_driver *, void *);
};

static const struct pb_va_obj_kind pb_va_obj_kinds[4] = {
    {PB_VA_ID_TAG_CONFIG, PB_VA_MAX_CONFIGS, offsetof(struct pb_va_driver, configs),
     sizeof(struct pb_va_config), destroy_config_slot},
    {PB_VA_ID_TAG_CONTEXT, PB_VA_MAX_CONTEXTS, offsetof(struct pb_va_driver, contexts),
     sizeof(struct pb_va_context), destroy_context_cb},
    {PB_VA_ID_TAG_BUFFER, PB_VA_MAX_BUFFERS, offsetof(struct pb_va_driver, buffers),
     sizeof(struct pb_va_buffer), destroy_buffer_cb},
    {PB_VA_ID_TAG_IMAGE, PB_VA_MAX_IMAGES, offsetof(struct pb_va_driver, images),
     sizeof(struct pb_va_image), destroy_image_cb},
};

VAStatus pb_va_destroy_object(VADriverContextP ctx, uint32_t id, uint32_t tag, VAStatus invalid_st)
{
    struct pb_va_driver *drv = drv_of(ctx);
    VAStatus st = invalid_st;
    size_t i;
    if (!drv)
        return invalid_st;
    pthread_mutex_lock(&drv->lock);
    for (i = 0; i < 4u; ++i) {
        if (pb_va_obj_kinds[i].tag == tag) {
            void *obj =
                pb_va_table_lookup((uint8_t *)drv + pb_va_obj_kinds[i].offset,
                                   pb_va_obj_kinds[i].elem_size, pb_va_obj_kinds[i].limit, tag, id);
            if (obj && tag == PB_VA_ID_TAG_BUFFER) {
                struct pb_va_buffer *b = (struct pb_va_buffer *)obj;
                if (b->destroy_pending)
                    break; /* already destroyed by the client */
                st = VA_STATUS_SUCCESS;
                if (b->cpu_readers || buffer_held(drv, id)) {
                    b->destroy_pending = true;
                    ++drv->pending_buffers;
                    break;
                }
            }
            if (obj) {
                pb_va_obj_kinds[i].fn(drv, obj);
                st = VA_STATUS_SUCCESS;
            }
            break;
        }
    }
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus pb_query_config_profiles(VADriverContextP ctx, VAProfile *profile_list,
                                         int *num_profiles)
{
    static const VAProfile all_profiles[] = {
        VAProfileMPEG2Simple,
        VAProfileMPEG2Main,
        VAProfileH264ConstrainedBaseline,
        VAProfileH264Main,
        VAProfileH264High,
        VAProfileVC1Simple,
        VAProfileVC1Main,
        VAProfileVC1Advanced,
        VAProfileMPEG4Simple,
        VAProfileMPEG4AdvancedSimple,
        VAProfileNone, /* video processing, when the 3D draw exists */
    };
    struct pb_va_driver *drv = drv_of(ctx);
    int n = 0;
    size_t i;
    if (!drv || !num_profiles)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&drv->lock);
    for (i = 0; i < sizeof(all_profiles) / sizeof(all_profiles[0]); ++i) {
        if (profile_enabled(drv, all_profiles[i])) {
            if (profile_list)
                profile_list[n] = all_profiles[i];
            ++n;
        }
    }
    *num_profiles = n;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus pb_query_config_entrypoints(VADriverContextP ctx, VAProfile profile,
                                            VAEntrypoint *entrypoint_list, int *num_entrypoints)
{
    struct pb_va_driver *drv = drv_of(ctx);
    VAStatus st = VA_STATUS_SUCCESS;
    if (!drv || !num_entrypoints)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&drv->lock);
    if (!profile_enabled(drv, profile)) {
        ++drv->counters.refused_profile;
        *num_entrypoints = 0;
        st = VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    } else {
        if (entrypoint_list)
            entrypoint_list[0] = profile == VAProfileNone ? VAEntrypointVideoProc : VAEntrypointVLD;
        *num_entrypoints = 1;
    }
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus pb_get_config_attributes(VADriverContextP ctx, VAProfile profile,
                                         VAEntrypoint entrypoint, VAConfigAttrib *attrib_list,
                                         int num_attribs)
{
    struct pb_va_driver *drv = drv_of(ctx);
    VAStatus st;
    int i;
    if (!drv || (num_attribs > 0 && !attrib_list) || num_attribs < 0)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&drv->lock);
    st = validate_profile_entrypoint(drv, profile, entrypoint);
    if (st == VA_STATUS_SUCCESS) {
        for (i = 0; i < num_attribs; ++i) {
            switch (attrib_list[i].type) {
            case VAConfigAttribRTFormat:
                attrib_list[i].value = VA_RT_FORMAT_YUV420;
                break;
            case VAConfigAttribDecSliceMode:
                attrib_list[i].value =
                    profile == VAProfileNone ? VA_ATTRIB_NOT_SUPPORTED : VA_DEC_SLICE_MODE_NORMAL;
                break;
            case VAConfigAttribMaxPictureWidth:
                attrib_list[i].value = PB_VA_MAX_WIDTH;
                break;
            case VAConfigAttribMaxPictureHeight:
                attrib_list[i].value = PB_VA_MAX_HEIGHT;
                break;
            default:
                attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
                break;
            }
        }
    }
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus pb_create_config(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint,
                                 VAConfigAttrib *attrib_list, int num_attribs,
                                 VAConfigID *config_id)
{
    struct pb_va_driver *drv = drv_of(ctx);
    VAStatus st;
    int a;
    if (!drv || !config_id || num_attribs < 0 || (num_attribs > 0 && !attrib_list))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&drv->lock);
    st = validate_profile_entrypoint(drv, profile, entrypoint);
    if (st != VA_STATUS_SUCCESS)
        goto out;
    for (a = 0; a < num_attribs; ++a) {
        if (attrib_list[a].type == VAConfigAttribRTFormat &&
            !(attrib_list[a].value & VA_RT_FORMAT_YUV420)) {
            ++drv->counters.refused_format;
            st = VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
            goto out;
        }
    }
    {
        struct pb_va_config *cfg =
            (struct pb_va_config *)PB_VA_ALLOC(drv, configs, PB_VA_ID_TAG_CONFIG, config_id);
        if (!cfg) {
            st = VA_STATUS_ERROR_ALLOCATION_FAILED;
            goto out;
        }
        cfg->profile = profile;
        cfg->entrypoint = entrypoint;
    }
out:
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus pb_destroy_config(VADriverContextP ctx, VAConfigID config_id)
{
    return pb_va_destroy_object(ctx, config_id, PB_VA_ID_TAG_CONFIG,
                                VA_STATUS_ERROR_INVALID_CONFIG);
}

static VAStatus pb_query_config_attributes(VADriverContextP ctx, VAConfigID config_id,
                                           VAProfile *profile, VAEntrypoint *entrypoint,
                                           VAConfigAttrib *attrib_list, int *num_attribs)
{
    struct pb_va_driver *drv = drv_of(ctx);
    struct pb_va_config *cfg;
    VAStatus st = VA_STATUS_SUCCESS;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_CONFIG;
    pthread_mutex_lock(&drv->lock);
    cfg = (struct pb_va_config *)PB_VA_LOOKUP(drv, configs, PB_VA_ID_TAG_CONFIG, config_id);
    if (!cfg || !num_attribs) {
        st = VA_STATUS_ERROR_INVALID_CONFIG;
    } else {
        if (profile)
            *profile = cfg->profile;
        if (entrypoint)
            *entrypoint = cfg->entrypoint;
        if (attrib_list) {
            attrib_list[0].type = VAConfigAttribRTFormat;
            attrib_list[0].value = VA_RT_FORMAT_YUV420;
        }
        *num_attribs = 1;
    }
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static bool upload_vlc_words(struct pb_va_driver *drv, const uint16_t *words, uint16_t word_count,
                             struct pb_va_bo *bo_out, uint16_t *bytes_out)
{
    uint32_t bytes = (uint32_t)word_count * 2u;
    uint32_t alloc_bytes = (bytes + 63u) & ~63u;
    uint8_t *dst;
    uint16_t i;
    if (!drv->ops.bo_alloc(drv->ops.user, drv->drm_fd, alloc_bytes, true, bo_out))
        return false;
    dst = (uint8_t *)bo_out->cpu;
    memset(dst, 0, alloc_bytes);
    for (i = 0; i < word_count; ++i) {
        dst[2u * i] = (uint8_t)(words[i] & 0xffu);
        dst[2u * i + 1u] = (uint8_t)(words[i] >> 8);
    }
    *bytes_out = (uint16_t)bytes;
    return true;
}

static bool init_context_codec(struct pb_va_driver *drv, struct pb_va_context *c)
{
    struct msvdx_vlc_table_set ts;
    uint32_t cap = profile_cap_bit(c->profile);
    if (cap == PB_VA_CAP_MPEG2) {
        if (!msvdx_vlc_build_mpeg2(&ts))
            return false;
        pb_va_mpeg2_init_defaults(c);
    } else if (cap == PB_VA_CAP_H264) {
        if (!msvdx_vlc_build_h264(&ts) ||
            !drv->ops.bo_alloc(drv->ops.user, drv->drm_fd, MSVDX_H264_REF_CACHE_BYTES, true,
                               &c->h264_ref_cache_bo))
            return false;
    } else if (cap == PB_VA_CAP_MPEG4) {
        if (!msvdx_vlc_build_mpeg4(&ts))
            return false;
        pb_va_mpeg4_init_defaults(c);
    } else if (cap == PB_VA_CAP_VC1) {
        c->vc1_vlc = (struct msvdx_vc1_vlc_lib *)calloc(1u, sizeof(*c->vc1_vlc));
        if (!c->vc1_vlc || !msvdx_vlc_vc1_build(c->vc1_vlc) ||
            !pb_va_bo_alloc_zero(drv, MSVDX_VC1_AUX_BYTES, &c->vc1_aux_bo))
            return false;
        return upload_vlc_words(drv, c->vc1_vlc->words, c->vc1_vlc->word_count, &c->vlc_bo,
                                &c->vlc_bytes);
    } else {
        return true;
    }
    if (!upload_vlc_words(drv, ts.ram, ts.word_count, &c->vlc_bo, &c->vlc_bytes))
        return false;
    c->vlc_regs = ts.regs;
    return true;
}

/* Takes any size, 0x0 included: the pipeline names its regions. */
static VAStatus create_vpp_context(struct pb_va_driver *drv, VAContextID *context_out)
{
    VAContextID new_id;
    struct pb_va_context *c =
        (struct pb_va_context *)PB_VA_ALLOC(drv, contexts, PB_VA_ID_TAG_CONTEXT, &new_id);
    if (!c)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    c->profile = VAProfileNone;
    c->vpp = true;
    c->target_surface = VA_INVALID_SURFACE;
    c->vpp_pipeline_buf = VA_INVALID_ID;
    c->vpp_state = pb_va_vpp_create();
    if (!c->vpp_state) {
        destroy_context_slot(drv, c);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    *context_out = new_id;
    return VA_STATUS_SUCCESS;
}

static VAStatus pb_create_context(VADriverContextP ctx, VAConfigID config_id, int picture_width,
                                  int picture_height, int flag, VASurfaceID *render_targets,
                                  int num_render_targets, VAContextID *context_out)
{
    struct pb_va_driver *drv = drv_of(ctx);
    struct pb_va_config *cfg;
    struct pb_va_context *c;
    VAContextID new_id;
    VAStatus st = VA_STATUS_SUCCESS;
    uint32_t i;
    (void)flag; /* nothing reads it (VA_PROGRESSIVE); the pictures carry their own structure */
    if (!drv)
        return VA_STATUS_ERROR_INVALID_CONFIG;
    pthread_mutex_lock(&drv->lock);
    cfg = (struct pb_va_config *)PB_VA_LOOKUP(drv, configs, PB_VA_ID_TAG_CONFIG, config_id);
    if (!cfg) {
        st = VA_STATUS_ERROR_INVALID_CONFIG;
        goto out;
    }
    if (!context_out || num_render_targets < 0 || (num_render_targets > 0 && !render_targets)) {
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
        goto out;
    }
    if (cfg->entrypoint == VAEntrypointVideoProc) {
        st = create_vpp_context(drv, context_out);
        goto out;
    }
    /* A player may give the shown width, which ends within the last macroblock. */
    if (picture_width < (int)PB_VA_MIN_WIDTH || picture_width > (int)PB_VA_MAX_WIDTH ||
        (((uint32_t)picture_width + 15u) & ~15u) < pb_va_min_width(cfg->profile) ||
        picture_height < (int)PB_VA_MIN_HEIGHT || picture_height > (int)PB_VA_MAX_HEIGHT) {
        ++drv->counters.refused_dims;
        st = VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
        goto out;
    }
    for (i = 0; i < (uint32_t)num_render_targets; ++i) {
        if (!pb_va_lookup_surface(drv, render_targets[i])) {
            st = VA_STATUS_ERROR_INVALID_SURFACE;
            goto out;
        }
    }
    c = (struct pb_va_context *)PB_VA_ALLOC(drv, contexts, PB_VA_ID_TAG_CONTEXT, &new_id);
    if (!c) {
        st = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }
    c->profile = cfg->profile;
    c->width = (uint32_t)picture_width;
    c->height = (uint32_t)picture_height;
    /* 1..16: unique, and within the 8 bits of a hardware context ID. */
    c->hw_context_id = (new_id & PB_VA_ID_INDEX_MASK) + 1u;
    c->target_surface = VA_INVALID_SURFACE;
    c->pic_param_buf = VA_INVALID_ID;
    c->iq_matrix_buf = VA_INVALID_ID;
    c->bitplane_buf = VA_INVALID_ID;
    c->last_slice_data_buf = VA_INVALID_ID;
    c->cmd_bytes = PB_VA_CMDBUF_MIN_BYTES;
    for (i = 0; i < PB_VA_CMDBUF_RING_LEN; ++i)
        c->cmd_ring_surface[i] = VA_INVALID_SURFACE;
    /* Write-back memory: the writer reads its words back, and only the kernel reads the BO (it
     * repacks the commands for MSVDX). */
    if (!drv->ops.bo_alloc(drv->ops.user, drv->drm_fd, c->cmd_bytes, false, &c->cmd_bo)) {
        destroy_context_slot(drv, c);
        st = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }
    if (!init_context_codec(drv, c)) {
        destroy_context_slot(drv, c);
        st = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }
    *context_out = new_id;
out:
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus pb_destroy_context(VADriverContextP ctx, VAContextID context_id)
{
    return pb_va_destroy_object(ctx, context_id, PB_VA_ID_TAG_CONTEXT,
                                VA_STATUS_ERROR_INVALID_CONTEXT);
}

static struct pb_va_context *lookup_context_locked(struct pb_va_driver *drv, VAContextID id)
{
    return (struct pb_va_context *)PB_VA_LOOKUP(drv, contexts, PB_VA_ID_TAG_CONTEXT, id);
}

static const void *get_cpu_buf(struct pb_va_driver *drv, VABufferID id, size_t min_bytes)
{
    struct pb_va_buffer *b = pb_va_lookup_buffer(drv, id);
    if (!b || b->is_gpu_bo || !b->cpu_data || b->elem_size < min_bytes)
        return NULL;
    return b->cpu_data;
}

bool pb_va_bo_list_add(struct pb_va_submit_bo *list, uint32_t *count, uint32_t cap, uint32_t handle,
                       bool write)
{
    uint32_t i;
    if (!handle)
        return false;
    for (i = 0; i < *count; ++i) {
        if (list[i].handle == handle) {
            if (write)
                list[i].write = true;
            return true;
        }
    }
    if (*count >= cap)
        return false;
    list[*count].handle = handle;
    list[*count].write = write;
    ++(*count);
    return true;
}

static bool ensure_bs_ring_slot(struct pb_va_driver *drv, struct pb_va_bo *bo, uint32_t need)
{
    uint32_t cap;
    if (bo->handle && bo->size >= need)
        return true;
    if (need > PB_VA_BS_RING_MAX_BYTES)
        return false;
    cap = bo->size ? bo->size : PB_VA_BS_RING_INIT_BYTES;
    while (cap < need) {
        if (cap >= PB_VA_BS_RING_MAX_BYTES / 2u) {
            cap = PB_VA_BS_RING_MAX_BYTES;
            break;
        }
        cap *= 2u;
    }
    pb_va_bo_free(drv, bo);
    return drv->ops.bo_alloc(drv->ops.user, drv->drm_fd, cap, true, bo);
}

/* SRC NULL only places LEN bytes: an earlier submission of the picture copied them there. */
static bool stage_bs_bytes(struct pb_va_bo *bs_bo, uint32_t *off, const uint8_t *src, uint32_t len,
                           uint32_t *gpu_va_out)
{
    uint32_t cur = *off;
    uint32_t aligned = (len + 63u) & ~63u;
    uint8_t *dst;
    if (!aligned || aligned > bs_bo->size || cur > bs_bo->size - aligned ||
        bs_bo->size - (cur + aligned) < 64u)
        return false;
    dst = (uint8_t *)bs_bo->cpu + cur;
    if (src) {
        memcpy(dst, src, len);
        if (aligned > len)
            memset(dst + len, 0, aligned - len);
    }
    *off = cur + aligned;
    *gpu_va_out = bs_bo->gpu_va + cur;
    return true;
}

static bool slice_pair_buffers(struct pb_va_driver *drv, const struct pb_va_context *c, uint32_t p,
                               size_t slice_param_size, struct pb_va_buffer **sp_out,
                               struct pb_va_buffer **sd_out)
{
    struct pb_va_buffer *sp = pb_va_lookup_buffer(drv, c->slice_param_bufs[p]);
    struct pb_va_buffer *sd = pb_va_lookup_buffer(drv, c->slice_data_bufs[p]);
    if (!sp || sp->is_gpu_bo || !sp->cpu_data || sp->elem_size < slice_param_size || !sd ||
        sd->is_gpu_bo || !sd->cpu_data)
        return false;
    *sp_out = sp;
    *sd_out = sd;
    return true;
}

static const VASliceParameterBufferBase *
slice_elem_checked(const struct pb_va_buffer *sp, const struct pb_va_buffer *sd, uint32_t elem)
{
    const VASliceParameterBufferBase *base =
        (const VASliceParameterBufferBase *)(sp->cpu_data + (size_t)elem * sp->elem_size);
    if (!base->slice_data_size || base->slice_data_offset > sd->alloc_bytes ||
        base->slice_data_size > sd->alloc_bytes - base->slice_data_offset)
        return NULL;
    return base;
}

bool pb_va_visit_slice_params(const struct pb_va_pic_job *job, size_t slice_param_size,
                              void (*visit)(void *arg, const void *slice_param), void *arg)
{
    uint32_t p, e;
    for (p = 0; p < job->ctx->slice_pair_count; ++p) {
        struct pb_va_buffer *sp = NULL, *sd = NULL;
        if (!slice_pair_buffers(job->drv, job->ctx, p, slice_param_size, &sp, &sd))
            return false;
        for (e = 0; e < sp->num_elements; ++e)
            visit(arg, sp->cpu_data + (size_t)e * sp->elem_size);
    }
    return true;
}

static VAStatus measure_picture_bs(struct pb_va_driver *drv, const struct pb_va_context *c,
                                   size_t slice_param_size, uint32_t *need_out)
{
    uint64_t need = 64u;
    uint32_t p;
    if (c->bitplane_buf != VA_INVALID_ID) {
        struct pb_va_buffer *bp = pb_va_lookup_buffer(drv, c->bitplane_buf);
        if (!bp || bp->is_gpu_bo || !bp->cpu_data || !bp->alloc_bytes)
            return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    for (p = 0; p < c->slice_pair_count; ++p) {
        struct pb_va_buffer *sp_buf = NULL, *sd_buf = NULL;
        uint32_t e;
        if (!slice_pair_buffers(drv, c, p, slice_param_size, &sp_buf, &sd_buf))
            return VA_STATUS_ERROR_INVALID_BUFFER;
        for (e = 0; e < sp_buf->num_elements; ++e) {
            const VASliceParameterBufferBase *base = slice_elem_checked(sp_buf, sd_buf, e);
            if (!base)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            need += ((uint64_t)base->slice_data_size + 63u) & ~UINT64_C(63);
            if (need > PB_VA_BS_RING_MAX_BYTES)
                return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
    }
    *need_out = (uint32_t)need;
    return VA_STATUS_SUCCESS;
}

/* Control words take 3/4 of the command BO, LLDMA descriptors and render messages 1/8 each. */
static void cmd_layout(uint32_t bytes, uint32_t max_msgs, struct msvdx_cmd_layout *lay)
{
    uint32_t eighth = bytes / 8u;
    lay->cmd_bytes = eighth * 6u;
    lay->lldma_offset = eighth * 6u;
    lay->lldma_count = eighth / MSVDX_LLDMA_DESC_BYTES;
    lay->msg_offset = eighth * 7u;
    lay->msg_cap = eighth / MSVDX_RENDER_BYTES;
    if (lay->msg_cap > PB_VA_CMDBUF_MSG_CAP)
        lay->msg_cap = PB_VA_CMDBUF_MSG_CAP;
    if (lay->msg_cap > max_msgs)
        lay->msg_cap = max_msgs;
}

/* The BO can be replaced at once: the kernel copied the last picture's commands inside its submit
 * ioctl. */
static bool ensure_cmd_bo(struct pb_va_driver *drv, struct pb_va_context *c)
{
    struct pb_va_bo *bo = &c->cmd_bo;
    if (bo->handle && bo->size >= c->cmd_bytes)
        return true;
    pb_va_bo_free(drv, bo);
    return drv->ops.bo_alloc(drv->ops.user, drv->drm_fd, c->cmd_bytes, false, bo);
}

static bool init_pic_job(struct pb_va_driver *drv, struct pb_va_context *c,
                         struct pb_va_surface *target, uint32_t bs_need, struct pb_va_pic_job *job)
{
    uint32_t slot = c->cmd_ring_idx % PB_VA_CMDBUF_RING_LEN;
    struct pb_va_bo *cmd_bo = &c->cmd_bo;
    struct pb_va_bo *bs_bo = &c->bs_ring[slot];
    struct msvdx_cmd_layout lay;
    if (!ensure_cmd_bo(drv, c) || !cmd_bo->cpu)
        return false;
    if (!ensure_bs_ring_slot(drv, bs_bo, bs_need) || !bs_bo->cpu)
        return false;
    memset(job, 0, sizeof(*job));
    cmd_layout(cmd_bo->size, drv->info.max_msgs, &lay);
    lay.base = (uint8_t *)cmd_bo->cpu;
    lay.gpu_va = cmd_bo->gpu_va;
    if (!msvdx_cmd_init(&job->w, &lay))
        return false;
    if (!pb_va_bo_list_add(job->bos, &job->bo_count, PB_VA_SUBMIT_MAX_BOS, cmd_bo->handle, false) ||
        !pb_va_bo_list_add(job->bos, &job->bo_count, PB_VA_SUBMIT_MAX_BOS, bs_bo->handle, false) ||
        !pb_va_bo_list_add(job->bos, &job->bo_count, PB_VA_SUBMIT_MAX_BOS, target->bo.handle, true))
        return false;
    if (c->vlc_bo.handle &&
        !pb_va_bo_list_add(job->bos, &job->bo_count, PB_VA_SUBMIT_MAX_BOS, c->vlc_bo.handle, false))
        return false;
    if (c->bitplane_buf != VA_INVALID_ID) {
        struct pb_va_buffer *bp = pb_va_lookup_buffer(drv, c->bitplane_buf);
        if (!bp || bp->is_gpu_bo || !bp->cpu_data || !bp->alloc_bytes)
            return false;
        job->vc1_bp_data = bp->cpu_data;
        job->vc1_bp_bytes = bp->alloc_bytes;
    }
    job->drv = drv;
    job->ctx = c;
    job->target = target;
    job->cmd_bo = cmd_bo;
    job->bs_bo = bs_bo;
    job->ring_slot = slot;
    return true;
}

bool pb_va_emit_reg_pairs(struct msvdx_cmd_writer *w, const struct pb_va_reg_pair *pairs,
                          uint32_t count)
{
    uint32_t i;
    if (!msvdx_cmd_reg_begin(w, 0u))
        return false;
    for (i = 0; i < count; ++i)
        if (!msvdx_cmd_reg_put(w, pairs[i].reg, pairs[i].val))
            return false;
    return msvdx_cmd_reg_end(w);
}

bool pb_va_emit_rendec_words(struct msvdx_cmd_writer *w, uint32_t dest_reg, const uint32_t *words,
                             uint32_t count)
{
    uint32_t i;
    if (!msvdx_cmd_rendec_chunk_begin(w, dest_reg))
        return false;
    for (i = 0; i < count; ++i)
        if (!msvdx_cmd_rendec_put(w, words[i]))
            return false;
    return msvdx_cmd_rendec_chunk_end(w);
}

bool pb_va_emit_vlc_regs(struct msvdx_cmd_writer *w, const struct msvdx_vlc_regs *regs)
{
    uint32_t i;
    if (!msvdx_cmd_reg_begin(w, 0u))
        return false;
    for (i = 0; i < regs->addr_count; ++i)
        if (!msvdx_cmd_reg_put(w, MSVDX_FE_VEC_REG(MSVDX_VEC_VLC_ADDR0 + i * 4u), regs->addr[i]))
            return false;
    for (i = 0; i < regs->width_count; ++i)
        if (!msvdx_cmd_reg_put(w, MSVDX_FE_VEC_REG(MSVDX_VEC_VLC_WIDTH0 + i * 4u), regs->width[i]))
            return false;
    for (i = 0; i < regs->opcode_count; ++i)
        if (!msvdx_cmd_reg_put(w, MSVDX_FE_VEC_REG(MSVDX_VEC_VLC_OPCODE0 + i * 4u),
                               regs->opcode[i]))
            return false;
    return msvdx_cmd_reg_end(w);
}

bool pb_va_emit_vlc_upload(struct msvdx_cmd_writer *w, const struct pb_va_context *c,
                           bool cond_skip)
{
    if (cond_skip && !msvdx_cmd_skip_begin(w, MSVDX_SKIP_SAME_CONTEXT))
        return false;
    if (!pb_va_emit_vlc_regs(w, &c->vlc_regs) ||
        !msvdx_cmd_lldma_build(w, MSVDX_LLDMA_VLC_TABLE, c->vlc_bo.gpu_va, c->vlc_bytes, 0u, true,
                               NULL))
        return false;
    return !cond_skip || msvdx_cmd_skip_end(w);
}

/* The kernel validator refuses a job that leaves an address register unwritten, as it may keep an
 * earlier job's value (hypothesis HW-MSVDX-H001). None may be 0, so the registers this codec does
 * not use point at the target, which the job lists for writing. */
bool pb_va_emit_addr_defaults(struct pb_va_pic_job *job)
{
    const struct pb_va_surface *t = job->target;
    uint32_t y = t->bo.gpu_va, uv = t->bo.gpu_va + t->chroma_offset, i;
    struct msvdx_cmd_writer *w = &job->w;
    if (job->addr_defaults_done)
        return true;
    job->addr_defaults_done = true;
    if (!msvdx_cmd_rendec_begin(w) ||
        !msvdx_cmd_rendec_chunk_begin(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_AUX_MSB_BASE)) ||
        !msvdx_cmd_rendec_put(w, y) ||
        !msvdx_cmd_rendec_put(w, job->intra_va ? job->intra_va : y) ||
        !msvdx_cmd_rendec_chunk_end(w) ||
        !msvdx_cmd_rendec_chunk_begin(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_RANGE_MAP_Y_BASE)) ||
        !msvdx_cmd_rendec_put(w, y) || !msvdx_cmd_rendec_put(w, uv) ||
        !msvdx_cmd_rendec_chunk_end(w) ||
        !msvdx_cmd_rendec_chunk_begin(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_REF_PIC_BASES)))
        return false;
    for (i = 0; i < 16u; ++i)
        if (!msvdx_cmd_rendec_put(w, y) || !msvdx_cmd_rendec_put(w, uv))
            return false;
    if (!msvdx_cmd_rendec_chunk_end(w))
        return false;
    if (job->col_ref_reg &&
        (!msvdx_cmd_rendec_chunk_begin(w, job->col_ref_reg) ||
         !msvdx_cmd_rendec_put(w, t->colocated_bo.gpu_va) || !msvdx_cmd_rendec_chunk_end(w)))
        return false;
    return msvdx_cmd_rendec_end(w);
}

bool pb_va_begin_slice_std(struct pb_va_pic_job *job, uint32_t slice_params, uint32_t save_va,
                           uint32_t restore_va, uint32_t bs_va, uint32_t bs_size, uint32_t bit_off,
                           uint32_t sr_flags, bool cond_skip)
{
    /* The macroblocks must start inside the slice's data. */
    if (bit_off / 8u >= bs_size)
        return false;
    return msvdx_cmd_begin_slice(&job->w, 0u, slice_params, save_va, restore_va) &&
           pb_va_emit_addr_defaults(job) && pb_va_emit_vlc_upload(&job->w, job->ctx, cond_skip) &&
           msvdx_cmd_bitstream_begin(&job->w, bs_va, bs_size, bit_off, sr_flags);
}

bool pb_va_emit_iq_ram(struct msvdx_cmd_writer *w, const uint8_t non_intra[64],
                       const uint8_t intra[64])
{
    return msvdx_cmd_rendec_begin(w) && msvdx_cmd_rendec_chunk_begin(w, MSVDX_VEC_IQRAM_OFF) &&
           msvdx_cmd_rendec_put_bytes(w, non_intra, 64u) &&
           msvdx_cmd_rendec_put_bytes(w, intra, 64u) && msvdx_cmd_rendec_chunk_end(w) &&
           msvdx_cmd_rendec_end(w);
}

bool pb_va_emit_display_prefix(struct msvdx_cmd_writer *w, uint32_t disp_size, uint32_t coded_size,
                               uint32_t op_mode, const struct pb_va_surface *target)
{
    return msvdx_cmd_rendec_chunk_begin(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_DISPLAY_PIC_SIZE)) &&
           msvdx_cmd_rendec_put(w, disp_size) && msvdx_cmd_rendec_put(w, coded_size) &&
           msvdx_cmd_rendec_put(w, op_mode) && msvdx_cmd_rendec_put(w, target->bo.gpu_va) &&
           msvdx_cmd_rendec_put(w, target->bo.gpu_va + target->chroma_offset);
}

/* Builds slices [first, first + limit) of the picture into job. A slice keeps its offset in the
 * bitstream BO across the picture's submissions, as MSVDX may still read an earlier one's.
 * *next_out is the index after the last slice built, *done_out whether it ended the picture. On
 * failure job->w.full means only that the command layout was too small, and *fit_out is the number
 * of slices it held. */
static VAStatus build_codec_picture(struct pb_va_driver *drv, struct pb_va_context *c,
                                    struct pb_va_surface *target,
                                    const struct pb_va_codec_ops *codec, const void *pic,
                                    const void *iq, uint32_t bs_need, uint32_t first,
                                    uint32_t limit, struct pb_va_pic_job *job, void *state_buf,
                                    uint32_t *msg_count_out, uint32_t *next_out, bool *done_out,
                                    uint32_t *fit_out)
{
    uint32_t p, slice_idx = 0, msg_count, bs_off = 0u;
    bool split_pending = false;
    VAStatus va_st;

    memset(job, 0, sizeof(*job));
    *fit_out = 0u;
    if (!init_pic_job(drv, c, target, bs_need, job)) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    job->first_slice = first;
    memset(state_buf, 0, PB_VA_CODEC_STATE_BYTES);
    va_st = codec->prepare_picture(job, pic, iq, state_buf);
    if (va_st != VA_STATUS_SUCCESS)
        return va_st;

    for (p = 0; p < c->slice_pair_count; ++p) {
        struct pb_va_buffer *sp_buf = NULL, *sd_buf = NULL;
        uint32_t e;
        if (!slice_pair_buffers(drv, c, p, codec->slice_param_size, &sp_buf, &sd_buf)) {
            ++drv->counters.refused_op;
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        for (e = 0; e < sp_buf->num_elements; ++e) {
            const VASliceParameterBufferBase *base = slice_elem_checked(sp_buf, sd_buf, e);
            const bool built = slice_idx >= first;
            uint32_t flag, bs_va = 0u;
            if (built && slice_idx - first == limit && !split_pending) {
                *done_out = false;
                goto finalize;
            }
            if (!base || !stage_bs_bytes(job->bs_bo, &bs_off,
                                         built ? sd_buf->cpu_data + base->slice_data_offset : NULL,
                                         base->slice_data_size, &bs_va)) {
                ++drv->counters.refused_op;
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            flag = base->slice_data_flag;
            job->slice_data = sd_buf->cpu_data + base->slice_data_offset;
            if (flag == VA_SLICE_DATA_FLAG_ALL || flag == VA_SLICE_DATA_FLAG_BEGIN) {
                if (split_pending) {
                    ++drv->counters.refused_op;
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                if (built &&
                    !codec->begin_slice(job, state_buf, base, bs_va, base->slice_data_size)) {
                    if (job->w.full) {
                        *fit_out = slice_idx - first;
                        return VA_STATUS_ERROR_ALLOCATION_FAILED;
                    }
                    if (job->refusal != VA_STATUS_SUCCESS)
                        return job->refusal; /* counted by the codec */
                    ++drv->counters.refused_op;
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                split_pending = (flag == VA_SLICE_DATA_FLAG_BEGIN);
            } else if (flag == VA_SLICE_DATA_FLAG_MIDDLE || flag == VA_SLICE_DATA_FLAG_END) {
                if (!split_pending ||
                    (built && !msvdx_cmd_bitstream_chain(&job->w, bs_va, base->slice_data_size))) {
                    if (job->w.full) {
                        *fit_out = slice_idx - first;
                        return VA_STATUS_ERROR_ALLOCATION_FAILED;
                    }
                    ++drv->counters.refused_op;
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
            } else {
                ++drv->counters.refused_op;
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            if (flag == VA_SLICE_DATA_FLAG_ALL || flag == VA_SLICE_DATA_FLAG_END) {
                if (built && !codec->end_slice(job, state_buf, base, slice_idx)) {
                    if (job->w.full) {
                        *fit_out = slice_idx - first;
                        return VA_STATUS_ERROR_ALLOCATION_FAILED;
                    }
                    ++drv->counters.refused_op;
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                ++slice_idx;
                split_pending = false;
            }
        }
    }
    if (split_pending) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    *done_out = true;
    memset((uint8_t *)job->bs_bo->cpu + bs_off, 0, 64u);
finalize:
    msg_count = msvdx_cmd_finalize_picture(&job->w, first == 0u);
    if (!msg_count) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    *msg_count_out = msg_count;
    *next_out = slice_idx;
    return VA_STATUS_SUCCESS;
}

static VAStatus run_codec_picture(struct pb_va_driver *drv, struct pb_va_context *c,
                                  struct pb_va_surface *target, const struct pb_va_codec_ops *codec)
{
    const void *pic = get_cpu_buf(drv, c->pic_param_buf, codec->pic_param_size);
    const void *iq = NULL;
    struct pb_va_pic_job job;
    uint64_t state_buf[PB_VA_CODEC_STATE_BYTES / sizeof(uint64_t)];
    uint32_t msg_count = 0u, bs_need = 0u, first, limit, parts = 0u;
    /* The kernel's max_cmd_bytes in whole pages, at most PB_VA_CMDBUF_MAX_BYTES. */
    const uint32_t cmd_pages = drv->info.max_cmd_bytes & ~4095u;
    const uint32_t cmd_max =
        cmd_pages > PB_VA_CMDBUF_MAX_BYTES ? PB_VA_CMDBUF_MAX_BYTES : cmd_pages;
    const uint32_t missing_refs = c->missing_refs;
    bool sent = false, checked = false;
    struct pb_va_submit req;
    VAStatus va_st;
    int rc;

    if (!pic || !c->slice_pair_count) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (c->iq_matrix_buf != VA_INVALID_ID && codec->iq_matrix_size) {
        iq = get_cpu_buf(drv, c->iq_matrix_buf, codec->iq_matrix_size);
        if (!iq) {
            ++drv->counters.refused_op;
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
    }
    va_st = measure_picture_bs(drv, c, codec->slice_param_size, &bs_need);
    if (va_st != VA_STATUS_SUCCESS) {
        ++drv->counters.refused_op;
        return va_st;
    }
    /* A picture too large for one submission goes in several, split between slices. All are built
     * once before the first is sent, so a refusal anywhere leaves the picture unsubmitted
     * (docs/internals/video/va-driver.md, "Submission and validation"). */
    for (first = 0u, limit = UINT32_MAX;;) {
        const uint32_t refused = drv->counters.refused_op, missing = c->missing_refs;
        uint32_t next = 0u, fit = 0u;
        bool done = false;
        va_st = build_codec_picture(drv, c, target, codec, pic, iq, bs_need, first, limit, &job,
                                    state_buf, &msg_count, &next, &done, &fit);
        if (va_st != VA_STATUS_SUCCESS) {
            if (!job.w.full || (c->cmd_bytes >= cmd_max && !fit))
                break;
            /* A layout that is too small is no refusal: double the command BO, and at its largest
             * submit the slices that fit. The next build counts these slices again. */
            drv->counters.refused_op = refused;
            c->missing_refs = missing;
            if (c->cmd_bytes < cmd_max) {
                c->cmd_bytes = c->cmd_bytes < cmd_max / 2u ? c->cmd_bytes * 2u : cmd_max;
                ++drv->counters.cmdbuf_grows;
            } else {
                limit = fit;
            }
            continue;
        }
        if (!checked) {
            if (!done) { /* a split picture: build the rest before anything is sent */
                first = next;
                continue;
            }
            checked = true;
            if (first) { /* built through: rebuild from the first slice, now sending */
                first = 0u;
                limit = UINT32_MAX;
                c->missing_refs = missing_refs;
                continue;
            }
        }
        req.context_id = c->hw_context_id;
        req.cmd_bo_handle = job.cmd_bo->handle;
        req.msg_offset = job.w.layout.msg_offset;
        req.msg_count = msg_count;
        req.msg_bytes = msg_count * MSVDX_RENDER_BYTES;
        req.bos = job.bos;
        req.bo_count = job.bo_count;
        req.out_syncobj = target->syncobj;
        rc = drv->ops.submit(drv->ops.user, drv->drm_fd, &req);
        if (rc != 0) {
            ++drv->counters.refused_op;
            va_st = VA_STATUS_ERROR_OPERATION_FAILED;
            break;
        }
        ++target->submit_seq;
        target->submitted = true;
        target->picture_incomplete = true;
        sent = true;
        if (!parts)
            target->part_count = 0u;
        /* The next submission replaces the target's fence, so this part's moves into its own
         * syncobj. */
        if (!done && pb_va_surface_add_part(drv, target, target->syncobj) != 0) {
            ++drv->counters.refused_op;
            va_st = VA_STATUS_ERROR_OPERATION_FAILED;
            break;
        }
        ++parts;
        target->picture_incomplete = !done;
        if (done)
            break;
        ++drv->counters.picture_splits;
        first = next;
    }
    if (sent) { /* the ring slot holds bitstream a submission reads */
        c->cmd_ring_surface[c->cmd_ring_idx % PB_VA_CMDBUF_RING_LEN] = c->target_surface;
        c->cmd_ring_idx = (c->cmd_ring_idx + 1u) % PB_VA_CMDBUF_RING_LEN;
    }
    if (va_st != VA_STATUS_SUCCESS) {
        /* After a sent submission picture_incomplete stays set. With none sent, it is set as well
         * when the surface still holds an earlier picture's fence: sync then reports this failure
         * after that fence. */
        if (va_st == VA_STATUS_ERROR_OPERATION_FAILED) {
            target->last_failed = true;
            if (!sent && target->submitted)
                target->picture_incomplete = true;
        }
        return va_st;
    }
    if (codec == &pb_va_vc1_ops)
        pb_va_vc1_commit_picture(c, target, state_buf);
    target->last_failed = false;
    ++drv->counters.pictures_submitted;
    return VA_STATUS_SUCCESS;
}

static VAStatus begin_picture(VADriverContextP ctx, VAContextID context_id,
                              VASurfaceID render_target)
{
    struct pb_va_driver *drv = drv_of(ctx);
    struct pb_va_context *c;
    VAStatus st = VA_STATUS_SUCCESS;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    pthread_mutex_lock(&drv->lock);
    c = lookup_context_locked(drv, context_id);
    while (!drv->terminating && c && c->in_picture &&
           !pthread_equal(c->pic_owner, pthread_self())) {
        pb_va_wait_pic_locked(drv);
        c = lookup_context_locked(drv, context_id);
    }
    if (drv->terminating || !c) {
        st = VA_STATUS_ERROR_INVALID_CONTEXT;
        goto out;
    }
    if (!pb_va_lookup_surface(drv, render_target)) {
        st = VA_STATUS_ERROR_INVALID_SURFACE;
        goto out;
    }
    c->in_picture = true;
    c->pic_owner = pthread_self();
    c->target_surface = render_target;
    c->pic_param_buf = VA_INVALID_ID;
    c->iq_matrix_buf = VA_INVALID_ID;
    c->bitplane_buf = VA_INVALID_ID;
    c->slice_pair_count = 0u;
    c->slice_pending_start = 0u;
    c->last_slice_data_buf = VA_INVALID_ID;
    c->vpp_pipeline_buf = VA_INVALID_ID;
    pb_va_free_released_buffers(drv); /* a picture begun again without an end drops what it held */
out:
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus render_picture(VADriverContextP ctx, VAContextID context_id, VABufferID *buffers,
                               int num_buffers)
{
    struct pb_va_driver *drv = drv_of(ctx);
    struct pb_va_context *c;
    VAStatus st = VA_STATUS_SUCCESS;
    int i;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    pthread_mutex_lock(&drv->lock);
    c = lookup_context_locked(drv, context_id);
    if (!c) {
        st = VA_STATUS_ERROR_INVALID_CONTEXT;
        goto out;
    }
    if (!c->in_picture || !pthread_equal(c->pic_owner, pthread_self()) || num_buffers < 0 ||
        (num_buffers > 0 && !buffers)) {
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
        goto out;
    }
    for (i = 0; i < num_buffers; ++i) {
        struct pb_va_buffer *b = pb_va_lookup_buffer(drv, buffers[i]);
        if (!b || b->destroy_pending) {
            st = VA_STATUS_ERROR_INVALID_BUFFER;
            goto out;
        }
        if (c->vpp) {
            /* The pipeline names its filter buffers, so they need no slot here. */
            if (b->type == VAProcPipelineParameterBufferType)
                c->vpp_pipeline_buf = buffers[i];
            else if (b->type != VAProcFilterParameterBufferType) {
                ++drv->counters.refused_op;
                st = VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
                goto out;
            }
            continue;
        }
        switch (b->type) {
        case VAPictureParameterBufferType:
            c->pic_param_buf = buffers[i];
            break;
        case VAIQMatrixBufferType:
            c->iq_matrix_buf = buffers[i];
            break;
        case VABitPlaneBufferType:
            c->bitplane_buf = buffers[i];
            break;
        case VASliceParameterBufferType:
            if (c->slice_pair_count >= PB_VA_MAX_SLICE_BUFS) {
                ++drv->counters.refused_op;
                st = VA_STATUS_ERROR_ALLOCATION_FAILED;
                goto out;
            }
            c->slice_param_bufs[c->slice_pair_count] = buffers[i];
            c->slice_data_bufs[c->slice_pair_count] = c->last_slice_data_buf;
            ++c->slice_pair_count;
            /* A leading SliceData binds to this one SliceParameter only: in
             * [SD0, SP0, SP1, SD1], SP1 waits for SD1. */
            if (c->last_slice_data_buf != VA_INVALID_ID) {
                c->slice_pending_start = c->slice_pair_count;
                c->last_slice_data_buf = VA_INVALID_ID;
            }
            break;
        case VASliceDataBufferType: {
            uint32_t k;
            if (c->slice_pending_start < c->slice_pair_count) {
                for (k = c->slice_pending_start; k < c->slice_pair_count; ++k)
                    c->slice_data_bufs[k] = buffers[i];
                c->slice_pending_start = c->slice_pair_count;
                c->last_slice_data_buf = VA_INVALID_ID;
            } else {
                c->last_slice_data_buf = buffers[i];
            }
            break;
        }
        default:
            ++drv->counters.refused_op;
            st = VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
            goto out;
        }
    }
out:
    pthread_mutex_unlock(&drv->lock);
    return st;
}

/* Whether a view error ends the 2D route for skipped pictures; the others pass, like capacity. */
static bool skip_2d_missing(int rc)
{
    return rc && rc != -EBUSY && rc != -ENOSPC && rc != -ENOMEM && rc != -EINTR && rc != -EAGAIN;
}

/* Queues a skipped picture's copy (docs/internals/video/va-driver.md, "VC-1 skipped pictures").
 * COL_VIEW is COL's 2D view. 0: queued and fenced. 1: not queued, for lack of a 2D route: the CPU
 * copies. <0: maybe queued, or FWD's fences not kept (the picture counts as failed). */
static int vc1_skip_copy_2d(struct pb_va_driver *drv, struct pb_va_surface *target,
                            struct pb_va_surface *fwd, struct pb_va_bo *col,
                            struct pb_va_bo *col_view)
{
    const struct pb_va_ops *ops = &drv->ops;
    struct pb_va_copy_2d copy;
    int rc;
    if (drv->skip_2d_off)
        return 1;
    if (!ops->bo_view_2d || !ops->context_2d_create || !ops->copy_2d) {
        drv->skip_2d_off = true;
        return 1;
    }
    if ((rc = pb_va_shared_view(drv, target->shared_bo)) ||
        (rc = pb_va_shared_view(drv, fwd->shared_bo))) {
        drv->skip_2d_off |= skip_2d_missing(rc);
        return 1;
    }
    if (!drv->ctx_2d && !(drv->ctx_2d = ops->context_2d_create(ops->user, drv->drm_fd)))
        return 1; /* a refused context reads as none: tried again at the next one */
    copy = (struct pb_va_copy_2d){.src = fwd->shared_bo->view.handle,
                                  .dst = target->shared_bo->view.handle,
                                  .stride = target->stride,
                                  .chroma_offset = target->chroma_offset,
                                  .width = target->stride,
                                  .height = target->chroma_offset / target->stride};
    if (fwd->colocated_bo.handle) {
        const uint32_t bytes = fwd->colocated_bo.size;
        if (bytes % PB_VA_COPY_2D_LINEAR_STRIDE)
            return 1;
        if ((!fwd->colocated_view.handle &&
             (rc = ops->bo_view_2d(ops->user, drv->drm_fd, fwd->colocated_bo.handle, bytes,
                                   &fwd->colocated_view))) ||
            (!col_view->handle &&
             (rc = ops->bo_view_2d(ops->user, drv->drm_fd, col->handle, col->size, col_view)))) {
            drv->skip_2d_off |= skip_2d_missing(rc);
            return 1;
        }
        copy.linear_src = fwd->colocated_view.handle;
        copy.linear_dst = col_view->handle;
        copy.linear_rows = bytes / PB_VA_COPY_2D_LINEAR_STRIDE;
    }
    rc = ops->copy_2d(ops->user, drv->drm_fd, drv->ctx_2d, target->syncobj, &copy);
    if (pb_va_submit_not_queued(rc)) {
        drv->skip_2d_off |= rc == -EOPNOTSUPP || rc == -ENODEV;
        return 1;
    }
    if (rc)
        return rc;
    ++drv->counters.vc1_skip_2d;
    /* TARGET's earlier picture was synced (end_picture): its parts are spent. */
    target->part_count = 0u;
    if (fwd->submitted) {
        for (uint32_t i = 0; i < fwd->part_count; ++i)
            if ((rc = pb_va_surface_add_part(drv, target, fwd->part_syncobjs[i])) != 0)
                return rc;
        if ((rc = pb_va_surface_add_part(drv, target, fwd->syncobj)) != 0)
            return rc;
    }
    return 0;
}

/* Copies under drv->lock, so no new local submission can use either mapping after the waits. PRIME
 * users must finish external use before they resubmit a surface to VA. */
static VAStatus vc1_skip_copy_cpu(struct pb_va_driver *drv, struct pb_va_surface *target,
                                  struct pb_va_surface *fwd, struct pb_va_bo *col)
{
    struct pb_va_submit_bo waits[4];
    struct pb_va_info info;
    uint32_t count = 0u;
    int rc;
    if (!target->bo.cpu || !fwd->bo.cpu || (fwd->colocated_bo.handle && !fwd->colocated_bo.cpu) ||
        (fwd->colocated_bo.handle && !col->cpu))
        return VA_STATUS_ERROR_INVALID_SURFACE;
    waits[count++] = (struct pb_va_submit_bo){fwd->bo.handle, false};
    waits[count++] = (struct pb_va_submit_bo){target->bo.handle, true};
    if (fwd->colocated_bo.handle) {
        waits[count++] = (struct pb_va_submit_bo){fwd->colocated_bo.handle, false};
        if (target->colocated_bo.handle) /* the one in place, replaced or not */
            waits[count++] = (struct pb_va_submit_bo){target->colocated_bo.handle, true};
    }
    rc = drv->ops.bo_wait(drv->ops.user, drv->drm_fd, waits, count, 2000u);
    /* The reservation can omit fences that already completed, so the decodes' own status is read
     * too. */
    if (!rc && fwd->submitted)
        rc = drv->ops.syncobj_wait(drv->ops.user, drv->drm_fd, fwd->syncobj, 0u);
    for (uint32_t i = 0; !rc && fwd->submitted && i < fwd->part_count; ++i)
        rc = drv->ops.syncobj_wait(drv->ops.user, drv->drm_fd, fwd->part_syncobjs[i], 0u);
    if (!rc && fwd->submitted && fwd->picture_incomplete)
        rc = -EIO;
    if (!rc && target->submitted)
        rc = drv->ops.syncobj_wait(drv->ops.user, drv->drm_fd, target->syncobj, 0u);
    if (rc)
        return rc > 0 ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_DECODING_ERROR;
    /* After all waits: a HOLD may have signalled a retained job's fence before the reservation
     * snapshot. */
    if (!drv->ops.probe_info(drv->ops.user, drv->drm_fd, &info) || !info.present || !info.fw_ready)
        return VA_STATUS_ERROR_DECODING_ERROR;
    /* Asked again after the waits: MSVDX may still write the target after its failed decode. */
    if (target->shared_bo->reset_wait && !target->shared_bo->retained)
        pb_va_reset_probe(drv, target->shared_bo, false);
    if (target->shared_bo->retained || target->shared_bo->reset_wait)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    if (fwd->colocated_bo.handle)
        memcpy(col->cpu, fwd->colocated_bo.cpu, fwd->colocated_bo.size);
    memcpy(target->bo.cpu, fwd->bo.cpu, target->bo.size);
    if (fwd->submitted) { /* all its fences were just checked */
        fwd->submitted = false;
        fwd->settled_seq = fwd->submit_seq;
        fwd->settled_failed = false;
    }
    ++drv->counters.vc1_skip_cpu;
    return VA_STATUS_SUCCESS;
}

static VAStatus run_vc1_skip_picture(struct pb_va_driver *drv, struct pb_va_surface *target,
                                     VASurfaceID fwd_id)
{
    struct pb_va_surface *fwd = pb_va_lookup_surface(drv, fwd_id);
    struct pb_va_bo replacement = {0}, replacement_view = {0};
    struct pb_va_bo *col = &target->colocated_bo, *col_view = &target->colocated_view;
    VAStatus status;
    bool fwd_incomplete;
    int rc = 1;

    if (!fwd || fwd == target || target->width != fwd->width || target->height != fwd->height ||
        target->stride != fwd->stride || target->chroma_offset != fwd->chroma_offset ||
        target->bo.size != fwd->bo.size || fwd->last_failed) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    /* MSVDX may still write a target whose decode failed. */
    if (target->shared_bo->reset_wait && !target->shared_bo->retained)
        pb_va_reset_probe(drv, target->shared_bo, false);
    if (target->shared_bo->retained || target->shared_bo->reset_wait) {
        status = VA_STATUS_ERROR_SURFACE_BUSY;
        goto refuse;
    }
    if (fwd->colocated_bo.handle && (!col->handle || col->size < fwd->colocated_bo.size)) {
        if (!pb_va_bo_alloc_zero(drv, fwd->colocated_bo.size, &replacement)) {
            status = VA_STATUS_ERROR_ALLOCATION_FAILED;
            goto refuse;
        }
        col = &replacement;
        col_view = &replacement_view;
    }
    fwd_incomplete = fwd->submitted && fwd->picture_incomplete; /* the CPU route clears it */
    rc = vc1_skip_copy_2d(drv, target, fwd, col, col_view);
    if (rc < 0) {
        /* Maybe queued without its fence: the target's next sync reports a decoding error. */
        target->picture_incomplete = true;
        target->submitted = true;
        ++target->submit_seq;
        target->last_failed = true;
        status = VA_STATUS_ERROR_OPERATION_FAILED;
        goto refuse;
    }
    if (rc == 1 && (status = vc1_skip_copy_cpu(drv, target, fwd, col)) != VA_STATUS_SUCCESS)
        goto refuse;
    if (replacement.handle) {
        pb_va_bo_free(drv, &target->colocated_view);
        pb_va_bo_free(drv, &target->colocated_bo);
        target->colocated_bo = replacement;
        target->colocated_view = replacement_view;
    }
    target->vc1_fcm = fwd->vc1_fcm;
    target->vc1_tff = fwd->vc1_tff;
    target->vc1_rangered = fwd->vc1_rangered;
    ++target->submit_seq;
    target->submitted = rc != 1; /* the 2D job's fence; the CPU copy is done */
    if (rc == 1)
        target->part_count = 0u;
    target->last_failed = false;
    target->picture_incomplete = rc == 0 && fwd_incomplete; /* FWD stopped part way */
    return VA_STATUS_SUCCESS;

refuse:
    pb_va_bo_free(drv, &replacement_view); /* a job that may use them keeps its own references */
    pb_va_bo_free(drv, &replacement);
    ++drv->counters.refused_op;
    return status;
}

static bool vc1_skip_picture(struct pb_va_driver *drv, struct pb_va_context *c)
{
    const VAPictureParameterBufferVC1 *vpic;
    if (c->vpp || profile_cap_bit(c->profile) != PB_VA_CAP_VC1)
        return false;
    vpic = (const VAPictureParameterBufferVC1 *)get_cpu_buf(drv, c->pic_param_buf, sizeof(*vpic));
    return vpic && pb_va_vc1_is_skipped(c->profile, vpic);
}

/* Context ID after a wait that dropped DRV's lock; NULL when its picture is no longer this
 * thread's. */
static struct pb_va_context *own_picture(struct pb_va_driver *drv, VAContextID id)
{
    struct pb_va_context *c = lookup_context_locked(drv, id);
    return !drv->terminating && c && c->in_picture && pthread_equal(c->pic_owner, pthread_self())
               ? c
               : NULL;
}

/* Waits for SURFACE's picture, dropping DRV's lock. *C is the context looked up again, NULL (with
 * INVALID_CONTEXT) when its picture is no longer this thread's. Only a timeout refuses: a failed
 * picture is sync's to report. */
static VAStatus sync_for_picture(struct pb_va_driver *drv, VAContextID context_id,
                                 struct pb_va_context **c, VASurfaceID surface,
                                 enum pb_va_time what)
{
    const uint64_t waited = pb_va_time_start(drv);
    const VAStatus wst = pb_va_sync_surface_locked(drv, surface, UINT64_C(2000000000));
    (void)pb_va_time_locked(drv, what, waited);
    if (!(*c = own_picture(drv, context_id)))
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (wst != VA_STATUS_ERROR_TIMEDOUT)
        return VA_STATUS_SUCCESS;
    ++drv->counters.refused_op;
    return wst;
}

static VAStatus end_picture(VADriverContextP ctx, VAContextID context_id)
{
    struct pb_va_driver *drv = drv_of(ctx);
    struct pb_va_context *c;
    struct pb_va_surface *target;
    uint32_t cap, slot;
    VAStatus st;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    pthread_mutex_lock(&drv->lock);
    c = lookup_context_locked(drv, context_id);
    if (!c) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (!c->in_picture || !pthread_equal(c->pic_owner, pthread_self())) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    /* The target is not written while a display plane may still read it, nor once MSVDX retains it.
     * The wait comes this late so that the player's work since its next put counts against the
     * plane's release. The kernel orders a decode behind the target's job; it does not order the
     * VPP's SGX draw behind it, so that job is reaped first. */
    target = pb_va_lookup_surface(drv, c->target_surface);
    /* The copy of a skipped VC-1 picture is not ordered against MSVDX after a failed decode
     * either. */
    if (target && target->submitted && vc1_skip_picture(drv, c)) {
        st = sync_for_picture(drv, context_id, &c, c->target_surface, PB_VA_TIME_END_DISPLAY);
        if (!c) {
            pthread_mutex_unlock(&drv->lock);
            return st;
        }
        if (st != VA_STATUS_SUCCESS)
            goto done;
        target = pb_va_lookup_surface(drv, c->target_surface);
    }
    if (target && (target->overlay_shown || target->shared_bo->retained ||
                   drv->overlay.sending == c->target_surface ||
                   (c->vpp && (target->submitted || target->shared_bo->reset_wait)))) {
        const uint64_t waited = pb_va_time_start(drv);
        const VAStatus wst = pb_va_surface_writable_locked(
            drv, c->target_surface, c->vpp ? PB_VA_WRITER_GPU : PB_VA_WRITER_DECODE,
            UINT64_C(2000000000));
        (void)pb_va_time_locked(drv, PB_VA_TIME_END_DISPLAY, waited);
        if (!(c = own_picture(drv, context_id))) {
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_INVALID_CONTEXT;
        }
        if ((st = wst) != VA_STATUS_SUCCESS)
            goto done;
    }
    if (c->vpp) {
        /* The draw drops the lock, so the context is looked up again. */
        st = pb_va_vpp_run_locked(drv, c);
        c = lookup_context_locked(drv, context_id);
        if (c && c->in_picture && pthread_equal(c->pic_owner, pthread_self()))
            end_picture_locked(drv, c);
        else
            pthread_cond_broadcast(&drv->pic_cond);
        pthread_mutex_unlock(&drv->lock);
        return st;
    }
    /* Before any buffer or surface pointer is taken, as the wait drops the lock. */
    slot = c->cmd_ring_idx % PB_VA_CMDBUF_RING_LEN;
    if (c->cmd_ring_surface[slot] != VA_INVALID_SURFACE) {
        st = sync_for_picture(drv, context_id, &c, c->cmd_ring_surface[slot], PB_VA_TIME_END_SLOT);
        if (!c) {
            pthread_mutex_unlock(&drv->lock);
            return st;
        }
        if (st != VA_STATUS_SUCCESS)
            goto done;
        c->cmd_ring_surface[slot] = VA_INVALID_SURFACE;
    }
    target = pb_va_lookup_surface(drv, c->target_surface);
    if (!target) {
        ++drv->counters.refused_op;
        st = VA_STATUS_ERROR_INVALID_SURFACE;
    } else {
        cap = profile_cap_bit(c->profile);
        if (cap == PB_VA_CAP_MPEG2)
            st = run_codec_picture(drv, c, target, &pb_va_mpeg2_ops);
        else if (cap == PB_VA_CAP_H264)
            st = run_codec_picture(drv, c, target, &pb_va_h264_ops);
        else if (cap == PB_VA_CAP_MPEG4)
            st = run_codec_picture(drv, c, target, &pb_va_mpeg4_ops);
        else if (cap == PB_VA_CAP_VC1) {
            const VAPictureParameterBufferVC1 *vpic =
                (const VAPictureParameterBufferVC1 *)get_cpu_buf(drv, c->pic_param_buf,
                                                                 sizeof(*vpic));
            if (vpic && pb_va_vc1_is_skipped(c->profile, vpic)) {
                st = run_vc1_skip_picture(drv, target, vpic->forward_reference_picture);
                /* A skipped P is an anchor without intensity compensation, as a P
                 * without it (pb_va_vc1_commit_picture): later B pictures apply none. */
                if (st == VA_STATUS_SUCCESS)
                    pb_va_vc1_new_anchor(c);
            } else {
                st = run_codec_picture(drv, c, target, &pb_va_vc1_ops);
            }
        } else {
            ++drv->counters.refused_op;
            st = VA_STATUS_ERROR_UNIMPLEMENTED;
        }
    }
done:
    end_picture_locked(drv, c);
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus pb_query_display_attrs(VADriverContextP ctx, VADisplayAttribute *attr_list,
                                       int *num_attributes)
{
    (void)ctx;
    (void)attr_list;
    if (!num_attributes)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    *num_attributes = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus pb_query_subpicture_formats(VADriverContextP ctx, VAImageFormat *format_list,
                                            unsigned int *flags, unsigned int *num_formats)
{
    (void)ctx;
    (void)format_list;
    (void)flags;
    if (!num_formats)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    *num_formats = 0u;
    return VA_STATUS_SUCCESS;
}

VAStatus pb_va_refuse_unimpl(VADriverContextP ctx)
{
    struct pb_va_driver *drv = pb_va_lock_ctx(ctx);
    if (drv) {
        ++drv->counters.refused_op;
        pb_va_unlock(drv);
    }
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus pb_put_surface(VADriverContextP ctx, VASurfaceID surface, void *draw, short srcx,
                               short srcy, unsigned short srcw, unsigned short srch, short destx,
                               short desty, unsigned short destw, unsigned short desth,
                               VARectangle *cliprects, unsigned int number_cliprects,
                               unsigned int flags)
{
    const uint64_t start = pb_va_time_start(drv_of(ctx));
    struct pb_va_driver *drv = pb_va_lock_ctx(ctx);
    struct pb_va_rect clips[PB_VA_PRESENT_MAX_CLIPS];
    VAStatus st;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    struct pb_va_surface *s = pb_va_lookup_surface(drv, surface);
    if (!s) {
        pb_va_unlock(drv);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (number_cliprects > PB_VA_PRESENT_MAX_CLIPS || (number_cliprects && !cliprects)) {
        ++drv->present.refused;
        pb_va_unlock(drv);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    for (unsigned int i = 0; i < number_cliprects; i++)
        clips[i] = (struct pb_va_rect){cliprects[i].x, cliprects[i].y, cliprects[i].width,
                                       cliprects[i].height};
    const struct pb_va_rect src = {srcx, srcy, srcw, srch};
    const struct pb_va_rect dst = {destx, desty, destw, desth};
    /* libva's X11 put passes the Drawable (an XID) as the pointer value. */
    st = pb_va_x11_put_surface(drv, s, (uint32_t)(uintptr_t)draw, &src, &dst, clips,
                               number_cliprects, flags);
    (void)pb_va_time_locked(drv, PB_VA_TIME_PUT, start);
    pb_va_unlock(drv);
    return st;
}

static VAStatus pb_begin_picture(VADriverContextP ctx, VAContextID context_id,
                                 VASurfaceID render_target)
{
    const uint64_t start = pb_va_time_start(drv_of(ctx));
    const VAStatus st = begin_picture(ctx, context_id, render_target);
    time_entry(ctx, PB_VA_TIME_BEGIN, start);
    return st;
}

static VAStatus pb_render_picture(VADriverContextP ctx, VAContextID context_id, VABufferID *buffers,
                                  int num_buffers)
{
    const uint64_t start = pb_va_time_start(drv_of(ctx));
    const VAStatus st = render_picture(ctx, context_id, buffers, num_buffers);
    time_entry(ctx, PB_VA_TIME_RENDER, start);
    return st;
}

static VAStatus pb_end_picture(VADriverContextP ctx, VAContextID context_id)
{
    const uint64_t start = pb_va_time_start(drv_of(ctx));
    const VAStatus st = end_picture(ctx, context_id);
    time_entry(ctx, PB_VA_TIME_END, start);
    return st;
}

static VAStatus pb_terminate(VADriverContextP ctx)
{
    struct pb_va_driver *drv = drv_of(ctx);
    uint32_t i;
    if (!drv)
        return VA_STATUS_SUCCESS;
    pthread_mutex_lock(&drv->lock);
    drv->terminating = true;
    pthread_cond_broadcast(&drv->pic_cond);
    while (drv->active_waiters > 0u)
        pthread_cond_wait(&drv->term_cond, &drv->lock);
    for (i = 0; i < PB_VA_MAX_BUFFERS; ++i) {
        if (i < PB_VA_MAX_IMAGES)
            pb_va_destroy_image_slot(drv, &drv->images[i]);
        if (i < PB_VA_MAX_CONTEXTS)
            destroy_context_slot(drv, &drv->contexts[i]);
        pb_va_destroy_buffer_slot(drv, &drv->buffers[i]);
        if (i < PB_VA_MAX_SURFACES)
            pb_va_destroy_surface_slot(drv, &drv->surfaces[i]);
    }
    if (drv->trace)
        fprintf(stderr,
                "poulsback trace: VA pictures %u, H.264 pictures refused for an unknown reference "
                "%u, list entries without a picture %u\n",
                drv->counters.pictures_submitted, drv->counters.unknown_refs,
                drv->counters.missing_refs);
    if (drv->trace)
        fprintf(stderr,
                "poulsback trace: VA reads through the 2D core %u, refused before the copy %u, "
                "failed %u (%s); skipped VC-1 pictures copied by the 2D core %u, by the CPU %u\n",
                drv->counters.read_2d, drv->counters.read_2d_refused, drv->counters.read_2d_failed,
                drv->read_2d ? "on" : "off", drv->counters.vc1_skip_2d, drv->counters.vc1_skip_cpu);
    if (drv->trace) {
        const struct pb_va_counters *n = &drv->counters;
        fprintf(stderr,
                "poulsback trace: VA refusals: profile %u, size %u, format %u, operation %u, "
                "MPEG-4 packets %u, MPEG-4 GMC %u; command buffer grown %u, extra submissions %u, "
                "video processing jobs %u\n",
                n->refused_profile, n->refused_dims, n->refused_format, n->refused_op,
                n->refused_mpeg4_packets, n->refused_mpeg4_gmc, n->cmdbuf_grows, n->picture_splits,
                n->vpp_jobs);
    }
    pb_va_x11_release(drv);
    free(drv->spare_cpu);
    pb_va_stage_free(drv, &drv->spare_stage);
    if (drv->ctx_2d && drv->ops.context_2d_destroy)
        drv->ops.context_2d_destroy(drv->ops.user, drv->drm_fd, drv->ctx_2d);
    pthread_mutex_unlock(&drv->lock);
    pthread_cond_destroy(&drv->term_cond);
    pthread_cond_destroy(&drv->pic_cond);
    pthread_mutex_destroy(&drv->lock);
    free(drv);
    ctx->pDriverData = NULL;
    return VA_STATUS_SUCCESS;
}

static const struct VADriverVTable core_vtable = {
    .vaTerminate = pb_terminate,
    .vaQueryConfigProfiles = pb_query_config_profiles,
    .vaQueryConfigEntrypoints = pb_query_config_entrypoints,
    .vaGetConfigAttributes = pb_get_config_attributes,
    .vaCreateConfig = pb_create_config,
    .vaDestroyConfig = pb_destroy_config,
    .vaQueryConfigAttributes = pb_query_config_attributes,
    .vaCreateContext = pb_create_context,
    .vaDestroyContext = pb_destroy_context,
    .vaBeginPicture = pb_begin_picture,
    .vaRenderPicture = pb_render_picture,
    .vaEndPicture = pb_end_picture,
    .vaPutSurface = pb_put_surface,
    .vaQueryDisplayAttributes = pb_query_display_attrs,
    .vaQuerySubpictureFormats = pb_query_subpicture_formats,
};

VAStatus pb_va_init_with_ops(VADriverContextP ctx, int drm_fd, const struct pb_va_ops *ops)
{
    struct pb_va_driver *drv;
    struct pb_va_info info;
    if (!ctx || !ctx->vtable || !ops || !ops->probe_info || !ops->bo_alloc || !ops->bo_free ||
        !ops->bo_export_dmabuf || !ops->syncobj_create || !ops->syncobj_destroy ||
        !ops->syncobj_wait || !ops->syncobj_transfer || !ops->bo_wait || !ops->submit)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    memset(&info, 0, sizeof(info));
    if (!ops->probe_info(ops->user, drm_fd, &info) || !info.present || !info.fw_ready ||
        !info.stride_mask) {
        if (ctx->error_callback)
            ctx->error_callback(
                ctx, info.old_kernel
                         ? "poulsback: the kernel module is older than this driver; update it\n"
                         : "poulsback: MSVDX device or firmware unavailable\n");
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    drv = (struct pb_va_driver *)calloc(1u, sizeof(*drv));
    if (!drv)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    if (pthread_mutex_init(&drv->lock, NULL) != 0) {
        free(drv);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (pthread_cond_init(&drv->pic_cond, NULL) != 0) {
        pthread_mutex_destroy(&drv->lock);
        free(drv);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (pthread_cond_init(&drv->term_cond, NULL) != 0) {
        pthread_cond_destroy(&drv->pic_cond);
        pthread_mutex_destroy(&drv->lock);
        free(drv);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    drv->drm_fd = drm_fd;
    int trace = -1; /* read again for each display */
    drv->trace = poulsback_env_on("POULSBACK_TRACE", &trace);
    drv->ops = *ops;
    drv->info = info;
    drv->read_2d =
        !info.no_2d_core && pb_va_read_2d_default(secure_getenv("POULSBACK_VA_READBACK"));
    drv->skip_2d_off = info.no_2d_core;
    ctx->pDriverData = drv;
    ctx->version_major = VA_MAJOR_VERSION;
    ctx->version_minor = VA_MINOR_VERSION;
    ctx->max_profiles = 11;
    ctx->max_entrypoints = 1;
    ctx->max_attributes = 8;
    ctx->max_image_formats = 1;
    ctx->max_subpic_formats = 1;
    ctx->max_display_attributes = 1;
    ctx->str_vendor = pb_va_vendor_str;
    pb_va_fill_vtable(ctx->vtable, &core_vtable);
    if (pb_va_vpp_enabled(drv))
        pb_va_vpp_fill_vtable(ctx->vtable_vpp);
    return VA_STATUS_SUCCESS;
}

__attribute__((visibility("default")))
VAStatus PB_VA_INIT_SYM(VA_MAJOR_VERSION, VA_MINOR_VERSION)(VADriverContextP ctx);

__attribute__((visibility("default"))) VAStatus
PB_VA_INIT_SYM(VA_MAJOR_VERSION, VA_MINOR_VERSION)(VADriverContextP ctx)
{
    const struct drm_state *drm;
    if (!ctx || !ctx->vtable)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    drm = (const struct drm_state *)ctx->drm_state;
    if (!drm || drm->fd < 0)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    VAStatus st = pb_va_init_with_ops(ctx, drm->fd, pb_va_drm_ops());
    /* libva-x11 opens the render node through DRI3; vaPutSurface presents on the application's
     * Display. */
    if (st == VA_STATUS_SUCCESS && (ctx->display_type & VA_DISPLAY_MAJOR_MASK) == VA_DISPLAY_X11 &&
        ctx->native_dpy) {
        pb_va_x11_attach(ctx->pDriverData, pb_va_x11_xcb_ops(), ctx->native_dpy);
    }
    return st;
}

#if VA_MAJOR_VERSION != 1 || VA_MINOR_VERSION != 0
__attribute__((visibility("default"))) VAStatus __vaDriverInit_1_0(VADriverContextP ctx);

__attribute__((visibility("default"))) VAStatus __vaDriverInit_1_0(VADriverContextP ctx)
{
    return PB_VA_INIT_SYM(VA_MAJOR_VERSION, VA_MINOR_VERSION)(ctx);
}
#endif
