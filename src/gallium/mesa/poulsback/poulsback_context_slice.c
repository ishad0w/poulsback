// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Rendering into one slice of a volume
 * (docs/internals/mesa/resources.md#rendering-into-volume-slices): the frame draws into a private
 * staging image, raw jobs build the changed mip beside it, and a 2D copy writes it back. Without a
 * 2D core the raw jobs write the mip in place. The volume is current for readers only once the last
 * of these jobs is published. */
#include "poulsback_context_private.h"
#include "sgx535_texture_layout.h"

/* Scratch texels of one raw job, which shades each twice. A 128^3 mip in one job took 1.5 s where
 * it was measured, on a GMA 500, near the 2 s job timeout; a band this size about 0.1 s. */
#define RAW_BAND_TEXELS (UINT32_C(1) << 17)

enum slice_phase { SLICE_STAGING, SLICE_RAW, SLICE_COPY, SLICE_HELD };
struct poulsback_slice {
    struct pipe_resource *canonical, *staging, *scratch; /* SCRATCH: NULL without a 2D core */
    struct poulsback_ws_image *canonical_image, *scratch_image;
    struct poulsback_ws_render *render;
    struct poulsback_texture_capture capture;
    struct poulsback_fragment_texture texture[2]; /* the canonical mip, the staging slice */
    struct poulsback_fragment *load, *preserve, *replace;
    struct sgx535_vertex_code vertex;
    struct poulsback_frame_gpu_program program;
    struct poulsback_ws_copy_view destination, source; /* the mip's bytes, the scratch's */
    unsigned level, layer;
    unsigned band_rows, bands, band; /* scratch rows per raw job, the jobs, the next one */
    enum slice_phase phase;
    bool owned, accepted, staging_published, band_prepared;
};

static int slice_release(struct poulsback_context *c)
{
    struct poulsback_slice *s = c->slice;
    int e;
    if (!s)
        return 0;
    if (s->owned)
        return -EBUSY;
    /* A failed wait keeps the whole graph, programs and textures included. */
    if (s->render && (e = poulsback_ws_render_destroy(s->render)))
        return e;
    s->render = NULL;
    if ((e = poulsback_context_texture_capture_release(&s->capture)))
        return e;
    if (s->canonical_image && (e = poulsback_ws_image_unref(s->canonical_image)))
        return e;
    s->canonical_image = NULL;
    if (s->scratch_image && (e = poulsback_ws_image_unref(s->scratch_image)))
        return e;
    s->scratch_image = NULL;
    poulsback_fragment_destroy(s->load);
    poulsback_fragment_destroy(s->preserve);
    poulsback_fragment_destroy(s->replace);
    pipe_resource_reference(&s->canonical, NULL);
    pipe_resource_reference(&s->staging, NULL);
    pipe_resource_reference(&s->scratch, NULL);
    free(s);
    c->slice = NULL;
    return 0;
}

static unsigned rows_of(const struct poulsback_slice *s, unsigned b)
{
    return MIN2(s->band_rows, s->source.height - b * s->band_rows);
}
/* Band B's preserve and replace draws. A program finds its raw row from gl_FragCoord.y, which counts
 * up from the last row of the scratch: the height is that of the rows from the band's first on. */
static int band_draws(struct poulsback_context *c, struct poulsback_slice *s, unsigned b,
                      struct poulsback_frame_gpu_draw draw[2])
{
    static const uint32_t constants[1];
    for (unsigned i = 0; i < 2; i++) {
        const struct poulsback_fragment_state state = {
            .height = s->source.height - b * s->band_rows,
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15},
            .feedback = {.depth_func = 7, .stencil_func = 7, .back_func = 7, .alpha_func = 7},
            .texture = {&s->texture[i]}};
        const struct poulsback_frame_fragment *fragment =
            poulsback_fragment_draw(i ? s->replace : s->preserve, &state, &c->refusal);
        if (!fragment)
            return -EOPNOTSUPP;
        draw[i] = (struct poulsback_frame_gpu_draw){.program = &s->program,
                                                    .fragment = fragment,
                                                    .constants = constants,
                                                    .constant_count = 1,
                                                    .count = 6,
                                                    .element_count = 1,
                                                    .element = {{.dwords = 4, .stride = 16}}};
    }
    return 0;
}
/* Leaves the next band's frame ready to submit, its publication prepared. */
static int raw_prepare(struct poulsback_context *c, struct poulsback_slice *s)
{
    static const float vertices[6][4] = {{-1, 1, 0, 1}, {1, 1, 0, 1},  {1, -1, 0, 1},
                                         {-1, 1, 0, 1}, {1, -1, 0, 1}, {-1, -1, 0, 1}};
    struct poulsback_frame_gpu_draw draw[2];
    struct poulsback_frame_prepare items[2];
    struct poulsback_frame_shape shape;
    const struct pipe_framebuffer_state fb = {
        .width = s->source.width,
        .height = rows_of(s, s->band),
        .nr_cbufs = 1,
        .cbufs = {{.texture = s->staging, .format = PIPE_FORMAT_B8G8R8A8_UNORM}}};
    int e = poulsback_context_raw_shape(c, &fb, &shape);
    if (!e)
        e = band_draws(c, s, s->band, draw);
    for (unsigned i = 0; i < 2; i++)
        items[i] = (struct poulsback_frame_prepare){.shape = &shape, .gpu = &draw[i]};
    const struct poulsback_frame_space space = {
        .items = items, .item_count = 2, .objects = 2, .stream_bytes = sizeof(vertices) + 16u};
    if (!e)
        e = poulsback_ws_render_publication_prepare(s->render, true);
    if (!e)
        e = poulsback_ws_render_prepare(s->render, &space, items, 2);
    if (e == POULSBACK_PREPARE_NO_FIT)
        e = -E2BIG;
    uint64_t address;
    uint32_t handle;
    void *cpu;
    if (!e)
        e = poulsback_ws_render_stream(s->render, sizeof(vertices), 16, &cpu, &address, &handle);
    if (!e) {
        memcpy(cpu, vertices, sizeof(vertices));
        for (unsigned i = 0; !e && i < 2; i++) {
            draw[i].element[0].handle = handle;
            draw[i].element[0].address = address;
            poulsback_ws_render_sequence(s->render, &draw[i].index_address, &draw[i].index_handle);
            e = poulsback_ws_render_draw_gpu(s->render, &shape, &draw[i]);
        }
    }
    s->band_prepared = !e;
    return e;
}

