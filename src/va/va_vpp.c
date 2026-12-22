// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* VAEntrypointVideoProc: Bob deinterlacing on the 3D core (pb_va_draw_bob), or a copy of the region
 * without a filter. NV12 to NV12 at one size, with no rotation, mirroring, blending or colour
 * conversion. The output's syncobj takes the passes' writes, so a sync waits for them as for a
 * decode. */

#include "poulsback_va.h"

#include <stdlib.h>
#include <string.h>
#include <va/va_backend_vpp.h>
#include <va/va_vpp.h>

struct pb_va_vpp {
    pthread_mutex_t mutex; /* one job at a time; taken before drv->lock */
    void *draw_state;      /* the context's own engine and programs */
    uint32_t refs;         /* the context and each running job, under drv->lock */
};

bool pb_va_vpp_enabled(const struct pb_va_driver *drv)
{
    return drv->ops.draw_bob && drv->ops.draw_release && drv->ops.bo_fence_to_syncobj &&
           drv->ops.draw_bob_check;
}

struct pb_va_vpp *pb_va_vpp_create(void)
{
    struct pb_va_vpp *v = calloc(1u, sizeof(*v));
    if (v && pthread_mutex_init(&v->mutex, NULL)) {
        free(v);
        return NULL;
    }
    if (v)
        v->refs = 1u;
    return v;
}

/* Under drv->lock. The last reference releases the draw state. */
void pb_va_vpp_put(struct pb_va_driver *drv, struct pb_va_vpp **vpp)
{
    struct pb_va_vpp *v = *vpp;
    *vpp = NULL;
    if (!v || --v->refs)
        return;
    if (v->draw_state)
        drv->ops.draw_release(drv->ops.user, v->draw_state);
    pthread_mutex_destroy(&v->mutex);
    free(v);
}

static struct pb_va_context *vpp_context(struct pb_va_driver *drv, VAContextID id)
{
    struct pb_va_context *c =
        (struct pb_va_context *)PB_VA_LOOKUP(drv, contexts, PB_VA_ID_TAG_CONTEXT, id);
    return c && c->vpp ? c : NULL;
}

/* Both filter queries return one item. *NUM becomes 1, also when it was too small, and 0 for an
 * unknown filter. */
static VAStatus query_one(VADriverContextP ctx, VAContextID context, bool known, void *out,
                          unsigned int *num, void (*fill)(void *))
{
    struct pb_va_driver *drv = pb_va_lock_ctx(ctx);
    if (!drv)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    VAStatus st = VA_STATUS_SUCCESS;
    if (!vpp_context(drv, context))
        st = VA_STATUS_ERROR_INVALID_CONTEXT;
    else if (!out || !num)
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
    else if (!known)
        st = VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    else if (*num < 1u)
        st = VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    if (st == VA_STATUS_SUCCESS || st == VA_STATUS_ERROR_MAX_NUM_EXCEEDED ||
        st == VA_STATUS_ERROR_UNSUPPORTED_FILTER)
        *num = st == VA_STATUS_ERROR_UNSUPPORTED_FILTER ? 0u : 1u;
    if (st == VA_STATUS_SUCCESS)
        fill(out);
    pb_va_unlock(drv);
    return st;
}

static void fill_filter(void *out)
{
    *(VAProcFilterType *)out = VAProcFilterDeinterlacing;
}

static void fill_bob_cap(void *out)
{
    ((VAProcFilterCapDeinterlacing *)out)->type = VAProcDeinterlacingBob;
}

static VAStatus query_filters(VADriverContextP ctx, VAContextID context, VAProcFilterType *filters,
                              unsigned int *num_filters)
{
    return query_one(ctx, context, true, filters, num_filters, fill_filter);
}

static VAStatus query_filter_caps(VADriverContextP ctx, VAContextID context, VAProcFilterType type,
                                  void *filter_caps, unsigned int *num_filter_caps)
{
    return query_one(ctx, context, type == VAProcFilterDeinterlacing, filter_caps, num_filter_caps,
                     fill_bob_cap);
}

/* Passed through unchanged: input and output must be equal. */
static const VAProcColorStandardType standards[] = {
    VAProcColorStandardBT601, VAProcColorStandardBT709, VAProcColorStandardSMPTE170M,
    VAProcColorStandardExplicit};

static const uint32_t formats[] = {VA_FOURCC_NV12};

