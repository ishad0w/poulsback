// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Frame objects: rectangles with ISP words of their own (stencil clears, draw masks, partial
 * clears) and the load draw. */

#include "poulsback_context_private.h"

#include "poulsback_metrics.h"
#include <errno.h>
#include <string.h>

struct pipe_resource *poulsback_context_create_target(struct pipe_screen *screen, unsigned width,
                                                      unsigned height, unsigned bind)
{
    const struct pipe_resource image = {.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                        .width0 = width,
                                        .height0 = height,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = bind | PIPE_BIND_RENDER_TARGET | PIPE_BIND_LINEAR};
    return screen->resource_create(screen, &image);
}

int poulsback_context_depth_sink_prepare(struct poulsback_context *c)
{
    struct pipe_resource *previous = c->depth_only_sink;
    if (previous && previous->width0 == c->fb.width && previous->height0 == c->fb.height)
        return 0;
    struct pipe_resource *next =
        poulsback_context_create_target(c->base.screen, c->fb.width, c->fb.height, 0);
    if (!next)
        return -ENOMEM;
    pipe_resource_reference(&c->depth_only_sink, NULL);
    c->depth_only_sink = next;
    return 0;
}

/* The solid template's colour. A shape's program never runs in a draw's group, whose own pixel
 * state follows. */
const uint32_t poulsback_template_uniforms[4] = {0, 0, 0, 0x3f800000u};
/* A quad over a target rectangle at clip-space Z, unculled; COLOUR is four F32 words, NULL the
 * default. */
static int rect_object(struct poulsback_context *c, const struct poulsback_rect_object *o)
{
    const struct sgx535_rect *r = &o->rect;
    const float z = o->z;
    const float w = (float)c->fb.width, h = (float)c->fb.height;
    const float x0 = 2.0f * (float)r->x0 / w - 1.0f, x1 = 2.0f * (float)r->x1 / w - 1.0f;
    const float top = 1.0f - 2.0f * (float)r->y0 / h, bottom = 1.0f - 2.0f * (float)r->y1 / h;
    const float quad[6][4] = {{x0, bottom, z, 1}, {x1, bottom, z, 1}, {x1, top, z, 1},
                              {x0, bottom, z, 1}, {x1, top, z, 1},    {x0, top, z, 1}};
    static const struct sgx535_rect none;
    uint32_t words[6][4];
    memcpy(words, quad, sizeof(words));
    return poulsback_ws_render_draw(
        c->render, &o->shape,
        &(struct poulsback_frame_vertices){.count = 6,
                                           .clip = words[0],
                                           .isp_groups = o->isp_groups,
                                           .isp = o->isp,
                                           .cover = o->mask || o->offset ? &none : r});
}
/* Plans on copies of the mask and stencil state: nothing is appended before the plan is
 * reserved. The objects past COUNT stay unset, and COVER but for a draw. */