/* Made before the application frame is accepted, so that no later step can fail for memory they
 * need. */
static int raw_programs(struct poulsback_context *c, struct poulsback_slice *s, unsigned px,
                        unsigned py, unsigned pz)
{
    const char *refusal = NULL;
    int e = poulsback_context_slice_texture(s->canonical, s->level, &s->texture[0], &s->capture,
                                            &refusal);
    if (!e)
        e = poulsback_context_slice_texture(s->staging, 0, &s->texture[1], &s->capture, &refusal);
    if (e == -EOPNOTSUPP)
        c->refusal = refusal;
    s->load = poulsback_fragment_create_slice_load(c->core, px, py, pz, c->fb.width, c->fb.height,
                                                   s->layer);
    s->preserve = poulsback_fragment_create_slice(c->core, px, py, pz, c->fb.width, c->fb.height,
                                                  s->layer, true);
    s->replace = poulsback_fragment_create_slice(c->core, px, py, pz, c->fb.width, c->fb.height,
                                                 s->layer, false);
    if (!e && (!s->load || !s->preserve || !s->replace))
        e = -ENOMEM;
    if (!e && sgx535_vertex_passthrough(c->core, 4, &s->vertex) != SGX535_VERTEX_OK)
        e = -EINVAL;
    s->program =
        (struct poulsback_frame_gpu_program){.id = (UINT64_C(3) << 62) | (uintptr_t)s,
                                             .words = s->vertex.words,
                                             .instruction_count = s->vertex.instruction_count,
                                             .temps = s->vertex.temps,
                                             .core = s->vertex.core};
    return e;
}