static VAStatus query_pipeline_caps(VADriverContextP ctx, VAContextID context, VABufferID *filters,
                                    unsigned int num_filters, VAProcPipelineCaps *caps)
{
    struct pb_va_driver *drv = pb_va_lock_ctx(ctx);
    VAStatus st = VA_STATUS_SUCCESS;
    if (!drv)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!vpp_context(drv, context))
        st = VA_STATUS_ERROR_INVALID_CONTEXT;
    else if (!caps || num_filters > 1u || (num_filters && !filters))
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
    if (st == VA_STATUS_SUCCESS) {
        caps->pipeline_flags = 0u;
        caps->filter_flags = 0u;
        caps->num_forward_references = 0u;
        caps->num_backward_references = 0u;
        caps->rotation_flags = 1u << VA_ROTATION_NONE;
        caps->blend_flags = 0u;
        caps->mirror_flags = 0u;
        caps->num_additional_outputs = 0u;
        /* The lists are the driver's own (as i965's and Mesa's drivers give them): callers may
         * pass the struct uninitialized, so nothing is written through its pointers. */
        caps->input_color_standards = caps->output_color_standards =
            (VAProcColorStandardType *)(uintptr_t)standards;
        caps->num_input_color_standards = caps->num_output_color_standards =
            (uint32_t)(sizeof(standards) / sizeof(standards[0]));
        caps->input_pixel_format = caps->output_pixel_format = (uint32_t *)(uintptr_t)formats;
        caps->num_input_pixel_formats = caps->num_output_pixel_formats = 1u;
        /* The limits pipeline_job checks. */
        caps->min_input_width = caps->min_output_width = PB_VA_BOB_MIN_WIDTH;
        caps->min_input_height = caps->min_output_height = PB_VA_BOB_MIN_HEIGHT;
        caps->max_input_width = caps->max_output_width =
            num_filters ? PB_VA_BOB_MAX_WIDTH : PB_VA_MAX_WIDTH;
        caps->max_input_height = caps->max_output_height =
            num_filters ? PB_VA_BOB_MAX_HEIGHT : PB_VA_MAX_HEIGHT;
    }
    pb_va_unlock(drv);
    return st;
}

void pb_va_vpp_fill_vtable(struct VADriverVTableVPP *vpp)
{
    if (!vpp)
        return;
    vpp->version = VA_DRIVER_VTABLE_VPP_VERSION;
    vpp->vaQueryVideoProcFilters = query_filters;
    vpp->vaQueryVideoProcFilterCaps = query_filter_caps;
    vpp->vaQueryVideoProcPipelineCaps = query_pipeline_caps;
}

static const void *cpu_buffer(struct pb_va_driver *drv, VABufferID id, VABufferType type,
                              size_t bytes)
{
    const struct pb_va_buffer *b = pb_va_lookup_buffer(drv, id);
    return b && b->type == type && !b->is_gpu_bo && b->cpu_data && b->alloc_bytes >= bytes
               ? b->cpu_data
               : NULL;
}

static VAStatus pipeline_filter(struct pb_va_driver *drv, const VAProcPipelineParameterBuffer *p,
                                struct pb_va_bob_job *job)
{
    if (p->num_filters > 1u || (p->num_filters && !p->filters))
        return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    if (!p->num_filters) {
        job->copy = true;
        return p->filter_flags & (VA_TOP_FIELD | VA_BOTTOM_FIELD)
                   ? VA_STATUS_ERROR_INVALID_PARAMETER
                   : VA_STATUS_SUCCESS;
    }
    const VAProcFilterParameterBufferDeinterlacing *f =
        cpu_buffer(drv, p->filters[0], VAProcFilterParameterBufferType, sizeof(*f));
    if (!f || f->type != VAProcFilterDeinterlacing || f->algorithm != VAProcDeinterlacingBob ||
        (f->flags & (VA_DEINTERLACING_ONE_FIELD | VA_DEINTERLACING_FMD_ENABLE)))
        return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    /* BOTTOM_FIELD_FIRST orders the client's calls; BOTTOM_FIELD picks this call's field. */
    job->field = (f->flags & VA_DEINTERLACING_BOTTOM_FIELD) ? 1u : 0u;
    return VA_STATUS_SUCCESS;
}

static struct pb_va_bob_surface bob_surface(const struct pb_va_surface *s)
{
    return (struct pb_va_bob_surface){s->stride, s->chroma_offset, s->width, s->height};
}