static void object_plan_begin(struct poulsback_context *c, struct poulsback_object_plan *p)
{
    p->count = 0;
    p->changes = 0;
    p->mask_cut = c->mask_cut;
    p->mask = c->mask;
    p->stencil_ready = c->stencil_ready;
    p->stencil_dirty = c->stencil_dirty;
    p->stencil_value = c->stencil_value;
}
static int object_plan_rect(struct poulsback_context *c, struct poulsback_object_plan *p,
                            const struct sgx535_rect *r, float z, const uint32_t *colour,
                            const struct sgx535_isp_words *isp, uint32_t groups)
{
    if (p->count == ARRAY_SIZE(p->object))
        return -E2BIG;
    struct poulsback_rect_object *o = &p->object[p->count++];
    *o = (struct poulsback_rect_object){
        .rect = *r, .z = z, .isp_groups = groups, .isp = {isp->ispa, isp->ispb, isp->ispc}};
    memcpy(o->colour, colour ? colour : poulsback_template_uniforms, sizeof(o->colour));
    return poulsback_context_frame_shape(c, POULSBACK_FRAME_SOLID, o->colour, true, &o->shape);
}
/* A plan cuts the mask last, so one that is cut before it has the context's box. */
static int object_plan_mask_change(struct poulsback_context *c, struct poulsback_object_plan *p,
                                   const struct sgx535_rect *to)
{
    struct sgx535_mask_object o[SGX535_MASK_OBJECTS];
    const struct sgx535_draw_mask from = {p->mask, c->mask_box};
    struct sgx535_draw_mask next = {to ? *to : p->mask, c->mask_reach};
    const int n = sgx535_draw_mask_objects(p->mask_cut ? &from : NULL, to ? &next : NULL,
                                           c->fb.width, c->fb.height, o);
    if (n < 0)
        return -EOPNOTSUPP;
    for (int i = 0; i < n; ++i) {
        const struct sgx535_isp_words isp = {o[i].ispa, o[i].ispb, o[i].ispc};
        int e = object_plan_rect(c, p, &o[i].rect, 0.0f, NULL, &isp, 7);
        if (e)
            return e;
        p->object[p->count - 1u].mask = true;
    }
    p->mask_cut = to != NULL;
    p->mask = next.pass, p->mask_box = next.box;
    p->changes++;
    return 0;
}
/* The draw mask becomes TO, NULL being the whole target: nothing for the draws after the first. */
static int object_plan_mask(struct poulsback_context *c, struct poulsback_object_plan *p,
                            const struct sgx535_rect *to)
{
    const bool same = p->mask_cut ? to && !memcmp(&p->mask, to, sizeof(*to)) &&
                                        poulsback_rect_holds(&c->mask_box, &c->mask_reach)
                                  : !to;
    return same ? 0 : object_plan_mask_change(c, p, to);
}
static int object_plan_full(struct poulsback_context *c, struct poulsback_object_plan *p,
                            const struct sgx535_isp_state *state, uint32_t groups)
{
    const struct sgx535_rect all = {0, 0, (int32_t)c->fb.width, (int32_t)c->fb.height};
    struct sgx535_isp_words words;
    return sgx535_isp_words(c->core, state, &words)
               ? object_plan_rect(c, p, &all, 0.0f, NULL, &words, groups)
               : -EINVAL;
}
/* The offset of the bound rasterizer for the draw to come. A frame's first one is there from the
 * start of each of its renders; another one is an object before each draw that has it, so that
 * in a scene rendered in parts only the draw, or pair of faces, that is cut can lose it. */
