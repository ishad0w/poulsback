// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The wide stage (docs/internals/mesa/frames.md#wide-window-stage): draws and clears of a window or
 * imported colour buffer past 2048 go through a stage image that the 2D core loads and stores. */
#include "poulsback_context_private.h"
#include "poulsback_texture.h"

#define STAGE_MAX 2048u

/* A 32 bpp row of at most POULSBACK_2D_MAX_STRIDE bytes bounds the width at 4064; the 2D core's
 * extent the height at 4095. */
bool poulsback_wide_view_init(uint32_t width, uint32_t height, struct poulsback_wide_view *out)
{
    if ((width <= STAGE_MAX && height <= STAGE_MAX) || !width || !height ||
        width > POULSBACK_2D_MAX_WIDTH_32BPP || height > POULSBACK_2D_MAX_DIM)
        return false;
    *out = (struct poulsback_wide_view){
        width, height, MIN2(width, STAGE_MAX), MIN2(height, STAGE_MAX), 0, 0};
    return true;
}

/* The draw mask's pixel rule (draw_mask_rect): half-integer centres. */
struct sgx535_rect poulsback_wide_mask(const struct poulsback_wide_view *v,
                                       const struct pipe_viewport_state *vp,
                                       const struct pipe_scissor_state *scissor)
{
    int32_t edge[4];
    for (unsigned axis = 0; axis < 2; axis++) {
        const uint32_t pixels = axis ? v->height : v->width;
        const float size = (float)pixels;
        const float scale = fabsf(vp->scale[axis]);
        const float lo = CLAMP(vp->translate[axis] - scale, 0.0f, size);
        const float hi = CLAMP(vp->translate[axis] + scale, 0.0f, size);
        edge[axis] = (int32_t)ceilf(lo - .5f);
        edge[axis + 2u] = (int32_t)ceilf(hi - .5f);
        if (scissor) {
            const unsigned first = axis ? scissor->miny : scissor->minx;
            const unsigned end = axis ? scissor->maxy : scissor->maxx;
            edge[axis] = MAX2(edge[axis], (int32_t)MIN2(first, pixels));
            edge[axis + 2u] = MIN2(edge[axis + 2u], (int32_t)MIN2(end, pixels));
        }
    }
    struct sgx535_rect r = {edge[0], edge[1], edge[2], edge[3]};
    if (r.x1 <= r.x0 || r.y1 <= r.y0)
        r = (struct sgx535_rect){0};
    return r;
}

bool poulsback_wide_inside(const struct poulsback_wide_view *v, const struct sgx535_rect *r)
{
    return r->x1 <= r->x0 || r->y1 <= r->y0 ||
           (r->x0 >= (int32_t)v->x && r->y0 >= (int32_t)v->y &&
            r->x1 <= (int32_t)(v->x + v->stage_width) &&
            r->y1 <= (int32_t)(v->y + v->stage_height));
}

/* One axis: the origins FIRST to LAST whose stage holds LO..HI and that have REACH_LO..REACH_HI at
 * -1024 to 2048, which the vertex range holds; false: none. */
static bool reach_span(int32_t lo, int32_t hi, int32_t reach_lo, int32_t reach_hi, uint32_t stage,
                       uint32_t size, int32_t *first, int32_t *last)
{
    *first = MAX3(hi - (int32_t)stage, 0, reach_hi - 2048);
    *last = MIN3(lo, (int32_t)(size - stage), reach_lo + 1024);
    return *first <= *last;
}
static uint32_t origin(int32_t lo, int32_t hi, int32_t reach_lo, int32_t reach_hi, uint32_t stage,
                       uint32_t size)
{
    uint32_t o = (uint32_t)MAX2(lo, 0);
    const uint32_t aligned = o & ~31u;
    int32_t first, last;
    if ((uint32_t)MAX2(hi, 0) - aligned <= stage)
        o = aligned;
    o = MIN2(o, size - stage);
    return reach_span(lo, hi, reach_lo, reach_hi, stage, size, &first, &last)
               ? (uint32_t)CLAMP((int32_t)o, first, last)
               : o;
}
void poulsback_wide_place(struct poulsback_wide_view *v, const struct sgx535_rect *r,
                          const struct sgx535_rect *reach)
{
    if (r->x1 <= r->x0 || r->y1 <= r->y0)
        return;
    v->x = origin(r->x0, r->x1, reach->x0, reach->x1, v->stage_width, v->width);
    v->y = origin(r->y0, r->y1, reach->y0, reach->y1, v->stage_height, v->height);
}
/* Whether some origin over R keeps REACH in the vertex range on both axes. AT_ORIGIN: the stage's
 * own does, or none. */