int poulsback_context_slice_prepare(struct poulsback_context *c)
{
    struct pipe_resource *r = c->fb.cbufs[0].texture;
    struct sgx535_texture_layout layout;
    int e;
    if (c->slice) {
        if (c->slice->canonical != r)
            return -EBUSY;
        if (c->slice->phase == SLICE_STAGING)
            return 0;
        e = poulsback_context_slice_resolve(c);
        if (e)
            return e;
    }
    if (!r || r->target != PIPE_TEXTURE_3D)
        return 0;
    const struct pipe_surface *surface = &c->fb.cbufs[0];
    if (surface->first_layer != surface->last_layer || poulsback_resource_texture(r, &layout) ||
        surface->level >= layout.levels ||
        surface->first_layer >= u_minify(r->depth0, surface->level))
        return -EOPNOTSUPP;
    e = poulsback_resource_slice_access(r, &c->base);
    if (e)
        return e == 1 ? -EBUSY : e;
    struct poulsback_slice *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    c->slice = s;
    pipe_resource_reference(&s->canonical, r);
    s->level = surface->level;
    s->layer = surface->first_layer;
    const unsigned px = MAX2(layout.width >> s->level, 1u);
    const unsigned py = MAX2(layout.height >> s->level, 1u);
    const unsigned pz = MAX2(layout.depth >> s->level, 1u);
    const unsigned n = px * py * pz, w = MIN2(n, 2048u), h = n / w;
    const unsigned stride = (4u * w + 127u) & ~127u;
    s->source = (struct poulsback_ws_copy_view){0, stride, w, h, (uint64_t)stride * h};
    s->band_rows = MAX2(RAW_BAND_TEXELS / w, 1u);
    s->bands = (h + s->band_rows - 1u) / s->band_rows;
    s->destination = s->source;
    s->destination.offset = layout.level_offset[s->level];
    s->destination.span = layout.level_bytes[s->level];
    s->staging = poulsback_context_create_target(c->base.screen, c->fb.width, c->fb.height,
                                                 PIPE_BIND_SAMPLER_VIEW);
    const bool in_place = !poulsback_ws_render_has_2d(c->render);
    if (!in_place)
        s->scratch = poulsback_context_create_target(c->base.screen, w, h, PIPE_BIND_SAMPLER_VIEW);
    e = !s->staging || (!in_place && !s->scratch) ? -ENOMEM : 0;
    if (!e)
        e = poulsback_resource_render_create(c->base.screen, &s->render);
    if (!e && !in_place)
        e = poulsback_resource_image_acquire(s->scratch, &s->scratch_image);
    /* from here on the volume keeps the storage that the programs' words name */
    if (!e) {
        e = poulsback_resource_slice_begin(r, &c->base);
        s->owned = !e;
    }
    if (!e)
        e = poulsback_resource_image_acquire(r, &s->canonical_image);
    if (!e)
        e = raw_programs(c, s, px, py, pz);
    if (!e)
        e = raw_prepare(c, s);
    if (!e)
        e = poulsback_ws_render_publication_prepare(c->render, false);
    if (e) {
        const int cleanup = poulsback_context_slice_destroy(c);
        return e ? e : cleanup;
    }
    return 0;
}

struct pipe_resource *poulsback_context_slice_target(struct poulsback_context *c)
{
    return c->slice ? c->slice->staging : c->fb.cbufs[0].texture;
}

int poulsback_context_slice_load(struct poulsback_context *c, struct poulsback_fragment_texture *t,
                                 struct poulsback_texture_capture *capture,
                                 struct poulsback_fragment **fragment, const char **refusal)
{
    struct poulsback_slice *s = c->slice;
    if (!s)
        return 1;
    if (!s->staging_published) {
        *fragment = s->load;
        return poulsback_context_slice_texture(s->canonical, s->level, t, capture, refusal);
    }
    *fragment = c->load_fragment;
    return poulsback_context_slice_texture(s->staging, 0, t, capture, refusal);
}

void poulsback_context_slice_loss_noted(struct poulsback_context *c)
{
    if (c->slice)
        poulsback_ws_render_loss_noted(c->slice->render);
}

static int slice_hold(struct poulsback_context *c, int error)
{
    c->slice->phase = SLICE_HELD;
    poulsback_resource_slice_hold(c->slice->canonical, &c->base);
    return error ? error : -EIO;
}

static int slice_reclaim(struct poulsback_context *c, struct poulsback_slice *s)
{
    if (c->last_fence) {
        const int error = poulsback_fence_wait(c->base.screen, c->last_fence);
        if (error)
            return slice_hold(c, error);
    }
    int e = poulsback_ws_render_reap(c->render);
    if (!e)
        e = poulsback_ws_render_reap(s->render);
    poulsback_resource_reclaim(c->base.screen);
    return e == -EBUSY ? 0 : e;
}

static int slice_publish(struct poulsback_context *c, struct poulsback_slice *s, bool copy,
                         struct pipe_fence_handle **fence)
{
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    int e;
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        if (copy) {
            e = poulsback_ws_render_copy_views(s->render, s->canonical_image, &s->destination,
                                               s->scratch_image, &s->source, fence, &publication);
        } else {
            bool rejected;
            uint64_t id;
            /* In place each pixel's shader reads the very word its pixel replaces. That holds while
             * no partial render stores the background first: the job's few vertices never fill its
             * parameter memory. A mip of one row ends before the row's padding. */
            const struct poulsback_ws_copy_view *view = s->scratch ? &s->source : &s->destination;
            const uint64_t band = (uint64_t)s->band * s->band_rows * view->stride;
            const struct poulsback_ws_target place = {
                .offset = view->offset + band,
                .stride = view->stride,
                .span = MIN2((uint64_t)rows_of(s, s->band) * view->stride, view->span - band)};
            e = poulsback_ws_render_submit_engine(
                s->render, s->scratch ? s->scratch_image : s->canonical_image, &place, NULL, false,
                fence, &id, &publication, &rejected);
        }
        if (publication != POULSBACK_PUBLICATION_NOT && (e || !*fence))
            return slice_hold(c, e);
        if (attempt || !poulsback_context_capacity(e) || publication != POULSBACK_PUBLICATION_NOT)
            return e;
        e = slice_reclaim(c, s);
        if (e)
            return e;
    }
    return -EIO;
}