static int object_plan_offset(struct poulsback_context *c, struct poulsback_object_plan *p)
{
    const struct pipe_rasterizer_state *r = &c->bound[RASTER]->u.raster;
    const struct sgx535_rect all = {0, 0, (int32_t)c->fb.width, (int32_t)c->fb.height};
    uint32_t *w = p->offset;
    sgx545_isp_offset(r->offset_scale, r->offset_units, w);
    if (c->offset_set && !memcmp(c->offset, w, sizeof(c->offset)) &&
        !memcmp(c->offset_first, w, sizeof(c->offset_first)))
        return 0;
    p->changes |= POULSBACK_PLAN_OFFSET;
    if (!c->offset_set)
        return 0;
    const struct sgx535_isp_words isp = {sgx545_isp_offset_object(w), w[1], w[2]};
    const int e = object_plan_rect(c, p, &all, 0.0f, NULL, &isp, 7);
    if (!e)
        p->object[p->count - 1u].offset = true;
    return e;
}
static int object_plan_inert(struct poulsback_context *c, struct poulsback_object_plan *p)
{
    const struct sgx535_isp_state state = {.front_ccw = 1, .no_color = 1};
    return object_plan_full(c, p, &state, 3);
}
static int object_plan_stencil(struct poulsback_context *c, struct poulsback_object_plan *p)
{
    const struct sgx535_isp_stencil s = {PIPE_FUNC_ALWAYS, p->stencil_value, 0xff, 0xff, 0, 0, 2};
    const struct sgx535_isp_state state = {
        .stencil_test = 1, .front = s, .back = s, .front_ccw = 1, .no_color = 1};
    int e = object_plan_mask(c, p, NULL);
    if (!e)
        e = object_plan_full(c, p, &state, 7);
    if (!e)
        p->stencil_ready = true;
    return e;
}
/* The scissor's unsigned value as the signed coordinate it stands for. */
static int32_t rect_coord(unsigned value)
{
    return value <= INT32_MAX ? (int32_t)value : (int32_t)((int64_t)value - INT64_C(4294967296));
}
/* The pixels whose centres the viewport, and the scissor when SCISSOR, holds. */
static void draw_mask_rect(const struct poulsback_context *c, bool scissor, struct sgx535_rect *to)
{
    int32_t edge[4];
    for (unsigned axis = 0; axis < 2; axis++) {
        const float size = (float)(axis ? c->fb.height : c->fb.width);
        const float scale = fabsf(c->viewport.scale[axis]);
        const float lo = CLAMP(c->viewport.translate[axis] - scale, 0.0f, size);
        const float hi = CLAMP(c->viewport.translate[axis] + scale, 0.0f, size);
        edge[axis] = (int32_t)ceilf(lo - .5f);
        edge[axis + 2u] = (int32_t)ceilf(hi - .5f);
    }
    *to = (struct sgx535_rect){edge[0], edge[1], edge[2], edge[3]};
    if (scissor) {
        to->x0 = rect_coord(MAX2((unsigned)to->x0, c->scissor.minx));
        to->y0 = rect_coord(MAX2((unsigned)to->y0, c->scissor.miny));
        to->x1 = rect_coord(MIN2((unsigned)to->x1, c->scissor.maxx));
        to->y1 = rect_coord(MIN2((unsigned)to->y1, c->scissor.maxy));
    }
    if (c->banded) {
        to->x0 = MAX2(to->x0, c->band.x0), to->y0 = MAX2(to->y0, c->band.y0);
        to->x1 = MIN2(to->x1, c->band.x1), to->y1 = MIN2(to->y1, c->band.y1);
    }
    if (to->x1 <= to->x0 || to->y1 <= to->y0)
        *to = (struct sgx535_rect){0};
}
static bool draw_mask_cut(const struct poulsback_context *c, bool scissor, struct sgx535_rect *to)
{
    const struct sgx535_rect all = {0, 0, (int32_t)c->fb.width, (int32_t)c->fb.height};
    draw_mask_rect(c, scissor, to);
    return memcmp(to, &all, sizeof(*to)) != 0;
}
void poulsback_context_draw_mask(const struct poulsback_context *c, struct sgx535_rect *to)
{
    draw_mask_rect(c, c->bound[RASTER]->u.raster.scissor, to);
}
uint64_t poulsback_context_draw_pixels(const struct poulsback_context *c)
{
    struct sgx535_rect to;
    draw_mask_rect(c, c->bound[RASTER]->u.raster.scissor, &to);
    if (c->wide.active && c->wide.replay) {
        /* A replayed tile's fan covers its tile alone, and is charged for that. */
        const int32_t x = (int32_t)c->wide.view.x, y = (int32_t)c->wide.view.y;
        to.x0 = MAX2(to.x0, c->wide.tile.x0 - x), to.y0 = MAX2(to.y0, c->wide.tile.y0 - y);
        to.x1 = MIN2(to.x1, c->wide.tile.x1 - x), to.y1 = MIN2(to.y1, c->wide.tile.y1 - y);
        if (to.x1 <= to.x0 || to.y1 <= to.y0)
            return 0;
    }
    return (uint64_t)(to.x1 - to.x0) * (uint64_t)(to.y1 - to.y0);
}
bool poulsback_context_draw_mask_cut(const struct poulsback_context *c, bool scissor)
{
    struct sgx535_rect to;
    return draw_mask_cut(c, scissor, &to);
}
int poulsback_context_objects_draw_prepare(struct poulsback_context *c, uint8_t wants, bool scissor,
                                           bool loaded, struct poulsback_object_plan *p)
{
    struct sgx535_rect to;
    object_plan_begin(c, p);
    if (loaded) {
        p->mask_cut = false, p->stencil_ready = true;
        p->stencil_dirty |= poulsback_surface_mixed(&c->fb) != POULSBACK_MIXED_NONE;
    }
    if (wants) {
        int e = 0;
        if (wants & POULSBACK_WANTS_STENCIL) {
            if (c->swap_depth.partial)
                poulsback_context_swap_depth_stencil(c);
            else
                c->swap_depth.stencil_used = true;
            e = p->stencil_ready ? 0 : object_plan_stencil(c, p);
        }
        if (!e && (wants & POULSBACK_WANTS_OFFSET))
            e = object_plan_offset(c, p);
        if (e)
            return e;
    }
    const bool cut = draw_mask_cut(c, scissor, &to);
    POULSBACK_TRACE("mask: draw target %ux%u rect %d,%d,%d,%d scissor %u\n", c->fb.width,
                    c->fb.height, to.x0, to.y0, to.x1, to.y1, (unsigned)scissor);
    p->cover = to;
    return object_plan_mask(c, p, cut ? &to : NULL);
}
static int poulsback_context_prepare_objects(struct poulsback_context *c,
                                             const struct poulsback_object_plan *p)
{
    return poulsback_context_operation_prepare(c, NULL, p, NULL, 0, 0);
}
/* What the emitted plan P changed but for the state that every plan holds. */
static void plan_changes(struct poulsback_context *c, const struct poulsback_object_plan *p)
{
    const uint32_t mask_changes = p->changes & ~POULSBACK_PLAN_OFFSET;
    if (p->changes & POULSBACK_PLAN_OFFSET) {
        if (!c->offset_set) {
            poulsback_ws_render_offset(c->render, p->offset);
            memcpy(c->offset_first, p->offset, sizeof(c->offset_first));
        }
        c->offset_set = true;
        memcpy(c->offset, p->offset, sizeof(c->offset));
    }
    if (mask_changes) {
        uint32_t objects = 0;
        uint64_t pixels = 0;
        for (uint32_t i = 0; i < p->count; ++i)
            if (p->object[i].mask) {
                const struct sgx535_rect *r = &p->object[i].rect;
                objects++, pixels += (uint64_t)(r->x1 - r->x0) * (uint64_t)(r->y1 - r->y0);
            }
        poulsback_metrics_mask(mask_changes, objects, pixels);
        c->mask_box = p->mask_box;
    }
}
int poulsback_context_objects_emit(struct poulsback_context *c,
                                   const struct poulsback_object_plan *p)
{
    for (uint32_t i = 0; i < p->count; ++i) {
        const struct poulsback_rect_object *o = &p->object[i];
        /* the draws before were cut by the context's mask, which these objects may change */
        if (!i && c->swap_depth.partial)
            poulsback_context_swap_depth_used(c);
        int e = rect_object(c, o);
        if (e) {
            /* After the first rectangle nothing can be drawn again. */
            fail(c, e);
            return e;
        }
    }
    if (p->changes)
        plan_changes(c, p);
    c->mask_cut = p->mask_cut, c->mask = p->mask;
    c->job_mask_cut |= p->mask_cut;
    c->stencil_ready = p->stencil_ready, c->stencil_dirty = p->stencil_dirty;
    c->stencil_value = p->stencil_value;
    return 0;
}
int poulsback_context_inert_object(struct poulsback_context *c)
{
    struct poulsback_object_plan p;
    object_plan_begin(c, &p);
    int e = object_plan_inert(c, &p);
    if (!e)
        e = poulsback_context_prepare_objects(c, &p);
    return e ? e : poulsback_context_objects_emit(c, &p);
}
static int object_plan_clear(struct poulsback_context *c, unsigned buffers, uint32_t colors,
                             uint8_t stencil_mask, const struct pipe_scissor_state *s,
                             const union pipe_color_union *value, double depth, unsigned stencil,
                             bool loaded, struct poulsback_object_plan *p)
{
    const bool colour = buffers & PIPE_CLEAR_COLOR0, zs = c->fb.zsbuf.texture != NULL,
               d = zs && (buffers & PIPE_CLEAR_DEPTH),
               st = zs && c->fb.zsbuf.format == PIPE_FORMAT_Z24_UNORM_S8_UINT &&
                    (buffers & PIPE_CLEAR_STENCIL) && stencil_mask;
    const struct sgx535_isp_stencil face = {
        PIPE_FUNC_ALWAYS, (uint8_t)stencil, 0xff, stencil_mask, 0, 0, 2};
    const struct sgx535_isp_state state = {.depth_test = d,
                                           .depth_func = PIPE_FUNC_ALWAYS,
                                           .depth_write = d,
                                           .stencil_test = st,
                                           .front = face,
                                           .back = face,
                                           .front_ccw = 1,
                                           .colormask = colour ? 15 : 0,
                                           .no_color = !colour};
    const struct sgx535_rect r = poulsback_scissor_rect(s, c->fb.width, c->fb.height);
    uint32_t words[4] = {0};
    struct sgx535_isp_words w;
    if (!c->frame || (!c->frame_cleared && !loaded) ||
        (colour && (!value || (colors & PIPE_MASK_RGBA) != PIPE_MASK_RGBA)) ||
        (buffers & ~(0u | PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTHSTENCIL)) ||
        (d && !(depth >= 0.0 && depth <= 1.0)) || !sgx535_isp_words(c->core, &state, &w)) {
        c->refusal = "a clear the frame objects do not take";
        return -EOPNOTSUPP;
    }
    /* an R8G8 target's tile holds R where B is */
    const bool swap = poulsback_scene_color_swap_rb(c->fb.cbufs[0].format);
    for (unsigned i = 0; colour && i < 4; i++) {
        float v = !(value->f[i] > 0.0f) ? 0.0f : value->f[i] > 1.0f ? 1.0f : value->f[i];
        memcpy(&words[swap && !(i & 1u) ? 2u - i : i], &v, 4);
    }
    if (r.x1 <= r.x0 || r.y1 <= r.y0 || (!colour && !d && !st))
        return 0;
    int e = st && !p->stencil_ready ? object_plan_stencil(c, p) : 0;
    if (!e && p->mask_cut &&
        (r.x0 < p->mask.x0 || r.y0 < p->mask.y0 || r.x1 > p->mask.x1 || r.y1 > p->mask.y1))
        e = object_plan_mask(c, p, NULL);
    if (!e)
        e = object_plan_rect(c, p, &r, d ? (float)(2.0 * depth - 1.0) : 0.0f, words, &w,
                             st ? 7u : 3u);
    if (!e && st) {
        bool whole = !poulsback_surface_mixed(&c->fb) && !r.x0 && !r.y0 &&
                     r.x1 == (int32_t)c->fb.width && r.y1 == (int32_t)c->fb.height &&
                     stencil_mask == 0xff;
        p->stencil_dirty = !whole;
        if (whole)
            p->stencil_value = (uint8_t)stencil;
    }
    return e;
}
static int poulsback_context_objects_clear_prepare(struct poulsback_context *c, unsigned buffers,
                                                   uint32_t colors, uint8_t stencil_mask,
                                                   const struct pipe_scissor_state *s,
                                                   const union pipe_color_union *value,
                                                   double depth, unsigned stencil, bool loaded,
                                                   struct poulsback_object_plan *p)
{
    object_plan_begin(c, p);
    if (loaded) {
        p->mask_cut = false, p->stencil_ready = true;
        p->stencil_dirty |= poulsback_surface_mixed(&c->fb) != POULSBACK_MIXED_NONE;
    }
    return object_plan_clear(c, buffers, colors, stencil_mask, s, value, depth, stencil, loaded, p);
}
int poulsback_context_full_clear_objects(struct poulsback_context *c,
                                         const union pipe_color_union *value, double depth)
{
    struct poulsback_object_plan p;
    object_plan_begin(c, &p);
    const bool stencil = poulsback_context_stencil_target(c);
    int e = stencil ? object_plan_stencil(c, &p) : 0;
    if (!e && depth != 1.0 && c->fb.zsbuf.texture)
        e = object_plan_clear(c, PIPE_CLEAR_DEPTH, 0, 0, NULL, value, depth, 0, false, &p);
    if (!e)
        e = poulsback_context_prepare_objects(c, &p);
    return e ? e : poulsback_context_objects_emit(c, &p);
}
/* A fresh frame's clear: its background alone may be the whole of it, with no helper object. */
int poulsback_context_initial_clear_objects(struct poulsback_context *c, unsigned buffers,
                                            uint8_t stencil_mask,
                                            const union pipe_color_union *value, double depth,
                                            unsigned stencil)
{
    struct poulsback_texture_capture capture = {0};
    struct poulsback_load_plan load;
    struct poulsback_object_plan objects;
    int e = poulsback_context_load_begin(c, &capture, false, &load);
    if (!e)
        e = poulsback_context_objects_clear_prepare(c, buffers, 0, stencil_mask, NULL, value, depth,
                                                    stencil, load.needed, &objects);
    if (!e)
        e = poulsback_context_texture_capture_room(c, &capture)
                ? poulsback_context_operation_prepare(c, &load, &objects, NULL, 0, 0)
                : POULSBACK_PREPARE_NO_FIT;
    if (e == POULSBACK_PREPARE_NO_FIT)
        e = -E2BIG;
    if (!e)
        e = poulsback_context_operation_commit(c, &capture, &load, &objects);
    const int cleanup = poulsback_context_texture_capture_release(&capture);
    if (!e)
        e = cleanup;
    /* nothing appended: the caller reclaims */
    return e < 0 && !poulsback_context_capacity(e) ? refuse(c, e) : e;
}