static bool reach_axes(const struct poulsback_wide_view *v, const struct sgx535_rect *r,
                       const struct sgx535_rect *reach, bool at_origin)
{
    const int32_t lo[2] = {r->x0, r->y0}, hi[2] = {r->x1, r->y1}, near[2] = {reach->x0, reach->y0},
                  far[2] = {reach->x1, reach->y1};
    const uint32_t stage[2] = {v->stage_width, v->stage_height}, size[2] = {v->width, v->height},
                   o[2] = {v->x, v->y};
    for (unsigned a = 0; a < 2u; a++) {
        int32_t first, last;
        const bool any =
            reach_span(lo[a], hi[a], near[a], far[a], stage[a], size[a], &first, &last);
        if (at_origin ? any && ((int32_t)o[a] < first || (int32_t)o[a] > last) : !any)
            return false;
    }
    return true;
}
bool poulsback_wide_reachable(const struct poulsback_wide_view *v, const struct sgx535_rect *r,
                              const struct sgx535_rect *reach)
{
    return r->x1 <= r->x0 || r->y1 <= r->y0 || reach_axes(v, r, reach, false);
}
bool poulsback_wide_settled(const struct poulsback_wide_view *v, const struct sgx535_rect *r,
                            const struct sgx535_rect *reach)
{
    return poulsback_wide_inside(v, r) &&
           (r->x1 <= r->x0 || r->y1 <= r->y0 || reach_axes(v, r, reach, true));
}
/* Rounded outward, inside +-2^20. */
static struct sgx535_rect bounds_rect(const float low[2], const float high[2])
{
    const float limit = 1048576.0f;
    return (struct sgx535_rect){(int32_t)floorf(CLAMP(low[0], -limit, limit)),
                                (int32_t)floorf(CLAMP(low[1], -limit, limit)),
                                (int32_t)ceilf(CLAMP(high[0], -limit, limit)),
                                (int32_t)ceilf(CLAMP(high[1], -limit, limit))};
}
/* What the vertex range must hold for viewport VP: clipped to -1024 and the drawable's far edge,
 * where the last stage ends. */
static struct sgx535_rect viewport_reach(const struct poulsback_wide_view *v,
                                         const struct pipe_viewport_state *vp)
{
    float low[2], high[2];
    for (unsigned a = 0; a < 2u; a++) {
        low[a] = MAX2(vp->translate[a] - fabsf(vp->scale[a]), -1024.0f);
        high[a] = MIN2(vp->translate[a] + fabsf(vp->scale[a]), (float)(a ? v->height : v->width));
    }
    return bounds_rect(low, high);
}

unsigned poulsback_wide_outside(const struct poulsback_wide_view *v, const struct sgx535_rect *in,
                                struct sgx535_rect out[4])
{
    const struct sgx535_rect r = {MAX2(in->x0, 0), MAX2(in->y0, 0), MIN2(in->x1, (int32_t)v->width),
                                  MIN2(in->y1, (int32_t)v->height)};
    const int32_t sx0 = (int32_t)v->x, sy0 = (int32_t)v->y;
    const int32_t sx1 = sx0 + (int32_t)v->stage_width, sy1 = sy0 + (int32_t)v->stage_height;
    const int32_t my0 = MAX2(r.y0, sy0), my1 = MIN2(r.y1, sy1);
    const struct sgx535_rect parts[4] = {{r.x0, r.y0, r.x1, MIN2(r.y1, sy0)}, /* above the stage */
                                         {r.x0, MAX2(r.y0, sy1), r.x1, r.y1}, /* below */
                                         {r.x0, my0, MIN2(r.x1, sx0), my1},   /* left, beside it */
                                         {MAX2(r.x0, sx1), my0, r.x1, my1}};  /* right */
    unsigned n = 0;
    if (r.x1 <= r.x0 || r.y1 <= r.y0)
        return 0;
    for (unsigned i = 0; i < 4; i++)
        if (parts[i].x1 > parts[i].x0 && parts[i].y1 > parts[i].y0)
            out[n++] = parts[i];
    return n;
}

void poulsback_wide_viewport(const struct poulsback_wide_view *v,
                             const struct pipe_viewport_state *in, struct pipe_viewport_state *out)
{
    *out = *in;
    out->translate[0] -= (float)v->x;
    out->translate[1] -= (float)v->y;
}

static unsigned shifted(unsigned value, uint32_t origin, uint32_t size)
{
    return value > origin ? MIN2(value - origin, size) : 0u;
}
void poulsback_wide_scissor(const struct poulsback_wide_view *v,
                            const struct pipe_scissor_state *in, struct pipe_scissor_state *out)
{
    *out = (struct pipe_scissor_state){(uint16_t)shifted(in->minx, v->x, v->stage_width),
                                       (uint16_t)shifted(in->miny, v->y, v->stage_height),
                                       (uint16_t)shifted(in->maxx, v->x, v->stage_width),
                                       (uint16_t)shifted(in->maxy, v->y, v->stage_height)};
}

unsigned poulsback_wide_plane_slot(const struct poulsback_wide *w, uint32_t x, uint32_t y)
{
    for (unsigned i = 0; i < POULSBACK_WIDE_PLANES; i++)
        if (w->planes[i].plane && w->planes[i].x == x && w->planes[i].y == y)
            return i;
    for (unsigned i = 0; i < POULSBACK_WIDE_PLANES; i++)
        if (!w->planes[i].plane)
            return i;
    return w->next_plane;
}

static bool rect_meets(const struct sgx535_rect *a, const struct sgx535_rect *b)
{
    return a->x0 < a->x1 && a->y0 < a->y1 && b->x0 < b->x1 && b->y0 < b->y1 &&
           MAX2(a->x0, b->x0) < MIN2(a->x1, b->x1) && MAX2(a->y0, b->y0) < MIN2(a->y1, b->y1);
}