static VAStatus pipeline_job(struct pb_va_driver *drv, const struct pb_va_context *c,
                             struct pb_va_surface **in, struct pb_va_surface **out,
                             struct pb_va_bob_draw *draw)
{
    const VAProcPipelineParameterBuffer *p =
        cpu_buffer(drv, c->vpp_pipeline_buf, VAProcPipelineParameterBufferType, sizeof(*p));
    if (!p)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    *in = pb_va_lookup_surface(drv, p->surface);
    *out = pb_va_lookup_surface(drv, c->target_surface);
    if (!*in || !*out)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if ((*in)->bo.handle == (*out)->bo.handle || !(*in)->shared_bo || !(*out)->shared_bo)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (p->surface_color_standard != p->output_color_standard || p->rotation_state ||
        p->mirror_state || p->blend_state || p->num_additional_outputs)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    struct pb_va_bob_job *job = &draw->job;
    *job = (struct pb_va_bob_job){.src = bob_surface(*in), .out = bob_surface(*out)};
    const VARectangle *r = p->surface_region, *o = p->output_region;
    if (r && (r->x < 0 || r->y < 0))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    job->x = r ? (uint32_t)r->x : 0u;
    job->y = r ? (uint32_t)r->y : 0u;
    job->width = r ? r->width : (*in)->width;
    job->height = r ? r->height : (*in)->height;
    const VAStatus st = pipeline_filter(drv, p, job);
    if (st != VA_STATUS_SUCCESS)
        return st;
    if (!job->copy && (job->width > PB_VA_BOB_MAX_WIDTH || job->height > PB_VA_BOB_MAX_HEIGHT))
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    /* No scaling. A NULL output region is the whole output. */
    const uint32_t ow = o ? o->width : (*out)->width, oh = o ? o->height : (*out)->height;
    if ((o && (o->x || o->y)) || ow != job->width || oh != job->height)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!pb_va_bob_job_valid(job))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    draw->src_handle = (*in)->bo.handle;
    draw->src_gpu_va = (*in)->bo.gpu_va;
    draw->dst_handle = (*out)->bo.handle;
    draw->dst_gpu_va = (*out)->bo.gpu_va;
    draw->dst_size = (*out)->bo.size;
    return VA_STATUS_SUCCESS;
}

VAStatus pb_va_vpp_run_locked(struct pb_va_driver *drv, struct pb_va_context *c)
{
    struct pb_va_surface *in, *out;
    struct pb_va_bob_draw draw;
    VAStatus st = pipeline_job(drv, c, &in, &out, &draw);
    if (st == VA_STATUS_SUCCESS && in->last_failed)
        st = VA_STATUS_ERROR_DECODING_ERROR;
    if (st != VA_STATUS_SUCCESS) {
        ++drv->counters.refused_op;
        return st;
    }
    /* The draw may wait for the GPU, so it runs with drv->lock dropped, holding the VPP state and
     * both BOs. */
    const VASurfaceID out_id = c->target_surface;
    struct pb_va_shared_bo *bos[2] = {in->shared_bo, out->shared_bo};
    struct pb_va_vpp *v = c->vpp_state;
    ++bos[0]->refs, ++bos[1]->refs, ++v->refs;
    ++drv->active_waiters;
    pthread_mutex_unlock(&drv->lock);
    pthread_mutex_lock(&v->mutex);
    const int rc = drv->ops.draw_bob(drv->ops.user, drv->drm_fd, &v->draw_state, &draw);
    pthread_mutex_lock(&drv->lock);
    --drv->active_waiters;
    if (drv->terminating && drv->active_waiters == 0u)
        pthread_cond_broadcast(&drv->term_cond);
    /* The surface may be gone, or have another BO, after the draw. Its syncobj takes the BO's
     * pending writes first; then the passes' own completions are read, under the VPP mutex that
     * owns them. */
    out = pb_va_lookup_surface(drv, out_id);
    if (out && out->shared_bo != bos[1])
        out = NULL;
    const bool fenced =
        out && !rc &&
        !drv->ops.bo_fence_to_syncobj(drv->ops.user, drv->drm_fd, draw.dst_handle, out->syncobj);
    /* Without the output's fence no later CPU writer would wait for the queued passes, so they are
     * waited for here. */
    const int done = drv->ops.draw_bob_check(drv->ops.user, v->draw_state, out && !rc && !fenced);
    pthread_mutex_unlock(&v->mutex);
    st = !out              ? VA_STATUS_ERROR_INVALID_SURFACE
         : !fenced || done ? VA_STATUS_ERROR_OPERATION_FAILED
                           : VA_STATUS_SUCCESS;
    if (out && done > 0) { /* the passes may still write it, and no fence tells: as after a HOLD */
        out->retained = true;
        if (out->shared_bo) /* a derived image outlives the surface */
            out->shared_bo->retained = true;
    }
    if (out) {
        out->part_count = 0u;
        /* Sync reports the failure. A held engine stays held until vaDestroyContext. */
        ++out->submit_seq;
        out->submitted = st == VA_STATUS_SUCCESS;
        out->last_failed = st != VA_STATUS_SUCCESS;
        out->picture_incomplete = false;
    }
    pb_va_shared_bo_put(drv, &bos[0]);
    pb_va_shared_bo_put(drv, &bos[1]);
    pb_va_vpp_put(drv, &v);
    if (st == VA_STATUS_SUCCESS)
        ++drv->counters.vpp_jobs;
    else
        ++drv->counters.refused_op;
    return st;
}