int poulsback_context_clear_object(struct poulsback_context *c, unsigned buffers, uint32_t colors,
                                   uint8_t stencil_mask, const struct pipe_scissor_state *s,
                                   const union pipe_color_union *value, double depth,
                                   unsigned stencil)
{
    struct poulsback_texture_capture capture = {0};
    int e = 0;
    if (c->error)
        return c->error;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        struct poulsback_load_plan load;
        struct poulsback_object_plan objects;
        e = poulsback_context_load_begin(c, &capture, false, &load);
        if (!e)
            e = poulsback_context_objects_clear_prepare(c, buffers, colors, stencil_mask, s, value,
                                                        depth, stencil, load.needed, &objects);
        if (e || !objects.count)
            break;
        e = poulsback_context_texture_capture_room(c, &capture)
                ? poulsback_context_operation_prepare(c, &load, &objects, NULL, 0, 0)
                : POULSBACK_PREPARE_NO_FIT;
        if (e == POULSBACK_PREPARE_NO_FIT) {
            e = poulsback_context_batch_continue(c, attempt);
            if (!e)
                continue;
        }
        if (e)
            break;
        e = poulsback_context_operation_commit(c, &capture, &load, &objects);
        break; /* No retry after an append: commit stops the context on any error. */
    }
    int cleanup = poulsback_context_texture_capture_release(&capture);
    return e ? e : cleanup;
}