static void rect_join(struct sgx535_rect *a, const struct sgx535_rect *b)
{
    if (b->x0 >= b->x1 || b->y0 >= b->y1)
        return;
    if (a->x0 >= a->x1 || a->y0 >= a->y1) {
        *a = *b;
        return;
    }
    *a = (struct sgx535_rect){MIN2(a->x0, b->x0), MIN2(a->y0, b->y0), MAX2(a->x1, b->x1),
                              MAX2(a->y1, b->y1)};
}

const char *poulsback_wide_plane_shadowed(const struct poulsback_wide *w,
                                          const struct sgx535_rect *mask, bool depth, bool stencil)
{
    for (unsigned i = 0; i < POULSBACK_WIDE_PLANES; i++) {
        const struct poulsback_wide_plane *q = &w->planes[i];
        if (i != w->plane && q->plane &&
            ((depth && rect_meets(mask, &q->z_drawn)) ||
             (stencil && rect_meets(mask, &q->s_drawn))))
            return "depth drawn at an overlapping wide stage";
    }
    if ((depth && rect_meets(mask, &w->z_lost)) || (stencil && rect_meets(mask, &w->s_lost)))
        return "depth drawn at a wide stage origin no longer held";
    return NULL;
}

void poulsback_wide_plane_take(struct poulsback_wide *w, unsigned slot, bool stencil)
{
    struct poulsback_wide_plane *p = &w->planes[slot];
    rect_join(&w->z_lost, &p->z_drawn);
    rect_join(&w->s_lost, &p->s_drawn);
    p->x = w->view.x, p->y = w->view.y;
    p->clear_z = w->has_clear_z;
    p->clear_s = stencil && w->has_clear_s;
    p->z_drawn = p->s_drawn = (struct sgx535_rect){0};
    w->next_plane = (slot + 1u) % POULSBACK_WIDE_PLANES;
}

unsigned poulsback_wide_plane_pending(const struct poulsback_wide *w, unsigned skip)
{
    const struct poulsback_wide_plane *p = &w->planes[w->plane];
    return ((p->clear_z ? PIPE_CLEAR_DEPTH : 0u) | (p->clear_s ? PIPE_CLEAR_STENCIL : 0u)) & ~skip;
}

void poulsback_wide_plane_drawn(struct poulsback_wide *w, const struct sgx535_rect *mask,
                                bool depth, bool stencil)
{
    struct poulsback_wide_plane *p = &w->planes[w->plane];
    if (depth)
        rect_join(&p->z_drawn, mask);
    if (stencil)
        rect_join(&p->s_drawn, mask);
}

void poulsback_wide_depth_sync(struct poulsback_wide *w, uint32_t writes)
{
    if (writes == w->depth_seen)
        return;
    w->depth_seen = writes;
    w->has_clear_z = w->has_clear_s = false;
    w->z_lost = w->s_lost =
        (struct sgx535_rect){0, 0, (int32_t)w->view.width, (int32_t)w->view.height};
}

void poulsback_wide_depth_written(struct poulsback_wide *w, uint32_t *writes)
{
    const uint32_t n = p_atomic_inc_return(writes);
    /* another context wrote between this one's last sync and its own write */
    if (n != w->depth_seen + 1u)
        poulsback_wide_depth_sync(w, n);
    else
        w->depth_seen = n;
}

void poulsback_wide_plane_cleared(struct poulsback_wide *w, const struct poulsback_wide_clear *plan)
{
    if (plan->depth) {
        w->has_clear_z = true;
        w->clear_depth = plan->depth_value;
        w->z_lost = (struct sgx535_rect){0};
    }
    if (plan->stencil_whole) {
        w->has_clear_s = true;
        w->clear_stencil = plan->stencil;
        w->s_lost = (struct sgx535_rect){0};
    }
    for (unsigned i = 0; i < POULSBACK_WIDE_PLANES; i++) {
        struct poulsback_wide_plane *q = &w->planes[i];
        if (plan->depth) {
            q->clear_z = q->plane && i != w->plane;
            q->z_drawn = (struct sgx535_rect){0};
        }
        if (plan->stencil_whole) {
            q->clear_s = q->plane && i != w->plane;
            q->s_drawn = (struct sgx535_rect){0};
        }
    }
}

static bool has_stencil(const struct pipe_resource *depth)
{
    return depth && depth->format == PIPE_FORMAT_Z24_UNORM_S8_UINT;
}

static void planes_release(struct poulsback_wide *w)
{
    for (unsigned i = 0; i < POULSBACK_WIDE_PLANES; i++)
        pipe_resource_reference(&w->planes[i].plane, NULL);
    memset(w->planes, 0, sizeof(w->planes));
    w->plane = w->next_plane = 0;
}

/* Drops the planes while the depth stays (a stage of another size): the pixels they drew are lost,
 * and a later use of them is refused. */
static void planes_lose(struct poulsback_wide *w)
{
    for (unsigned i = 0; i < POULSBACK_WIDE_PLANES; i++) {
        rect_join(&w->z_lost, &w->planes[i].z_drawn);
        rect_join(&w->s_lost, &w->planes[i].s_drawn);
    }
    planes_release(w);
}

void poulsback_context_wide_release(struct poulsback_context *c)
{
    struct poulsback_wide *w = &c->wide;
    planes_release(w);
    pipe_resource_reference(&w->window, NULL);
    pipe_resource_reference(&w->depth, NULL);
    pipe_resource_reference(&w->stage, NULL);
    w->active = w->loaded = w->pending = w->depth_bound = false;
    w->fill.fills = 0;
}