/* The application frame is accepted already: a failed preparation discards what it appended, and a
 * capacity miss retries once after the reclaim. */
static int band_prepare(struct poulsback_context *c, struct poulsback_slice *s)
{
    int e = raw_prepare(c, s);
    for (unsigned attempt = 0; e; attempt++) {
        poulsback_ws_render_discard(s->render);
        if (attempt || !poulsback_context_capacity(e) || (e = slice_reclaim(c, s)))
            break;
        e = raw_prepare(c, s);
    }
    return e;
}

/* A published job's fence is the context's last one, unless its outcome is an error already. */
static int slice_fence(struct poulsback_context *c, struct pipe_fence_handle *fence)
{
    if (!fence || poulsback_fence_error(fence))
        return -EINVAL;
    c->base.screen->fence_reference(c->base.screen, &c->last_fence, fence);
    return 0;
}

int poulsback_context_slice_resolve(struct poulsback_context *c)
{
    struct poulsback_slice *s = c->slice;
    struct pipe_fence_handle *fence = NULL;
    int e = 0;
    if (!s)
        return 0;
    if (s->phase == SLICE_HELD)
        return -EIO;
    if (s->phase == SLICE_STAGING) {
        if (c->frame)
            return 0;
        if (!s->staging_published)
            return poulsback_context_slice_destroy(c);
        s->phase = SLICE_RAW;
    }
    /* a stopped context submits nothing: its destroy gives the slice up */
    if (c->error)
        return c->error;
    /* a refusal keeps its band for the next resolve */
    while (s->phase == SLICE_RAW) {
        e = s->band_prepared ? 0 : band_prepare(c, s);
        if (!e)
            e = slice_publish(c, s, false, &fence);
        if (!e) {
            s->band_prepared = false;
            e = slice_fence(c, fence);
        }
        c->base.screen->fence_reference(c->base.screen, &fence, NULL);
        if (e)
            return e;
        if (++s->band == s->bands)
            s->phase = SLICE_COPY;
    }
    if (s->scratch)
        e = slice_publish(c, s, true, &fence);
    else
        c->base.screen->fence_reference(c->base.screen, &fence, c->last_fence);
    if (!e)
        e = slice_fence(c, fence);
    if (!e)
        e = poulsback_resource_slice_end(s->canonical, &c->base);
    if (!e)
        s->owned = false;
    c->base.screen->fence_reference(c->base.screen, &fence, NULL);
    return e ? e : slice_release(c);
}

int poulsback_context_slice_submit(struct poulsback_context *c, bool split,
                                   struct pipe_fence_handle *fence,
                                   enum poulsback_publication publication, int status)
{
    struct poulsback_slice *s = c->slice;
    if (!s)
        return status;
    if (publication != POULSBACK_PUBLICATION_NOT && (status || !fence))
        return slice_hold(c, status);
    if (status)
        return status;
    s->accepted = true;
    const int e = slice_fence(c, fence);
    if (e)
        return e;
    s->staging_published = true;
    if (split)
        return poulsback_ws_render_publication_prepare(c->render, false);
    s->phase = SLICE_RAW;
    return poulsback_context_slice_resolve(c);
}

int poulsback_context_slice_destroy(struct poulsback_context *c)
{
    struct poulsback_slice *s = c->slice;
    if (!s)
        return 0;
    if (s->owned) {
        /* Accepted without a recorded publication (a failed fence), or held: no known outcome, so
         * the whole graph stays. With recorded parts their work is given up. */
        if (s->accepted && !s->staging_published)
            return -EBUSY;
        if (s->phase == SLICE_HELD)
            return -EIO;
        /* The raw jobs read the volume: they must end first, and a failed one keeps the slice with
         * its context. */
        int e = s->render ? poulsback_ws_render_destroy(s->render) : 0;
        if (e)
            return e;
        s->render = NULL;
        e = poulsback_resource_slice_end(s->canonical, &c->base);
        if (e)
            return e;
        s->owned = false;
    }
    return slice_release(c);
}