/* Passes the position and the texture coordinate through. */
static int load_program(struct poulsback_context *c)
{
    if (c->load_program.id)
        return 0;
    if (sgx535_vertex_passthrough(c->core, 6, &c->load_code) != SGX535_VERTEX_OK)
        return -EINVAL;
    /* apart from the shaders' identities (poulsback_vertex.c) */
    c->load_program = (struct poulsback_frame_gpu_program){
        UINT64_C(3) << 62 | (uintptr_t)c, c->load_code.words, c->load_code.instruction_count,
        c->load_code.temps, .core = c->core};
    return 0;
}

/* Whether the background object can sample the target's old colour: it needs a canonical stride
 * image. */
static bool sampled_background(const struct poulsback_context *c)
{
    struct poulsback_ws_target place;
    const uint32_t pitch = poulsback_frame_load_pitch(c->fb.width, c->fb.height);
    uint32_t stride;
    uint64_t size;
    return pitch && !poulsback_surface_mixed(&c->fb) && c->fb.samples <= 1 &&
           (c->fb.cbufs[0].format == PIPE_FORMAT_B8G8R8A8_UNORM ||
            c->fb.cbufs[0].format == PIPE_FORMAT_B8G8R8X8_UNORM) &&
           !poulsback_context_target_place(c, &place) && !place.twiddled && !place.offset &&
           !poulsback_resource_layout(c->scene_target, &stride, &size) && stride == pitch &&
           size >= (uint64_t)pitch * c->fb.height;
}
int poulsback_context_load_prepare(struct poulsback_context *c,
                                   struct poulsback_texture_capture *capture, bool cover,
                                   struct poulsback_load_plan *p)
{
    static const uint32_t constants[1] = {0};
    static const float vertices[6][6] = {{-1, 1, 0, 1, 0, 0}, {1, 1, 0, 1, 1, 0},
                                         {1, -1, 0, 1, 1, 1}, {-1, 1, 0, 1, 0, 0},
                                         {1, -1, 0, 1, 1, 1}, {-1, -1, 0, 1, 0, 1}};
    p->needed = !c->frame_cleared;
    p->covered = p->no_color_load = p->sampled = false;
    if (!p->needed)
        return 0;
    p->covered = cover && c->color_load;
    p->no_color_load = !c->color_load || cover;
    if (p->no_color_load)
        return 0;
    p->sampled = !c->slice && sampled_background(c);
    if (p->sampled)
        return 0;
    const char *refusal = "the load draw";
    struct poulsback_fragment_texture texture;
    struct poulsback_fragment_state state = {
        .height = c->fb.height,
        .isp = {.front_ccw = 1, .colormask = 15},
        .key = {.target = poulsback_scene_color_opaque(c->fb.cbufs[0].format)
                              ? SGX535_FS_TARGET_RGB8
                              : SGX535_FS_TARGET_B8G8R8A8,
                .colormask = 15},
        .swap_rb = poulsback_scene_color_swap_rb(c->fb.cbufs[0].format),
        .texture = {&texture}};
    if (!c->load_fragment && !(c->load_fragment = poulsback_fragment_create_load(c->core)))
        return -ENOMEM;
    struct poulsback_fragment *load_fragment = c->load_fragment;
    int e = load_program(c);
    if (!e) {
        e = poulsback_context_slice_load(c, &texture, capture, &load_fragment, &refusal);
        if (e == 1)
            e = poulsback_context_target_texture_capture(c, &texture, &refusal, capture);
    }
    if (e == -EOPNOTSUPP)
        c->refusal = refusal;
    if (e)
        return e;
    memcpy(p->vertices, vertices, sizeof(vertices));
    /* A mixed framebuffer's load samples its area of the level; a slice's program maps its staging
     * itself. */
    if (!c->slice && poulsback_surface_mixed(&c->fb)) {
        const float right = (float)c->fb.width / (float)texture.width;
        const float bottom = (float)c->fb.height / (float)texture.height;
        p->vertices[1][4] = p->vertices[2][4] = p->vertices[4][4] = right;
        p->vertices[2][5] = p->vertices[4][5] = p->vertices[5][5] = bottom;
    }
    const struct poulsback_frame_fragment *fragment =
        poulsback_fragment_draw(load_fragment, &state, &refusal);
    if (!fragment) {
        c->refusal = refusal;
        return -EOPNOTSUPP;
    }
    p->gpu = (struct poulsback_frame_gpu_draw){.program = &c->load_program,
                                               .fragment = fragment,
                                               .constants = constants,
                                               .constant_count = 1,
                                               .count = 6,
                                               .element_count = 2,
                                               .element = {{0, 0, 4, 24}, {0, 0, 2, 24}},
                                               .tc_count = 1,
                                               .tc = {2}};
    return poulsback_context_frame_shape(c, POULSBACK_FRAME_SOLID, poulsback_template_uniforms,
                                         true, &p->shape);
}
int poulsback_context_load_commit(struct poulsback_context *c, const struct poulsback_load_plan *p)
{
    if (!p->needed)
        return 0;
    int e = 0;
    if (!p->no_color_load && !p->sampled) {
        struct poulsback_frame_gpu_draw draw = p->gpu;
        uint64_t va;
        uint32_t handle;
        void *cpu;
        e = poulsback_ws_render_stream(c->render, sizeof(p->vertices), 16, &cpu, &va, &handle);
        if (!e) {
            memcpy(cpu, p->vertices, sizeof(p->vertices));
            draw.element[0].handle = draw.element[1].handle = handle;
            draw.element[0].address = va, draw.element[1].address = va + 16;
            poulsback_ws_render_sequence(c->render, &draw.index_address, &draw.index_handle);
            e = poulsback_ws_render_draw_gpu(c->render, &p->shape, &draw);
        }
    }
    /* The slot was opened by the preparation: this commits the reserved load only. */
    if (!e)
        e = poulsback_ws_render_load(c->render, p->sampled);
    if (e)
        return refuse(c, e);
    c->frame_cleared = c->frame_loaded = c->scene_depth_ready = c->stencil_ready = true;
    c->stencil_dirty |= poulsback_surface_mixed(&c->fb) != POULSBACK_MIXED_NONE;
    c->mask_cut = false;
    if (p->covered)
        c->color_load = false;
    if (!p->no_color_load || p->covered)
        poulsback_metrics_colour_load(p->covered   ? POULSBACK_METRICS_LOAD_COVERED
                                      : p->sampled ? POULSBACK_METRICS_LOAD_SAMPLED
                                                   : POULSBACK_METRICS_LOAD_DRAW);
    return 0;
}
int poulsback_context_load(struct poulsback_context *c)
{
    struct poulsback_texture_capture capture = {0};
    struct poulsback_load_plan p;
    int e = poulsback_context_load_prepare(c, &capture, false, &p);
    if (!e && !poulsback_context_texture_capture_room(c, &capture))
        e = -ENOSPC;
    if (!e)
        e = poulsback_context_operation_prepare(c, &p, NULL, NULL, 0, 0);
    if (!e)
        e = poulsback_context_texture_capture_adopt(c, &capture);
    if (!e)
        e = poulsback_context_load_commit(c, &p);
    int cleanup = poulsback_context_texture_capture_release(&capture);
    return e ? e : cleanup;
}