void poulsback_context_wide_trim(struct poulsback_context *c)
{
    struct poulsback_wide *w = &c->wide;
    if (w->active)
        return;
    if (w->depth && p_atomic_read(&w->depth->reference.count) == 1) {
        planes_release(w);
        pipe_resource_reference(&w->depth, NULL);
        w->depth_bound = false;
    }
    /* a store refused for capacity keeps them all until a later trim */
    if (w->window && p_atomic_read(&w->window->reference.count) == 1 &&
        !poulsback_context_wide_store(c))
        poulsback_context_wide_release(c);
}

/* Selects the plane of the stage's origin, made or replaced when none stands there, and puts it into
 * FB unless that is NULL. Refused, it changes nothing. */
static int plane_select(struct poulsback_context *c, struct pipe_framebuffer_state *fb)
{
    struct poulsback_wide *w = &c->wide;
    const unsigned slot = poulsback_wide_plane_slot(w, w->view.x, w->view.y);
    struct poulsback_wide_plane *p = &w->planes[slot];
    struct pipe_resource *fresh = NULL;
    if (!p->plane) {
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = w->depth->format,
                                        .width0 = w->view.stage_width,
                                        .height0 = (uint16_t)w->view.stage_height,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_DEPTH_STENCIL};
        fresh = c->base.screen->resource_create(c->base.screen, &t);
        if (!fresh)
            return -ENOMEM;
    }
    if (fb) {
        struct pipe_framebuffer_state next = *fb;
        next.zsbuf.texture = fresh ? fresh : p->plane;
        const int e = poulsback_surface_framebuffer_set(c->base.screen, fb, &next);
        if (e) {
            pipe_resource_reference(&fresh, NULL);
            return e;
        }
    }
    if (fresh)
        p->plane = fresh;
    if (fresh || p->x != w->view.x || p->y != w->view.y)
        poulsback_wide_plane_take(w, slot, has_stencil(w->depth));
    w->plane = slot;
    return 0;
}

int poulsback_context_wide_bind(struct poulsback_context *c,
                                const struct pipe_framebuffer_state *fb,
                                struct pipe_framebuffer_state *staged)
{
    struct poulsback_wide *w = &c->wide;
    struct poulsback_wide_view view;
    const struct pipe_surface *s = &fb->cbufs[0];
    struct pipe_resource *t = fb->nr_cbufs == 1 ? s->texture : NULL;
    struct pipe_resource *z = fb->zsbuf.texture;
    uint32_t stride = 0;
    uint64_t bytes;
    w->active = false;
    /* A drawable whose rows the 2D core cannot move takes no stage: its draws are refused. */
    if (!t || t->target != PIPE_TEXTURE_2D || t->last_level || s->level || s->first_layer ||
        s->last_layer || s->nr_samples > 1 || fb->samples > 1 || s->format != t->format ||
        (t->format != PIPE_FORMAT_B8G8R8A8_UNORM && t->format != PIPE_FORMAT_B8G8R8X8_UNORM) ||
        fb->width != t->width0 || fb->height != t->height0 ||
        !poulsback_wide_view_init(fb->width, fb->height, &view) ||
        poulsback_resource_layout(t, &stride, &bytes) || stride > POULSBACK_2D_MAX_STRIDE ||
        (z && (!poulsback_texture_wide_depth(z) || z->width0 != t->width0 ||
               z->height0 != t->height0 || fb->zsbuf.format != z->format || fb->zsbuf.level ||
               fb->zsbuf.first_layer || fb->zsbuf.last_layer)))
        return 0; /* framebuffer() trims once the binding no longer holds the drawable */
    if (w->window != t || w->view.width != view.width || w->view.height != view.height) {
        const int stored = poulsback_context_wide_store(c);
        if (stored)
            return stored;
        if (!w->stage || w->stage->format != t->format || w->stage->width0 != view.stage_width ||
            w->stage->height0 != view.stage_height) {
            const struct pipe_resource image = {.target = PIPE_TEXTURE_2D,
                                                .format = t->format,
                                                .width0 = view.stage_width,
                                                .height0 = (uint16_t)view.stage_height,
                                                .depth0 = 1,
                                                .array_size = 1,
                                                .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_LINEAR};
            struct pipe_resource *stage = c->base.screen->resource_create(c->base.screen, &image);
            if (!stage)
                return -ENOMEM;
            pipe_resource_reference(&w->stage, NULL);
            w->stage = stage;
            planes_lose(w);
        }
        pipe_resource_reference(&w->window, t);
        w->view = view;
    }
    /* Another context may have drawn into the drawable since. */
    if (!w->pending)
        w->loaded = false;
    /* A binding without the depth (util_blitter's colour blit) keeps it: the planes hold its only
     * pixels. */
    w->depth_bound = z != NULL;
    if (z && w->depth != z) {
        planes_release(w);
        pipe_resource_reference(&w->depth, z);
        /* The planes are this context's own: whatever was drawn or cleared before this binding is
         * lost until the next whole clear. */
        w->has_clear_z = w->has_clear_s = false;
        w->z_lost = w->s_lost = (struct sgx535_rect){0};
        w->depth_seen = 0;
        poulsback_wide_depth_sync(w, p_atomic_read(poulsback_resource_depth_writes(z)));
    }
    if (z) {
        const int e = plane_select(c, NULL);
        if (e)
            return e;
    }
    *staged = *fb;
    staged->width = w->view.stage_width;
    staged->height = w->view.stage_height;
    staged->cbufs[0] = (struct pipe_surface){.format = t->format, .texture = w->stage};
    if (z)
        staged->zsbuf =
            (struct pipe_surface){.format = z->format, .texture = w->planes[w->plane].plane};
    w->active = true;
    return 1;
}

void poulsback_context_wide_states(struct poulsback_context *c)
{
    struct poulsback_wide *w = &c->wide;
    if (w->active) {
        poulsback_wide_viewport(&w->view, &w->viewport, &c->viewport);
        poulsback_wide_scissor(&w->view, &w->scissor, &c->scissor);
        w->moved = true;
    } else if (w->moved) {
        c->viewport = w->viewport;
        c->scissor = w->scissor;
        w->moved = false;
    }
    bool inside = false; /* an edge of the viewport is */
    c->viewport_past = false;
    int32_t edge[4];
    for (unsigned a = 0; a < 2u; a++) {
        const float t = c->viewport.translate[a], s = fabsf(c->viewport.scale[a]),
                    band = POULSBACK_CLIP_BAND * s, reach = band + POULSBACK_SHAPE_REACH,
                    size = (float)(a ? c->fb.height : c->fb.width);
        edge[a] = (int32_t)CLAMP(t - reach, 0.0f, size);
        edge[a + 2u] = (int32_t)ceilf(CLAMP(t + reach, 0.0f, size));
        c->viewport_past |= t - band < POULSBACK_VERTEX_LOW || t + band > POULSBACK_VERTEX_HIGH;
        inside |= t - s > 0.0f || t + s < size;
    }
    const int32_t width = (int32_t)c->fb.width, height = (int32_t)c->fb.height;
    c->mask_reach = 2 * (edge[2] - edge[0]) * (edge[3] - edge[1]) <= width * height
                        ? (struct sgx535_rect){edge[0], edge[1], edge[2], edge[3]}
                        : (struct sgx535_rect){0, 0, width, height};
    c->viewport_apart = c->viewport_past || (inside && !w->active);
    c->state_serial++;
}

void poulsback_context_wide_fragment(const struct poulsback_context *c,
                                     struct poulsback_fragment_state *s)
{
    if (!c->wide.active)
        return;
    s->height = c->wide.view.height - c->wide.view.y;
    s->frag_x = c->wide.view.x;
}

/* Clears the bound plane to the last whole clears' values where that is still due, without SKIP's
 * buffers. A depth-only clear in SKIP keeps the stencil that a due stencil clear gives first. */
static int plane_ready(struct poulsback_context *c, unsigned skip)
{
    struct poulsback_wide *w = &c->wide;
    const unsigned run = w->depth_bound ? poulsback_wide_plane_pending(w, skip) : 0u;
    if (!run)
        return 0;
    const int e = poulsback_context_stage_clear(c, run, w->clear_depth, w->clear_stencil);
    if (!e) {
        w->planes[w->plane].clear_z &= !(run & PIPE_CLEAR_DEPTH);
        w->planes[w->plane].clear_s &= !(run & PIPE_CLEAR_STENCIL);
    }
    return e;
}

int poulsback_context_wide_plane_use(struct poulsback_context *c, const struct sgx535_rect *mask,
                                     bool use_z, bool use_s, bool write_z, bool write_s)
{
    struct poulsback_wide *w = &c->wide;
    if (!w->depth_bound || (!use_z && !use_s))
        return 0;
    use_s &= has_stencil(w->depth);
    write_s &= has_stencil(w->depth);
    uint32_t *writes = poulsback_resource_depth_writes(w->depth);
    poulsback_wide_depth_sync(w, p_atomic_read(writes));
    const char *refusal = poulsback_wide_plane_shadowed(w, mask, use_z, use_s);
    if (refusal) {
        c->refusal = refusal;
        return -EOPNOTSUPP;
    }
    poulsback_wide_plane_drawn(w, mask, write_z, write_s);
    if (write_z || write_s)
        poulsback_wide_depth_written(w, writes);
    return 0;
}

/* Submits the open frame, stores the stage and moves it over R. */
static int move(struct poulsback_context *c, const struct sgx535_rect *r,
                const struct sgx535_rect *reach)
{
    struct poulsback_wide *w = &c->wide;
    int e = poulsback_context_flush_frame(c);
    if (!e)
        e = poulsback_context_wide_store(c);
    if (e)
        return e;
    const struct poulsback_wide_view from = w->view;
    poulsback_wide_place(&w->view, r, reach);
    w->loaded = false;
    if (w->depth_bound && (e = plane_select(c, &c->fb))) {
        w->view = from; /* where the bound plane, the viewport and the scissor have it */
        return e;
    }
    POULSBACK_TRACE("wide: stage %ux%u at %u,%u of %ux%u\n", w->view.stage_width,
                    w->view.stage_height, w->view.x, w->view.y, w->view.width, w->view.height);
    poulsback_context_wide_states(c);
    return 0;
}

bool poulsback_wide_vertex_rect(const struct poulsback_wide_view *v, const struct sgx535_rect *mask,
                                const float low[2], const float high[2], struct sgx535_rect *out)
{
    int32_t edge[4];
    for (unsigned a = 0; a < 2u; a++) {
        if (!(low[a] <= high[a]) || !isfinite(low[a]) || !isfinite(high[a]))
            return false;
        const float extent = (float)(a ? v->height : v->width);
        edge[a] = (int32_t)ceilf(CLAMP(low[a], 0.0f, extent) - .5f);
        edge[a + 2u] = (int32_t)ceilf(CLAMP(high[a], 0.0f, extent) - .5f);
    }
    *out = (struct sgx535_rect){MAX2(edge[0], mask->x0), MAX2(edge[1], mask->y0),
                                MIN2(edge[2], mask->x1), MIN2(edge[3], mask->y1)};
    if (out->x1 <= out->x0 || out->y1 <= out->y0) {
        *out = (struct sgx535_rect){0};
        return true;
    }
    if ((uint32_t)(out->x1 - out->x0) > v->stage_width ||
        (uint32_t)(out->y1 - out->y0) > v->stage_height)
        return false;
    struct poulsback_wide_view moved = *v;
    const struct sgx535_rect reach = bounds_rect(low, high);
    if (!poulsback_wide_settled(v, out, &reach))
        poulsback_wide_place(&moved, out, &reach);
    return low[0] >= (float)moved.x - 1024.0f && high[0] <= (float)moved.x + 2048.0f &&
           low[1] >= (float)moved.y - 1024.0f && high[1] <= (float)moved.y + 2048.0f;
}

unsigned poulsback_wide_tiles(const struct poulsback_wide_view *v, const struct sgx535_rect *r,
                              struct sgx535_rect out[4])
{
    unsigned n = 0;
    for (int32_t y = r->y0; y < r->y1; y += (int32_t)v->stage_height)
        for (int32_t x = r->x0; x < r->x1; x += (int32_t)v->stage_width) {
            if (n == 4u)
                return 0;
            out[n++] = (struct sgx535_rect){x, y, MIN2(x + (int32_t)v->stage_width, r->x1),
                                            MIN2(y + (int32_t)v->stage_height, r->y1)};
        }
    return n;
}

/* Splits an axis-aligned rectangle with affine attributes that no one stage holds into tiles. */
static int rect_tiles(struct poulsback_context *c, const struct pipe_draw_info *info,
                      const struct pipe_draw_start_count_bias *draws, unsigned n,
                      const struct sgx535_rect *mask)
{
    struct poulsback_wide *w = &c->wide;
    const struct state *vs = c->bound[VS], *raster = c->bound[RASTER];
    float pw = 0.0f;
    uint32_t clamped = 0, colour = 0;
    /* A tile's fan has edges of its own, which lines or points would draw and a user clip plane
     * would cut. */
    if (raster && (raster->u.raster.fill_front != PIPE_POLYGON_MODE_FILL ||
                   raster->u.raster.fill_back != PIPE_POLYGON_MODE_FILL ||
                   raster->u.raster.clip_plane_enable))
        return -EOPNOTSUPP;
    const int input =
        vs && vs->u.vs.gpu
            ? poulsback_vertex_shader_position_passed(vs->u.vs.gpu, &pw, &clamped, &colour)
            : -1;
    /* Under flat shading a fan would take its own provoking corner: exact only where the colours'
     * inputs are the same at every vertex. */
    const uint32_t same = raster && raster->u.raster.flatshade ? colour : 0;
    if (input < 0 || n != 1 ||
        poulsback_vertex_rect_read(c, info, draws, (unsigned)input, pw, clamped, same, &w->viewport,
                                   &w->rect))
        return -EOPNOTSUPP;
    const float low[2] = {w->rect.x0, w->rect.y0}, high[2] = {w->rect.x1, w->rect.y1};
    struct sgx535_rect pixels;
    (void)poulsback_wide_vertex_rect(&w->view, mask, low, high, &pixels);
    if (pixels.x1 <= pixels.x0 || pixels.y1 <= pixels.y0) {
        w->tile_count = 0;
        return 0;
    }
    w->tile_count = poulsback_wide_tiles(&w->view, &pixels, w->tiles);
    return w->tile_count ? 0 : -EOPNOTSUPP;
}

/* MASK's pixels that the draw's vertices cover, from a position the vertex program passes through;
 * -EOPNOTSUPP where one stage does not hold them. */
static int vertex_rect(struct poulsback_context *c, const struct pipe_draw_info *info,
                       const struct pipe_draw_start_count_bias *draws, unsigned n,
                       const struct sgx535_rect *mask, struct sgx535_rect *out,
                       struct sgx535_rect *reach)
{
    struct poulsback_wide *w = &c->wide;
    const struct state *vs = c->bound[VS];
    float zw[2], low[2], high[2];
    uint32_t scanned;
    const int input =
        vs && vs->u.vs.gpu ? poulsback_vertex_shader_position_input(vs->u.vs.gpu, zw) : -1;
    if (input < 0 || !(zw[1] > 0.0f) || !info->instance_count ||
        poulsback_vertex_input_bounds(c, info, draws, n, (unsigned)input, 4096u, low, high,
                                      &scanned))
        return -EOPNOTSUPP;
    /* either sign of scale */
    for (unsigned a = 0; a < 2u; a++) {
        const float p = low[a] / zw[1] * w->viewport.scale[a] + w->viewport.translate[a],
                    q = high[a] / zw[1] * w->viewport.scale[a] + w->viewport.translate[a];
        low[a] = MIN2(p, q), high[a] = MAX2(p, q);
    }
    if (!poulsback_wide_vertex_rect(&w->view, mask, low, high, out))
        return -EOPNOTSUPP;
    *reach = bounds_rect(low, high);
    return 0;
}

int poulsback_context_wide_draw(struct poulsback_context *c, const struct pipe_draw_info *info,
                                const struct pipe_draw_start_count_bias *draws, unsigned n)
{
    struct poulsback_wide *w = &c->wide;
    const struct state *raster = c->bound[RASTER];
    struct sgx535_rect mask =
        w->replay ? w->tile
                  : poulsback_wide_mask(&w->view, &w->viewport,
                                        raster && raster->u.raster.scissor ? &w->scissor : NULL);
    const struct state *z = c->bound[DEPTH];
    struct sgx535_rect reach = w->replay ? w->tile : viewport_reach(&w->view, &w->viewport);
    /* A mask larger than the stage, or a viewport that no origin over the mask keeps in the vertex
     * range (Mesa's whole-drawable quads under a scissor): the vertices decide. */
    w->narrowed = !w->replay && ((uint32_t)(mask.x1 - mask.x0) > w->view.stage_width ||
                                 (uint32_t)(mask.y1 - mask.y0) > w->view.stage_height ||
                                 !poulsback_wide_reachable(&w->view, &mask, &reach));
    if (w->narrowed && vertex_rect(c, info, draws, n, &mask, &mask, &reach)) {
        if (!rect_tiles(c, info, draws, n, &mask))
            return POULSBACK_WIDE_REPLAY;
        c->refusal = "a draw past the wide stage";
        return -EOPNOTSUPP;
    }
    /* the vertices reach no pixel of the mask; clamped, they might */
    if (w->narrowed && (mask.x1 <= mask.x0 || mask.y1 <= mask.y0)) {
        w->tile_count = 0;
        return POULSBACK_WIDE_REPLAY;
    }
    int e = poulsback_wide_settled(&w->view, &mask, &reach) ? 0 : move(c, &mask, &reach);
    if (!e)
        e = plane_ready(c, 0);
    if (!e && z) {
        const struct pipe_depth_stencil_alpha_state *d = &z->u.depth;
        const bool write_s = (d->stencil[0].enabled && d->stencil[0].writemask) ||
                             (d->stencil[1].enabled && d->stencil[1].writemask);
        e = poulsback_context_wide_plane_use(c, &mask, d->depth_enabled, d->stencil[0].enabled,
                                             d->depth_enabled && d->depth_writemask, write_s);
    }
    return e;
}

static int wide_job(struct poulsback_context *c, struct pipe_resource *dst,
                    struct pipe_resource *src, const struct poulsback_engine_copy *copy)
{
    enum poulsback_publication publication;
    int e = poulsback_context_image_job(c, dst, src, copy, &publication);
    /* once more after a reclaim */
    if (e && publication == POULSBACK_PUBLICATION_NOT && poulsback_context_capacity(e) &&
        !poulsback_context_reclaim(c))
        e = poulsback_context_image_job(c, dst, src, copy, &publication);
    return e;
}

int poulsback_context_wide_clear(struct poulsback_context *c, unsigned buffers, uint32_t colors,
                                 uint8_t stencil_mask, const struct pipe_scissor_state *s,
                                 const union pipe_color_union *value, double depth,
                                 unsigned stencil, struct pipe_scissor_state *inner, bool *empty)
{
    static const unsigned shifts[4] = {16, 8, 0, 24};
    struct poulsback_wide *w = &c->wide;
    const struct sgx535_rect all = {0, 0, (int32_t)w->view.width, (int32_t)w->view.height};
    struct sgx535_rect r = all, out[4];
    /* A pending store goes first: refused, it refuses the clear before anything changes. */
    int e = poulsback_context_wide_store(c);
    if (e)
        return e;
    if (s)
        r = (struct sgx535_rect){
            (int32_t)MIN2(s->minx, w->view.width), (int32_t)MIN2(s->miny, w->view.height),
            (int32_t)MIN2(s->maxx, w->view.width), (int32_t)MIN2(s->maxy, w->view.height)};
    *empty = r.x1 <= r.x0 || r.y1 <= r.y0;
    if (*empty)
        return 0;
    const bool whole = !memcmp(&r, &all, sizeof(r));
    if (!poulsback_wide_inside(&w->view, &r) && (uint32_t)(r.x1 - r.x0) <= w->view.stage_width &&
        (uint32_t)(r.y1 - r.y0) <= w->view.stage_height && (e = move(c, &r, &r)))
        return e;
    const unsigned n = poulsback_wide_outside(&w->view, &r, out);
    if (n && (buffers & PIPE_CLEAR_DEPTHSTENCIL) && !whole) {
        c->refusal = "a part depth or stencil clear across the wide stage";
        return -EOPNOTSUPP;
    }
    if (n && (buffers & PIPE_CLEAR_COLOR0) &&
        ((colors & PIPE_MASK_RGBA) != PIPE_MASK_RGBA || !value)) {
        c->refusal = "a masked colour clear across the wide stage";
        return -EOPNOTSUPP;
    }
    /* A whole clear is every plane's. GL applies the stencil writemask to a stencil clear, so only
     * a full one is whole. */
    const bool whole_z = whole && (buffers & PIPE_CLEAR_DEPTH) && w->depth_bound;
    const bool whole_s = whole && (buffers & PIPE_CLEAR_STENCIL) && stencil_mask == 0xffu &&
                         w->depth_bound && has_stencil(w->depth);
    const unsigned skip = (whole_z ? PIPE_CLEAR_DEPTH : 0u) | (whole_s ? PIPE_CLEAR_STENCIL : 0u);
    if ((e = plane_ready(c, skip)))
        return e;
    const bool part_z = (buffers & PIPE_CLEAR_DEPTH) && !whole_z;
    const bool part_s = (buffers & PIPE_CLEAR_STENCIL) && !whole_s;
    if ((e = poulsback_context_wide_plane_use(c, &r, part_z, part_s, part_z, part_s)))
        return e;
    w->plan = (struct poulsback_wide_clear){.depth = whole_z,
                                            .stencil_whole = whole_s,
                                            .depth_value = depth,
                                            .stencil = (uint8_t)stencil,
                                            .planned = true};
    if (n && (buffers & PIPE_CLEAR_COLOR0)) {
        /* GL clamps the colour; the pixel is the 2D core's ARGB8888 word. */
        w->plan.fill.fills = n;
        for (unsigned i = 0; i < 4; i++)
            w->plan.fill.pixel |= (uint32_t)float_to_ubyte(value->f[i]) << shifts[i];
        for (unsigned i = 0; i < n; i++) {
            const struct sgx535_rect *part = &out[i];
            w->plan.fill.fill[i] =
                (struct poulsback_2d_rect){part->x0, part->y0, (uint32_t)(part->x1 - part->x0),
                                           (uint32_t)(part->y1 - part->y0)};
        }
    }
    const struct sgx535_rect stage = {MAX2(r.x0, (int32_t)w->view.x),
                                      MAX2(r.y0, (int32_t)w->view.y),
                                      MIN2(r.x1, (int32_t)(w->view.x + w->view.stage_width)),
                                      MIN2(r.y1, (int32_t)(w->view.y + w->view.stage_height))};
    *empty = stage.x1 <= stage.x0 || stage.y1 <= stage.y0;
    if (!*empty)
        *inner = (struct pipe_scissor_state){
            (uint16_t)(stage.x0 - (int32_t)w->view.x), (uint16_t)(stage.y0 - (int32_t)w->view.y),
            (uint16_t)(stage.x1 - (int32_t)w->view.x), (uint16_t)(stage.y1 - (int32_t)w->view.y)};
    return 0;
}

int poulsback_context_wide_clear_commit(struct poulsback_context *c, int status)
{
    struct poulsback_wide *w = &c->wide;
    const struct poulsback_wide_clear plan = w->plan;
    w->plan.planned = false;
    if (!plan.planned || status)
        return status;
    /* Another context's planes see the depth written; a buffer this clear leaves out keeps another
     * context's loss. */
    if ((plan.depth || plan.stencil_whole) && w->depth) {
        uint32_t *writes = poulsback_resource_depth_writes(w->depth);
        poulsback_wide_depth_sync(w, p_atomic_read(writes));
        poulsback_wide_plane_cleared(w, &plan);
        poulsback_wide_depth_written(w, writes);
    } else {
        poulsback_wide_plane_cleared(w, &plan);
    }
    if (!plan.fill.fills)
        return 0;
    /* one job: sent whole or pending whole */
    w->fill = plan.fill;
    const int e = poulsback_context_wide_store(c);
    return poulsback_context_capacity(e) ? 0 : e;
}

int poulsback_context_wide_load(struct poulsback_context *c)
{
    struct poulsback_wide *w = &c->wide;
    if (!w->stage || c->scene_target != w->stage || w->loaded || !c->color_load)
        return 0;
    const struct poulsback_engine_copy copy = {
        0, 0, (int32_t)w->view.x, (int32_t)w->view.y, w->view.stage_width, w->view.stage_height};
    const int e = wide_job(c, w->stage, w->window, &copy);
    w->loaded = !e;
    return e;
}

int poulsback_context_wide_store(struct poulsback_context *c)
{
    struct poulsback_wide *w = &c->wide;
    if (w->fill.fills) {
        const int e = wide_job(c, w->window, w->window, &w->fill);
        if (e) {
            if (poulsback_context_capacity(e))
                c->refusal = "wide clear fill awaits room";
            return e;
        }
        w->fill.fills = 0;
    }
    if (!w->pending)
        return 0;
    const struct poulsback_engine_copy copy = {(int32_t)w->view.x,  (int32_t)w->view.y,  0, 0,
                                               w->view.stage_width, w->view.stage_height};
    const int e = wide_job(c, w->window, w->stage, &copy);
    if (!e) {
        w->pending = false;
        return 0;
    }
    if (poulsback_context_capacity(e))
        c->refusal = "wide stage store awaits room";
    return e;
}

int poulsback_context_wide_frame_stored(struct poulsback_context *c)
{
    struct poulsback_wide *w = &c->wide;
    if (!w->stage || c->scene_target != w->stage)
        return 0;
    /* the stage holds the newest pixels until its store */
    w->pending = w->loaded = true;
    const int e = poulsback_context_wide_store(c);
    return poulsback_context_capacity(e) ? 0 : e;
}
