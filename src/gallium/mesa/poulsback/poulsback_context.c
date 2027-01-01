// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The Gallium context's draw, flush and destroy callbacks: draw calls, merged while a draw is open,
 * go into the frame writer's open frame. docs/internals/mesa/draw-state.md,
 * docs/internals/mesa/frames.md. */
#include "poulsback_context_private.h"
#include "sgx535_loop_budget.h"
#include "sgx535_fs.h"
#include "sgx535_fs_nir.h"
#include "sgx535_texture_words.h"
#include "poulsback_metrics.h"
#include "util/hash_table.h"
#include "util/u_blitter.h"
#include "util/u_debug_cb.h"
#include "util/u_prim.h"
#include "util/u_pstipple.h"
#include <math.h>

void poulsback_context_loss_noted(struct poulsback_context *c)
{
    if (!poulsback_lost(&c->lost))
        return;
    poulsback_ws_render_loss_noted(c->render);
    poulsback_context_slice_loss_noted(c);
}
/* The first error stops the context. After the GPU's loss a robust context's reset callback fires
 * once. */
void poulsback_context_fail_at(struct poulsback_context *c, int e, const char *function, int line)
{
    if (!c->error) {
        c->error = e;
        poulsback_metrics_skipped(POULSBACK_METRICS_CONTEXT_STOP, c->refusal);
        fprintf(stderr, "poulsback: context stopped (%d) in %s:%d%s%s; no software fallback\n", e,
                function, line, c->refusal ? ", refused: " : "", c->refusal ? c->refusal : "");
    }
    poulsback_context_loss_noted(c);
    poulsback_context_chain_given_up(c); /* a stopped context completes no chain */
    poulsback_lost_fire(&c->lost);
}
static void free_context(struct poulsback_context *c)
{
    c->base.screen->fence_reference(c->base.screen, &c->failed_fence, NULL);
    c->base.screen->fence_reference(c->base.screen, &c->signalled_fence, NULL);
    if (c->row_uploader)
        u_upload_destroy(c->row_uploader);
    free(c->kept.draw);
    free(c);
}
static bool refused(struct poulsback_context *c, const char *what)
{
    c->refusal = what;
    return false;
}
static int shape_refused(struct poulsback_context *c, const char *what)
{
    refused(c, what);
    return -EOPNOTSUPP;
}
/* The stream bytes poulsback_vertex_stream_memory takes at most for BYTES, alignment included. */
static uint32_t memory_staging(uint32_t bytes)
{
    uint32_t words = 1;
    while (words < bytes / 4u)
        words <<= 1;
    return bytes ? (words + 4u) * 4u + 15u : 0u;
}
/* Whether TEXT is new to R, which then has it. By its hash, not its address: a reason may lie in a
 * variant's own buffer, which another variant's takes later. */
static bool first_named(struct poulsback_reasons *r, const char *text)
{
    const uint32_t hash = _mesa_hash_string(text);
    for (unsigned i = 0; i < r->count; i++)
        if (r->hash[i] == hash)
            return false;
    if (r->count == ARRAY_SIZE(r->hash))
        return false;
    r->hash[r->count++] = hash;
    return true;
}
void poulsback_context_debug_skip(struct poulsback_context *c, const char *what, const char *why)
{
    char text[256];
    if (!c->base.debug.debug_message)
        return;
    /* the text: a reason may lie in a program's own buffer */
    snprintf(text, sizeof(text), "%s skipped: %s", what, why);
    if (!first_named(&c->debug_sent, text))
        return;
    /* no GL error: servers and tools that listen for type ERROR must not log a skip as one */
    util_debug_message(&c->base.debug, CONFORMANCE, "%s", text);
}
/* The reason of a draw that the frame writer refuses after its preparation. */
static const char writer_refusal[] = "the frame writer's refusal";
/* Skips a draw, clear, blit or map, counted as its kind, with one line per fragment CSO and reason,
 * however the reasons take turns; a frame writer's refusal has one line per context, whatever
 * programs meet it. A blit's own draw is told by blit_other. */
static void skip(struct poulsback_context *c, enum poulsback_metrics_skip kind)
{
    static const char *const words[] = {[POULSBACK_METRICS_DRAW] = "draw",
                                        [POULSBACK_METRICS_CLEAR] = "clear",
                                        [POULSBACK_METRICS_BLIT] = "blit",
                                        [POULSBACK_METRICS_MAP] = "map"};
    const char *const what = words[kind];
    struct state *fs = c->bound[FS];
    const char *why = c->refusal ? c->refusal : "no reason given";
    if (c->blitter_refusal && kind != POULSBACK_METRICS_CLEAR) {
        *c->blitter_refusal = why;
        return;
    }
    c->skipped++;
    poulsback_metrics_skipped(kind, why);
    poulsback_context_debug_skip(c, what, why);
    if ((why == writer_refusal && c->writer_named) || (fs && !first_named(&fs->u.fs.skipped, why)))
        return;
    c->writer_named |= why == writer_refusal;
    fprintf(stderr, "poulsback: %s skipped: %s\n", what, why);
}
/* Drawing into a 0x0 drawable is a GL no-op; without a form for the target the draw is lost,
 * named. */
static bool no_framebuffer(struct poulsback_context *c)
{
    if (c->fb.width && c->fb.height)
        return false;
    if (c->target_refused && !c->error) {
        refused(c, "a colour target without a form");
        skip(c, POULSBACK_METRICS_DRAW);
    } else if (c->bound_fb.width && c->query_active && !c->query_paused && !c->error) {
        refused(c, "an occlusion query without a colour or depth buffer");
        skip(c, POULSBACK_METRICS_DRAW);
    }
    return true;
}
/* A capacity refusal and a refused state skip the operation, counted; any other error stops the
 * context. */
void poulsback_context_outcome(struct poulsback_context *c, int e, enum poulsback_metrics_skip what)
{
    if (c->error)
        return;
    if (poulsback_context_capacity(e)) {
        c->capacity[CAPACITY_SKIP]++;
        refused(c, "no room after reclaim and split");
        skip(c, what);
    } else if (e == -EOPNOTSUPP)
        skip(c, what);
    else if (e)
        fail(c, e);
}
/* One colour target is bound, so only rt[0] applies and independent blending is no refusal: st sets
 * it for GL_FRONT_AND_BACK after glColorMask. alpha_to_coverage_dither, on by default in GL, says
 * how alpha_to_coverage dithers and nothing without it. */
static bool blend_unsupported(const struct pipe_depth_stencil_alpha_state *z,
                              const struct pipe_blend_state *b)
{
    return z->depth_bounds_test || b->alpha_to_coverage || b->alpha_to_one ||
           b->advanced_blend_func;
}
static bool bound_state_supported(struct poulsback_context *c)
{
    const struct pipe_rasterizer_state *r;
    const struct pipe_depth_stencil_alpha_state *z;
    const struct pipe_blend_state *b;
    float hw = (float)c->fb.width * .5f, hh = (float)c->fb.height * .5f;
    if (c->constant[0].lost || c->constant[1].lost)
        return refused(c, "constants without host memory");
    /* One sample a pixel: mask bits above 0 have no effect. */
    if (!(c->sample_mask & 1u) || c->min_samples > 1)
        return refused(c, "an unsupported sample mask");
    if (!c->bound[RASTER] || !c->bound[BLEND] || !c->bound[DEPTH] || !c->bound[ELEMENTS] ||
        !c->bound[VS] || !c->bound[FS] || !c->have_viewport)
        return refused(c, "a program or state object is missing");
    r = &c->bound[RASTER]->u.raster;
    z = &c->bound[DEPTH]->u.depth;
    b = &c->bound[BLEND]->u.blend;
    if (!c->fb.zsbuf.texture && (z->depth_enabled || z->depth_writemask))
        return refused(c, "depth without a depth buffer");
    if (!poulsback_context_stencil_target(c) && (z->stencil[0].enabled || z->stencil[1].enabled))
        return refused(c, "stencil without a stencil buffer");
    if (blend_unsupported(z, b))
        return refused(c, "an unsupported blend or depth-bounds state");
    /* flatshade_first is taken by poulsback_vertex_indices_prepare, which rotates the indices so
     * that the provoking vertex is last; clamp_vertex_color is the vertex program's. */
    if (!poulsback_fragment_offset_supported(r))
        return refused(c, "polygon offset");
    if (r->offset_units_unscaled || r->clamp_fragment_color || r->rasterizer_discard ||
        poulsback_fragment_multisample(r, &c->fb) || r->no_ms_sample_mask_out ||
        r->force_persample_interp || r->depth_clamp || r->clip_halfz || !r->depth_clip_near ||
        !r->depth_clip_far || r->rasterization_stream ||
        r->conservative_raster_mode != PIPE_CONSERVATIVE_RASTER_OFF || r->subpixel_precision_x ||
        r->subpixel_precision_y || r->tile_raster_order_fixed ||
        r->tile_raster_order_increasing_x || r->tile_raster_order_increasing_y ||
        r->unclamped_fragment_depth_values || r->representative_fragment_test ||
        r->conservative_raster_dilate != 0)
        return refused(c, "an unsupported rasterizer state");
    /* The window's own transform or its bottom-up mirror, else any viewport that reaches the
     * target: a draw sends its viewport as the MTE's words. */
    return (c->viewport.scale[0] == hw && c->viewport.translate[0] == hw &&
            c->viewport.translate[1] == hh &&
            (c->viewport.scale[1] == -hh || c->viewport.scale[1] == hh)) ||
           poulsback_context_viewport_reaches(c) ||
           refused(c, "a viewport outside the framebuffer");
}
/* Of a draw in the open frame, whose target passed poulsback_context_target_supported. The bound
 * state is checked once per state_serial; the depth target's readiness and the depth-only sink can
 * change without one. */
static bool state_supported(struct poulsback_context *c, bool load_planned)
{
    struct poulsback_supported *m = &c->supported;
    if (!m->valid || m->serial != c->state_serial) {
        m->ok = bound_state_supported(c);
        m->refusal = c->refusal;
        m->serial = c->state_serial;
        m->valid = true;
    } else if (!m->ok) {
        c->refusal = m->refusal;
    }
    if (!m->ok)
        return false;
    if (poulsback_context_depth_only(c) &&
        poulsback_context_target_place(c, &(struct poulsback_ws_target){0}))
        return refused(c, "an unsupported colour buffer");
    if (c->fb.zsbuf.texture && !c->scene_depth_ready && !load_planned)
        return refused(c, "an unsupported depth buffer");
    return true;
}
static bool polygon_face_offset(const struct pipe_rasterizer_state *r, unsigned mode)
{
    return mode == PIPE_POLYGON_MODE_FILL    ? r->offset_tri
           : mode == PIPE_POLYGON_MODE_LINE  ? r->offset_line
           : mode == PIPE_POLYGON_MODE_POINT ? r->offset_point
                                             : false;
}

/* Whether a draw of MODE whose faces differ goes out as an ordered pair for each primitive, each
 * face with its own object and the other culled, and not as one list whose ISP words hold both
 * objects (docs/internals/mesa/draw-state.md#face-mode-pairs). Faces of one polygon mode do where
 * the program takes one stencil reference and they have two (faces_apart). */
static bool polygon_pair(const struct poulsback_context *c, enum mesa_prim mode)
{
    const struct pipe_rasterizer_state *r = &c->bound[RASTER]->u.raster;
    const unsigned front = r->fill_front, back = r->fill_back;
    if (r->cull_face != PIPE_FACE_NONE || u_reduced_prim(mode) != MESA_PRIM_TRIANGLES)
        return false;
    if (front == back || c->faces_apart)
        return c->faces_apart;
    const struct pipe_depth_stencil_alpha_state *z = &c->bound[DEPTH]->u.depth;
    if (polygon_face_offset(r, front) || polygon_face_offset(r, back) || z->stencil[0].enabled ||
        z->stencil[1].enabled || c->viewport.scale[1] >= 0 || !r->front_ccw)
        return true;
    return front == PIPE_POLYGON_MODE_POINT || back == PIPE_POLYGON_MODE_POINT
               ? r->point_size - r->point_smooth != 1.0f ||
                     r->line_width != 1.0f || /* HW-RASTER-005 */
                     (mode != MESA_PRIM_TRIANGLES && mode != MESA_PRIM_QUADS)
               : mode == MESA_PRIM_POLYGON;
}

/* Polygon mode LINE or POINT (docs/internals/mesa/draw-state.md#polygon-mode): a triangle draw goes
 * out as an EDGETRIS list (poulsback_index_plan.edges) with the LINETRI or POINTTRI object, quads
 * split with the diagonal hidden. */
static bool polygon_mode_supported(struct poulsback_context *c, enum mesa_prim mode)
{
    const struct pipe_rasterizer_state *r = &c->bound[RASTER]->u.raster;
    const unsigned front = r->fill_front, back = r->fill_back;
    const struct poulsback_vertex_shader *vs = c->bound[VS] ? c->bound[VS]->u.vs.gpu : NULL;
    const nir_shader *fs = c->bound[FS] ? c->bound[FS]->u.fs.nir : NULL;
    if (poulsback_polygon_fill_only(r))
        return true;
    const bool point = front == PIPE_POLYGON_MODE_POINT || back == PIPE_POLYGON_MODE_POINT,
               line = front == PIPE_POLYGON_MODE_LINE || back == PIPE_POLYGON_MODE_LINE,
               fill = front == PIPE_POLYGON_MODE_FILL || back == PIPE_POLYGON_MODE_FILL;
    if (front > PIPE_POLYGON_MODE_POINT || back > PIPE_POLYGON_MODE_POINT)
        return refused(c, "a polygon mode other than FILL, LINE and POINT");
    if (((r->offset_line && line) || (r->offset_point && point)) &&
        (!isfinite(r->offset_scale) || !isfinite(r->offset_units) || r->offset_clamp != 0))
        return refused(c, "polygon offset of outlines or points");
    if (r->poly_stipple_enable && fill)
        return refused(c, "mixed polygon modes with polygon stipple");
    /* EDGETRIS triangles keep the filled draw's winding and the MTE culls before the ISP, so equal
     * faces take the filled draw's cull word. Unequal faces here are no GL state: st gives a face
     * that GL culls the other one's mode, and the cull that a constant false edge flag adds takes
     * only faces that are not FILL (what is left is drawn as filled, above). */
    if (r->cull_face != PIPE_FACE_NONE && front != back)
        return refused(c, "mixed polygon modes with face culling");
    if (vs && poulsback_vertex_shader_edge_flags(vs) && poulsback_edge_flags_apply(mode) &&
        (point || poulsback_vertex_shader_edge_input(vs) < 0))
        return refused(c, "per-vertex edge flags");
    if (point && (r->point_size_per_vertex ||
                  (r->point_quad_rasterization && !r->point_smooth && r->sprite_coord_enable) ||
                  (fs && (fs->info.inputs_read & VARYING_BIT_PNTC))))
        return refused(c, "polygon mode POINT with a program point size or a sprite coordinate");
    if (line && r->line_stipple_enable)
        return refused(c, "polygon mode LINE with stippled lines");
    if (r->clip_plane_enable)
        return refused(c, "polygon mode LINE or POINT with user clip planes");
    return true;
}
static uint8_t width_pixels(float width)
{
    return !(width >= 1.5f)                                 ? 1u
           : width >= (float)POULSBACK_LINE_WIDTH_MAX + .5f ? (uint8_t)POULSBACK_LINE_WIDTH_MAX
                                                            : (uint8_t)(width + .5f);
}
/* The ISP object and width - 1 of a triangle face drawn in polygon mode FILL: TRIANGLES, LINE:
 * LINETRI with the line width, POINT: POINTTRI with the point size (ISPA 31:28, EMGD's only
 * size: no point-size output). */
static uint8_t polygon_object(const struct pipe_rasterizer_state *r, unsigned fill, uint8_t *width)
{
    *width = (uint8_t)(fill == PIPE_POLYGON_MODE_LINE ? width_pixels(r->line_width) - 1u
                       : fill == PIPE_POLYGON_MODE_POINT
                           ? width_pixels(r->point_size - r->point_smooth) - 1u
                           : 0u);
    return fill == PIPE_POLYGON_MODE_LINE    ? SGX535_ISP_LINETRI
           : fill == PIPE_POLYGON_MODE_POINT ? SGX535_ISP_POINTTRI
                                             : SGX535_ISP_TRIANGLES;
}
static void polygon_mode_isp(const struct pipe_rasterizer_state *r, struct sgx535_isp_state *isp)
{
    if (poulsback_polygon_fill_only(r)) {
        isp->object = SGX535_ISP_TRIANGLES;
        isp->width = isp->back_object = isp->back_width = 0;
        isp->back_own = false;
        return;
    }
    isp->object = polygon_object(r, r->fill_front, &isp->width);
    isp->back_own = r->fill_front != r->fill_back;
    isp->back_object = isp->back_own ? polygon_object(r, r->fill_back, &isp->back_width) : 0u;
    if (!isp->back_own)
        isp->back_width = 0;
}
static void polygon_pair_isp(const struct pipe_rasterizer_state *r, unsigned face,
                             struct sgx535_isp_state *isp)
{
    const unsigned mode = face == PIPE_FACE_FRONT ? r->fill_front : r->fill_back;
    isp->object = polygon_object(r, mode, &isp->width);
    isp->back_own = isp->back_object = isp->back_width = 0;
    isp->offset = polygon_face_offset(r, mode);
    isp->offset_units = r->offset_units;
}
/* GL's three polygon offset enables belong to polygons: never to points and lines. Each counts for
 * the faces of its mode: faces that differ have none in one list (polygon_pair). */
static void polygon_offset_isp(const struct pipe_rasterizer_state *r, enum mesa_prim prim,
                               struct sgx535_isp_state *isp)
{
    if (prim != MESA_PRIM_TRIANGLES) {
        isp->offset = 0;
    } else if (!poulsback_polygon_fill_only(r)) {
        isp->offset = r->fill_front == r->fill_back && polygon_face_offset(r, r->fill_front);
        isp->offset_units = r->offset_units;
    }
}
/* Smooth lines and polygons, and a polygon's smooth outlines and points, are drawn aliased. */
static bool primitive_state_supported(struct poulsback_context *c, enum mesa_prim mode)
{
    /* st can fold constant-false edge flags into culling of both faces, whose draws are no-ops. */
    return u_reduced_prim(mode) != MESA_PRIM_TRIANGLES ||
           c->bound[RASTER]->u.raster.cull_face == PIPE_FACE_FRONT_AND_BACK ||
           polygon_mode_supported(c, mode);
}
static bool line_mode(enum mesa_prim mode)
{
    return u_reduced_prim(mode) == MESA_PRIM_LINES;
}
/* st sets the stipple flags whatever is drawn: GL_LINE_STIPPLE applies to lines, GL_POLYGON_STIPPLE
 * to filled polygons alone (GL 2.1 3.5.4). */
static ATTRIBUTE_NOINLINE bool mode_stippled(const struct pipe_rasterizer_state *r,
                                             enum mesa_prim mode)
{
    return line_mode(mode)
               ? r->line_stipple_enable
               : r->poly_stipple_enable && u_reduced_prim(mode) == MESA_PRIM_TRIANGLES &&
                     poulsback_polygon_fill_only(r);
}
static ALWAYS_INLINE bool stippled(const struct poulsback_context *c, enum mesa_prim mode)
{
    const struct state *r = c->bound[RASTER];
    return r && unlikely(r->u.raster.poly_stipple_enable | r->u.raster.line_stipple_enable) &&
           mode_stippled(&r->u.raster, mode);
}
/* Consumes NIR. NULL: REFUSAL holds "WHAT: reason", which later draws name without compiling
 * again. */
static struct poulsback_fragment *variant_create(enum sgx_use_core core, nir_shader *nir,
                                                 const char *what, uint32_t reserved,
                                                 char refusal[64])
{
    const char *why = "memory";
    struct poulsback_fragment *f = NULL;
    if (nir) {
        f = reserved ? poulsback_fragment_create_reserved(core, nir, reserved, &why)
                     : poulsback_fragment_create(core, nir, &why);
        ralloc_free(nir);
    }
    if (!f)
        snprintf(refusal, 64, "%s: %s", what, why);
    return f;
}
/* F is a form of FS, or NULL. */
static void note_guard(struct state *fs, const struct poulsback_fragment *f)
{
    fs->u.fs.guarded |= f && poulsback_fragment_guarded(f);
}
/* The texture units that take the sprite coordinate (GL_COORD_REPLACE, points only), or
 * POULSBACK_SMOOTH_POINT. Bit k of sprite_coord_enable is unit k; bit 8 is gl_PointCoord's own. */
static ALWAYS_INLINE unsigned sprite_mask(const struct poulsback_context *c, enum mesa_prim mode)
{
    const struct pipe_rasterizer_state *r = c->bound[RASTER] ? &c->bound[RASTER]->u.raster : NULL;
    if (mode != MESA_PRIM_POINTS || !r || !r->point_quad_rasterization)
        return 0;
    return r->sprite_coord_enable & c->bound[FS]->u.fs.sprite_units;
}
static bool bound_components(const struct poulsback_context *c,
                             uint8_t components[SGX535_VERTEX_INPUTS])
{
    const struct state *vs = c->bound[VS], *ve = c->bound[ELEMENTS];
    if (!vs || !vs->u.vs.gpu || !ve || ve->u.ve.count > SGX535_VERTEX_INPUTS ||
        ve->u.ve.count < poulsback_vertex_shader_inputs(vs->u.vs.gpu))
        return false;
    memset(components, 4, SGX535_VERTEX_INPUTS);
    for (uint32_t i = 0; i < ve->u.ve.count; i++)
        components[i] = ve->u.ve.components[i];
    return true;
}

/* The projective units whose w the vertex program and its inputs make one. */
static uint8_t unproj_find(const struct poulsback_context *c)
{
    const struct state *fs = c->bound[FS];
    uint8_t components[SGX535_VERTEX_INPUTS];
    if (!fs || !fs->u.fs.proj_mask || !bound_components(c, components))
        return 0;
    return poulsback_vertex_shader_tex_w_one_mask(c->bound[VS]->u.vs.gpu, components) &
           fs->u.fs.proj_mask;
}
/* unproj_find's answer, kept until one of the three states it reads is bound. */
static ALWAYS_INLINE uint8_t unproj_mask(struct poulsback_context *c)
{
    if (!c->unproj_known || POULSBACK_SELFCHECK) {
        const uint8_t mask = unproj_find(c);
        if (POULSBACK_SELFCHECK && c->unproj_known && mask != c->unproj_mask) {
            fprintf(stderr, "poulsback: a kept unit projector mask is stale\n");
            abort();
        }
        c->unproj_mask = mask, c->unproj_known = true;
    }
    return c->unproj_mask;
}

static void unproj_prepare(struct poulsback_context *c, enum mesa_prim mode)
{
    if (stippled(c, mode) || sprite_mask(c, mode))
        return;
    const uint8_t mask = unproj_mask(c);
    if (!mask)
        return;
    struct state *fs = c->bound[FS];
    for (unsigned i = 0; i < 4u; i++)
        if (fs->u.fs.unproj[i].tried && fs->u.fs.unproj[i].mask == mask)
            return;
    const uint8_t slot = fs->u.fs.unproj_next;
    char unused_refusal[64];
    poulsback_fragment_destroy(fs->u.fs.unproj[slot].fragment);
    fs->u.fs.unproj[slot].mask = mask;
    fs->u.fs.unproj[slot].tried = true;
    fs->u.fs.unproj[slot].fragment =
        variant_create(c->core, poulsback_nir_drop_unit_projector_fragment(fs->u.fs.nir, mask),
                       "unit projector", 0, unused_refusal);
    note_guard(fs, fs->u.fs.unproj[slot].fragment);
    fs->u.fs.unproj_next = (uint8_t)((slot + 1u) & 3u);
}

/* Whether the draw needs a second phase that F, one of the program's forms, does not link: its
 * per-pixel loops stand in an if, and the draw tests alpha or may take the stencil workaround
 * (docs/internals/mesa/draw-state.md#stencil-writes-under-a-cut-draw-mask). A stencil write counts
 * under a whole mask too: the draw may go in bands, which cut it, after its vertex program is
 * linked to the form. */
static bool guard_in_the_way(struct poulsback_context *c, const struct poulsback_fragment *f)
{
    if (!f || !poulsback_fragment_guarded(f))
        return false;
    const struct pipe_rasterizer_state *rs = &c->bound[RASTER]->u.raster;
    const struct poulsback_fragment_state *s = poulsback_context_fragment_state(c, rs->flatshade);
    return s && (s->key.alpha_test || poulsback_fragment_writes_stencil(&s->isp));
}

/* The form for the draw's vertex program, uniforms and coordinates. fold_current and twin_current
 * are set only while a draw is prepared. */
static ALWAYS_INLINE struct poulsback_fragment *value_fragment(struct poulsback_context *c)
{
    const struct state *fs = c->bound[FS];
    const uint8_t mask = unproj_mask(c);
    if (mask)
        for (unsigned i = 0; i < 4u; i++)
            if (fs->u.fs.unproj[i].tried && fs->u.fs.unproj[i].mask == mask &&
                fs->u.fs.unproj[i].fragment)
                return fs->u.fs.unproj[i].fragment;
    return fs->u.fs.fold_current   ? fs->u.fs.fold_current
           : fs->u.fs.twin_current ? fs->u.fs.twin_current
                                   : fs->u.fs.backend;
}
static void unguarded_prepare(struct poulsback_context *c, enum mesa_prim mode)
{
    struct state *fs = c->bound[FS];
    const char *why;
    if (!fs->u.fs.guarded || fs->u.fs.unguarded_tried || stippled(c, mode) ||
        sprite_mask(c, mode) || !guard_in_the_way(c, value_fragment(c)))
        return;
    fs->u.fs.unguarded_tried = true;
    fs->u.fs.unguarded = poulsback_fragment_create_unguarded(c->core, fs->u.fs.nir, 0, &why);
    if (!fs->u.fs.unguarded)
        POULSBACK_TRACE("fs: no form without the guard round its loops: %s\n", why);
}

/* The program a draw of MODE runs. */
static struct poulsback_fragment *draw_fragment(struct poulsback_context *c, enum mesa_prim mode)
{
    const struct state *fs = c->bound[FS];
    if (stippled(c, mode))
        return fs->u.fs.stipple[line_mode(mode)].fragment;
    if (sprite_mask(c, mode))
        return fs->u.fs.sprite;
    struct poulsback_fragment *f = value_fragment(c);
    return fs->u.fs.unguarded && guard_in_the_way(c, f) ? fs->u.fs.unguarded : f;
}
/* Compile budget of a program's uniform-value and twin variants
 * (docs/internals/mesa/draw-state.md#uniform-value-variants): FOLD_TOKENS compiles, at most one a
 * frame where the program itself can draw; FOLD_REFILL frames return one. All programs that cannot
 * share FOLD_TOKENS compiles a frame, beside the first of each. One that ends in a refusal counts
 * as FOLD_FAILED of them: the compiler has then tried every form, and nothing is drawn by it. */
#define FOLD_TOKENS 16u
#define FOLD_FAILED 4u
#define FOLD_REFILL 64u
/* False when it folds nothing, or a dword lies past the buffer (the program's own draw refuses
 * that). */
static bool fold_key(const struct state *fs, const uint8_t *cb, uint32_t bytes,
                     uint32_t key[SGX535_FS_FOLDS])
{
    bool folds = false;
    memset(key, 0, SGX535_FS_FOLDS * sizeof(key[0]));
    for (unsigned k = 0; k < fs->u.fs.folds; k++) {
        const struct sgx535_fs_fold *f = &fs->u.fs.fold[k];
        uint32_t u;
        if (!cb || f->dword >= bytes / 4u)
            return false;
        memcpy(&u, cb + 4u * f->dword, sizeof(u));
        key[k] = f->kind == 1       ? u
                 : f->kind == 2     ? u != 0
                 : u == 0           ? SGX535_FS_FOLD_ZERO
                 : u == 0x3f800000u ? SGX535_FS_FOLD_ONE
                                    : 0;
        folds |= f->kind || key[k];
    }
    return folds;
}
/* Whether the budget has a compile in this frame, by the context's count of frames: at least 1 at a
 * draw, never falling. */
static bool fold_budget(const struct poulsback_context *c, struct state *fs)
{
    const uint64_t frame = c->frames, refills = (frame - fs->u.fs.fold_refill) / FOLD_REFILL;
    if (refills >= fs->u.fs.fold_spent) {
        fs->u.fs.fold_spent = 0;
        fs->u.fs.fold_refill = frame; /* a full bucket banks no time */
    } else {
        fs->u.fs.fold_spent = (uint8_t)(fs->u.fs.fold_spent - refills);
        fs->u.fs.fold_refill += refills * FOLD_REFILL;
    }
    if (fs->u.fs.fold_spent >= FOLD_TOKENS)
        return false;
    if (!fs->u.fs.refused)
        return fs->u.fs.fold_frame != frame;
    return !fs->u.fs.fold_uses || c->refused_frame != frame || c->refused_compiles < FOLD_TOKENS;
}
static bool fold_admit(struct poulsback_context *c, struct state *fs)
{
    if (!fold_budget(c, fs))
        return false;
    fs->u.fs.fold_spent++;
    fs->u.fs.fold_frame = c->frames;
    return true;
}
/* Whether KEY missed in an earlier frame; notes it. A new key takes an empty note or the one not
 * seen for longest. Where this frame or the last saw them all it takes one whose place is hashed
 * with the frame, so that no two keys keep replacing each other. A note only tells when to
 * compile: one of an equal hash or a deleted program does no harm. */
static bool fold_seen(struct poulsback_context *c, const struct state *fs,
                      const uint32_t key[SGX535_FS_FOLDS])
{
    const uint32_t frame = (uint32_t)c->frames,
                   hash = _mesa_hash_data_with_seed(key, SGX535_FS_FOLDS * sizeof(key[0]),
                                                    _mesa_hash_pointer(fs));
    struct poulsback_fold_note *room = &c->fold_note[0];
    for (unsigned k = 0; k < POULSBACK_FOLD_NOTES; k++) {
        struct poulsback_fold_note *note = &c->fold_note[k];
        if (note->last && note->hash == hash) {
            note->last = frame;
            return note->first != frame;
        }
        if (room->last && (!note->last || frame - note->last > frame - room->last))
            room = note;
    }
    if (room->last && frame - room->last <= 1u)
        room = &c->fold_note[_mesa_hash_data_with_seed(&hash, sizeof(hash), frame) %
                             POULSBACK_FOLD_NOTES];
    *room = (struct poulsback_fold_note){.hash = hash, .first = frame, .last = frame};
    return false;
}
/* The constant words that each further program leaves free (room_make, fold_room_make). */
static const uint8_t room_reserved[] = {SGX535_FS_EPILOGUE_WORDS -
                                            (SGX535_FS_MAX_CONSTANTS - SGX535_FS_BODY_CONSTANTS),
                                        32, SGX535_FS_BODY_CONSTANTS};
/* The program with the uniforms' values KEY, with RESERVED constant words left free. */
static struct poulsback_fragment *fold_create(enum sgx_use_core core, const struct state *fs,
                                              const uint32_t key[SGX535_FS_FOLDS],
                                              uint32_t reserved, char refusal[64])
{
    nir_shader *nir = nir_shader_clone(NULL, fs->u.fs.nir);
    if (nir)
        sgx535_fs_nir_fold(nir, fs->u.fs.fold, key, fs->u.fs.folds);
    return variant_create(core, nir, "uniform fold", reserved, refusal);
}
/* NULL: the program itself draws; with fold_waits, as KEY is new and the budget is left alone. KEY
 * compiles at its first sight when it is the program's first, or NOW: the program cannot draw. */
static struct poulsback_fragment *fold_variant(struct poulsback_context *c, struct state *fs,
                                               const uint32_t key[SGX535_FS_FOLDS], bool now)
{
    const unsigned held = fs->u.fs.fold_held;
    unsigned at = fs->u.fs.fold_last, victim = 0;
    for (unsigned n = 0; n < held; n++, at = at + 1u < held ? at + 1u : 0u) {
        if (!memcmp(fs->u.fs.fold_slot[at].key, key, sizeof(fs->u.fs.fold_slot[at].key))) {
            fs->u.fs.fold_slot[at].used = ++fs->u.fs.fold_uses;
            fs->u.fs.fold_last = (uint8_t)at;
            c->fold_short = fs->u.fs.fold_slot[at].aside;
            return c->fold_short ? NULL : fs->u.fs.fold_slot[at].fragment;
        }
        if (fs->u.fs.fold_slot[at].used < fs->u.fs.fold_slot[victim].used)
            victim = at;
    }
    if (!now && !fold_seen(c, fs, key) && fs->u.fs.fold_uses) {
        c->fold_waits = fold_budget(c, fs);
        return NULL;
    }
    if (!fold_admit(c, fs))
        return NULL;
    const uint64_t start = poulsback_metrics_clock();
    char refusal[64];
    struct poulsback_fragment *f = fold_create(c->core, fs, key, 0, refusal);
    poulsback_metrics_compiled(POULSBACK_METRICS_FS_FOLD);
    poulsback_metrics_elapsed(POULSBACK_METRICS_NS_FS_FOLD, start);
    /* traced only: the draw runs the program, and is skipped where that is refused too */
    if (!f)
        POULSBACK_TRACE("fs: a uniform-value variant refused: %s\n", refusal);
    if (fs->u.fs.refused && fs->u.fs.fold_uses) {
        c->refused_compiles =
            (c->refused_frame == c->frames ? c->refused_compiles : 0u) + (f ? 1u : FOLD_FAILED);
        c->refused_frame = c->frames;
    }
    /* no property of KEY: a later draw tries it again, as often as the budget allows */
    if (!f && !strcmp(refusal, "uniform fold: memory"))
        return NULL;
    if (held < POULSBACK_FOLD_SLOTS)
        victim = fs->u.fs.fold_held++;
    poulsback_fragment_destroy(fs->u.fs.fold_slot[victim].fragment);
    memcpy(fs->u.fs.fold_slot[victim].key, key, sizeof(fs->u.fs.fold_slot[victim].key));
    fs->u.fs.fold_slot[victim].fragment = f;
    note_guard(fs, f);
    poulsback_fragment_destroy(fs->u.fs.fold_slot[victim].room.other);
    fs->u.fs.fold_slot[victim].room = (struct poulsback_room){0};
    fs->u.fs.fold_slot[victim].aside = false;
    fs->u.fs.fold_slot[victim].used = ++fs->u.fs.fold_uses;
    fs->u.fs.fold_last = (uint8_t)victim;
    return f;
}
static void fold_choose(struct poulsback_context *c, bool now)
{
    struct state *fs = c->bound[FS];
    uint32_t key[SGX535_FS_FOLDS];
    c->fold_waits = c->fold_short = false;
    if (!fold_key(fs, c->constant[1].data, c->constant[1].bytes, key))
        return;
    fs->u.fs.fold_current = fold_variant(c, fs, key, now);
    c->folded = fs->u.fs.fold_current != NULL;
    if (!c->folded && !c->fold_waits)
        poulsback_metrics_fold_generic();
}
static void fold_prepare(struct poulsback_context *c, enum mesa_prim mode)
{
    const struct state *fs = c->bound[FS];
    if (fs->u.fs.folds && !stippled(c, mode) && !sprite_mask(c, mode) &&
        value_fragment(c) == fs->u.fs.backend)
        fold_choose(c, fs->u.fs.refused);
}
/* A variant the backend refuses stays refused for its unit mask. */
static bool sprite_prepare(struct poulsback_context *c, enum mesa_prim mode)
{
    struct state *fs = c->bound[FS];
    const unsigned mask = sprite_mask(c, mode);
    if (!mask)
        return true;
    if (mask != fs->u.fs.sprite_mask) {
        poulsback_fragment_destroy(fs->u.fs.sprite);
        fs->u.fs.sprite_mask = (uint16_t)mask;
        poulsback_fragment_destroy(fs->u.fs.room[ROOM_SPRITE].other);
        fs->u.fs.room[ROOM_SPRITE] = (struct poulsback_room){0};
        fs->u.fs.sprite = variant_create(c->core, poulsback_nir_sprite_fragment(fs->u.fs.nir, mask),
                                         "point sprite coordinates", 0, fs->u.fs.sprite_refusal);
    }
    return fs->u.fs.sprite || refused(c, fs->u.fs.sprite_refusal);
}
/* The rows gl_FragCoord counts from the bottom of: the window's, a wide window's stage too
 * (poulsback_context_fragment_state). */
static uint32_t window_rows(const struct poulsback_context *c)
{
    return c->wide.active ? c->wide.view.height : c->fb.height;
}
/* The room of the program that FRAGMENT stands for: a stipple's, the sprites', the one without a
 * guard round its loops or the bound one. */
static struct poulsback_room *room_of(struct state *fs, const struct poulsback_fragment *fragment)
{
    return &fs->u.fs.room[!fragment                                  ? ROOM_BOUND
                          : fragment == fs->u.fs.stipple[0].fragment ? ROOM_POLYGONS
                          : fragment == fs->u.fs.stipple[1].fragment ? ROOM_LINES
                          : fragment == fs->u.fs.sprite              ? ROOM_SPRITE
                          : fragment == fs->u.fs.unguarded           ? ROOM_UNGUARDED
                                                                     : ROOM_BOUND];
}
/* Whether room_make has a program left to try for FRAGMENT. */
static bool room_left(const struct poulsback_context *c, const struct poulsback_fragment *fragment)
{
    struct state *fs = c->bound[FS];
    const struct poulsback_room *r = room_of(fs, fragment);
    return !c->call_drawn && !fs->u.fs.refused &&
           (r->tries < ARRAY_SIZE(room_reserved) || (r->other && !r->on));
}
/* F in PROGRAM's place for the open call, or without F the last one made, once in a call. */
static bool room_put(struct poulsback_room *r, struct poulsback_fragment **program,
                     struct poulsback_fragment *f)
{
    if (!f && (r->on || !r->other))
        return false;
    if (f && r->on) {
        poulsback_fragment_destroy(*program);
    } else {
        if (f)
            poulsback_fragment_destroy(r->other);
        else
            f = r->other;
        r->other = *program;
    }
    r->on = true;
    *program = f;
    return true;
}
/* The call has ended: the program with more room stays where it DREW. Else the one before it comes
 * back, for the draws that it does. */
static bool room_settle(struct poulsback_room *r, struct poulsback_fragment **program, bool drew)
{
    if (!r->on)
        return false;
    struct poulsback_fragment *const last = *program;
    if (drew) {
        poulsback_fragment_destroy(r->other);
        r->other = NULL;
    } else {
        *program = r->other;
        r->other = last;
    }
    r->on = false;
    return !drew;
}
/* The program that a draw of MODE has made with more room. */
static struct poulsback_fragment **room_program(struct poulsback_context *c, enum mesa_prim mode)
{
    struct state *fs = c->bound[FS];
    if (stippled(c, mode))
        return &fs->u.fs.stipple[line_mode(mode)].fragment;
    if (sprite_mask(c, mode))
        return &fs->u.fs.sprite;
    return fs->u.fs.unguarded && draw_fragment(c, mode) == fs->u.fs.unguarded ? &fs->u.fs.unguarded
                                                                              : &fs->u.fs.backend;
}
/* The program of a draw of MODE again when its epilogue or textures want more constants than it
 * leaves: so many words more stay free (sgx535_fs_from_nir_reserved), first what the longest
 * epilogue takes, at last all that the program can do without. After these the last one is tried
 * again without a compile. It takes the other one's place (room_settle), and the bound program then
 * keeps its projectors. False after the last, or for want of memory: a later draw then tries the
 * same again. */
static bool room_make(struct poulsback_context *c, enum mesa_prim mode)
{
    struct state *fs = c->bound[FS];
    const unsigned mask = sprite_mask(c, mode);
    const bool stipple = stippled(c, mode);
    struct poulsback_fragment **program = room_program(c, mode);
    const bool unguarded = program == &fs->u.fs.unguarded;
    struct poulsback_room *r = room_of(fs, *program);
    nir_shader *own = NULL;
    if (r->tries < ARRAY_SIZE(room_reserved)) /* else no compile reads it */
        own = stipple ? poulsback_nir_stipple_fragment(fs->u.fs.nir, fs->u.fs.stipple_unit,
                                                       line_mode(mode))
              : mask  ? poulsback_nir_sprite_fragment(fs->u.fs.nir, mask)
                      : NULL;
    struct poulsback_fragment *f = NULL;
    const char *why = "";
    while (!f && (own || !(stipple || mask)) && r->tries < ARRAY_SIZE(room_reserved)) {
        f = unguarded ? poulsback_fragment_create_unguarded(c->core, fs->u.fs.nir,
                                                            room_reserved[r->tries], &why)
                      : poulsback_fragment_create_reserved(c->core, own ? own : fs->u.fs.nir,
                                                           room_reserved[r->tries], &why);
        if (!f && !strcmp(why, "memory"))
            break;
        ++r->tries;
    }
    ralloc_free(own);
    const bool first = !r->on;
    if ((!f && r->tries < ARRAY_SIZE(room_reserved)) || !room_put(r, program, f))
        return false;
    c->rooms_on = true;
    note_guard(fs, *program);
    if (first && program == &fs->u.fs.backend) {
        r->proj_mask = fs->u.fs.proj_mask;
        fs->u.fs.proj_mask = 0;
        c->unproj_known = false;
    }
    return true;
}
/* The same for the current call's variant (fold_last), where the program does not draw either. One
 * that stood aside comes back as it is first. */
static bool fold_room_make(struct poulsback_context *c)
{
    struct state *fs = c->bound[FS];
    const unsigned at = fs->u.fs.fold_last;
    struct poulsback_room *r = &fs->u.fs.fold_slot[at].room;
    struct poulsback_fragment *f = NULL;
    char refusal[64];
    if (fs->u.fs.fold_slot[at].aside) {
        fs->u.fs.fold_slot[at].aside = false;
    } else {
        while (!f && r->tries < ARRAY_SIZE(room_reserved)) {
            f = fold_create(c->core, fs, fs->u.fs.fold_slot[at].key, room_reserved[r->tries],
                            refusal);
            if (!f && !strcmp(refusal, "uniform fold: memory"))
                return false;
            ++r->tries;
        }
        if (!room_put(r, &fs->u.fs.fold_slot[at].fragment, f))
            return false;
        c->rooms_on = true;
        note_guard(fs, fs->u.fs.fold_slot[at].fragment);
    }
    fs->u.fs.fold_current = fs->u.fs.fold_slot[at].fragment;
    return true;
}
/* At the end of a call of MODE: which programs stay (room_settle). */
static void rooms_settle(struct poulsback_context *c, enum mesa_prim mode)
{
    struct state *fs = c->bound[FS];
    struct poulsback_fragment **const program[ROOMS] = {&fs->u.fs.backend, &fs->u.fs.unguarded,
                                                        &fs->u.fs.stipple[0].fragment,
                                                        &fs->u.fs.stipple[1].fragment,
                                                        &fs->u.fs.sprite},
                                      **const variant =
                                          &fs->u.fs.fold_slot[fs->u.fs.fold_last].fragment;
    const struct poulsback_fragment *drew = c->call_drawn ? draw_fragment(c, mode) : NULL;
    for (unsigned i = 0; i < ROOMS; i++)
        if (room_settle(&fs->u.fs.room[i], program[i], drew == *program[i]) && i == ROOM_BOUND) {
            fs->u.fs.proj_mask = fs->u.fs.room[i].proj_mask;
            c->unproj_known = false;
        }
    room_settle(&fs->u.fs.fold_slot[fs->u.fs.fold_last].room, variant, drew == *variant);
    c->rooms_on = false;
}
/* Gallium's pattern counts rows from the window's top, gl_FragCoord from its bottom: the texture's
 * row T is the pattern's row (height - 1 - T) mod 32. A line's 16 bits, the lowest first, are twice
 * in every row. Before the frame opens, as the write flushes a frame that samples the old
 * pattern. */
static bool stipple_prepare(struct poulsback_context *c, enum mesa_prim mode)
{
    if (!stippled(c, mode))
        return true;
    struct state *fs = c->bound[FS];
    const bool lines = line_mode(mode);
    const uint32_t line =
        lines ? c->bound[RASTER]->u.raster.line_stipple_pattern | UINT32_C(0x10000) : 0;
    const uint32_t rows = lines ? 0 : window_rows(c) & 31u;
    const char *const texture = lines ? "line stipple texture" : "polygon stipple texture";
    struct pipe_transfer *transfer;
    uint8_t *texel;
    if (!fs->u.fs.stipple[lines].tried) {
        const unsigned unit =
            poulsback_nir_stipple_unit(fs->u.fs.nir, POULSBACK_FRAME_FRAGMENT_TEXTURES);
        fs->u.fs.stipple[lines].tried = true;
        fs->u.fs.stipple_unit = (uint8_t)unit;
        if (unit == POULSBACK_FRAME_FRAGMENT_TEXTURES)
            snprintf(fs->u.fs.stipple[lines].refusal, sizeof(fs->u.fs.stipple[lines].refusal),
                     lines ? "line stipple sampler" : "polygon stipple sampler");
        else
            fs->u.fs.stipple[lines].fragment = variant_create(
                c->core, poulsback_nir_stipple_fragment(fs->u.fs.nir, unit, lines),
                lines ? "line stipple" : "polygon stipple", 0, fs->u.fs.stipple[lines].refusal);
    }
    if (!fs->u.fs.stipple[lines].fragment)
        return refused(c, fs->u.fs.stipple[lines].refusal);
    if (c->stipple.current && c->stipple.rows == rows && c->stipple.line == line)
        return true;
    if (!c->stipple.texture &&
        !(c->stipple.texture = util_pstipple_create_stipple_texture(&c->base, NULL)))
        return refused(c, texture);
    texel =
        pipe_texture_map(&c->base, c->stipple.texture, 0, 0,
                         PIPE_MAP_WRITE | PIPE_MAP_DISCARD_WHOLE_RESOURCE, 0, 0, 32, 32, &transfer);
    if (!texel)
        return refused(c, texture);
    /* a clear texel keeps the fragment, 255 discards it (util_pstipple's) */
    for (uint32_t t = 0; t < 32; t++)
        for (uint32_t x = 0; x < 32; x++)
            texel[(size_t)t * transfer->stride + x] =
                (lines ? line >> (x & 15u) & 1u
                       : c->stipple.pattern[(rows - 1u - t) & 31u] & (UINT32_C(0x80000000) >> x))
                    ? 0
                    : 255;
    pipe_texture_unmap(&c->base, transfer);
    c->stipple.rows = rows;
    c->stipple.line = line;
    c->stipple.current = true;
    return true;
}
static uint32_t scene_color_snapshot(const struct poulsback_context *c)
{
    return poulsback_scene_color_format(poulsback_context_depth_only(c) ? c->scene_target->format
                                                                        : c->fb.cbufs[0].format);
}
/* The winding that CULL_FACE and FRONT_CCW cull, in the window's orientation (viewport y scale
 * negative: a CCW front face is CW there). */
static enum poulsback_frame_cull mte_cull(unsigned cull_face, bool front_ccw)
{
    if (cull_face != PIPE_FACE_BACK && cull_face != PIPE_FACE_FRONT)
        return POULSBACK_FRAME_CULL_NONE;
    return (cull_face == PIPE_FACE_BACK) == front_ccw ? POULSBACK_FRAME_CULL_CW
                                                      : POULSBACK_FRAME_CULL_CCW;
}
/* FB's frame shape. OBJECT: a frame object drawn from the window's own state, none of the bound
 * one. RAW: FB alone, no clear and no depth target. COLOUR: a solid draw's. */
static int shape_of(struct poulsback_context *c, const struct pipe_framebuffer_state *fb, bool raw,
                    enum poulsback_frame_shade shade, const uint32_t *colour, bool object,
                    struct poulsback_frame_shape *shape)
{
    const struct pipe_rasterizer_state *rs = object ? NULL : &c->bound[RASTER]->u.raster;
    const struct pipe_depth_stencil_alpha_state *z = object ? NULL : &c->bound[DEPTH]->u.depth;
    const bool depth = !raw && c->scene_depth_target;
    uint32_t format = c->scene_color_format;
    if (object) {
        const bool depth_only = !fb->nr_cbufs && fb->zsbuf.texture;
        format = poulsback_scene_color_format(depth_only ? PIPE_FORMAT_B8G8R8A8_UNORM
                                                         : fb->cbufs[0].format);
    }
    if (format != PIPE_FORMAT_B8G8R8A8_UNORM)
        return shape_refused(c, "the frame's colour target");
    if (!object && !depth && (z->depth_enabled || z->depth_writemask))
        return shape_refused(c, "the frame's depth");
    /* The TA always takes the hardware's own edge rule (bottom_edge_rule 1): GL takes either
     * consistent one. */
    if (!object && rs->half_pixel_center != 1)
        return shape_refused(c, "the frame's rasterizer rules");
    /* a draw sends its own viewport words (draw_viewport) */
    if (!object && !poulsback_context_viewport_reaches(c))
        return shape_refused(c, "the frame's viewport");
    *shape = (struct poulsback_frame_shape){.width = fb->width,
                                            .height = fb->height,
                                            .no_depth = !depth,
                                            .shade = shade,
                                            .cull = object ? POULSBACK_FRAME_CULL_NONE
                                                           : mte_cull(rs->cull_face, rs->front_ccw),
                                            .clear_argb = raw ? 0 : c->frame_clear};
    if (shade == POULSBACK_FRAME_SOLID)
        memcpy(shape->colour, colour, sizeof(shape->colour));
    return 0;
}
int poulsback_context_frame_shape(struct poulsback_context *c, enum poulsback_frame_shade shade,
                                  const uint32_t *colour, bool object,
                                  struct poulsback_frame_shape *shape)
{
    return shape_of(c, &c->fb, false, shade, colour, object, shape);
}
int poulsback_context_raw_shape(struct poulsback_context *c,
                                const struct pipe_framebuffer_state *fb,
                                struct poulsback_frame_shape *shape)
{
    return shape_of(c, fb, true, POULSBACK_FRAME_SOLID, poulsback_template_uniforms, true, shape);
}
/* ---- GPU vertex shading (docs/internals/mesa/draw-state.md#gpu-vertex-shading) ---- */

static int gpu_refused(struct poulsback_context *c, const char *why)
{
    /* the process's last traced reason, shared by its contexts' threads */
    static const char *last;
    if (__atomic_exchange_n(&last, why, __ATOMIC_RELAXED) != why)
        POULSBACK_TRACE("vs: draw refused by the GPU path: %s\n", why);
    return shape_refused(c, why);
}
/* The ISPA object by Gallium's coordinate origin (HW-PNT-001): st gives sprite_coord_mode in the
 * target's row order, UPPER_LEFT being t = 0 on the row-0 side. */
static const uint8_t sprite_object[2] = {[PIPE_SPRITE_COORD_UPPER_LEFT] = SGX535_ISP_SPRITE01UV,
                                         [PIPE_SPRITE_COORD_LOWER_LEFT] = SGX535_ISP_SPRITE10UV};
static const struct poulsback_frame_fragment *
gpu_fragment_bind(struct poulsback_context *c, const struct pipe_draw_info *info,
                  const struct poulsback_fragment_texture *textures, bool color_flat,
                  bool depth_copy, uint8_t counter, unsigned face, uint64_t vertex_loops,
                  uint8_t *wants, bool *dirty, const char **refusal)
{
    struct poulsback_fragment *fragment = draw_fragment(c, info->mode);
    const struct poulsback_fragment_state *packed = poulsback_context_fragment_state(c, color_flat);
    if (!packed)
        return NULL;
    struct poulsback_fragment_state state = *packed;
    uint32_t viewport[6], samplers = poulsback_fragment_samplers(fragment);
    state.invariant = poulsback_vertex_shader_invariant(c->bound[VS]->u.vs.gpu);
    state.unorm = c->vertex_unorm;
    const enum mesa_prim prim = u_reduced_prim(info->mode);
    const bool sink = poulsback_context_depth_only(c) && c->scene_target == c->depth_only_sink;
    state.isp.vistest = counter;
    /* An active query counts tagged objects only: a draw that writes no colour keeps its tag
     * (docs/internals/mesa/draw-state.md#occlusion-queries). The depth-only sink tags through its
     * own colour. */
    state.key.keep_tag = !sink && counter && sgx535_fs_epilogue_no_color(&state.key);
    state.isp.object = (const uint8_t[MESA_PRIM_TRIANGLES + 1]){
        [MESA_PRIM_POINTS] = SGX535_ISP_SPRITES, [MESA_PRIM_LINES] = SGX535_ISP_LINES}[prim];
    /* A sprite object: the ISP fills TC0. */
    const struct pipe_rasterizer_state *rs = &c->bound[RASTER]->u.raster;
    if (prim == MESA_PRIM_POINTS && rs->point_quad_rasterization &&
        poulsback_fragment_reads_point_coord(fragment))
        state.isp.object = sprite_object[rs->sprite_coord_mode];
    /* ISPA 31:28 holds the width - 1. */
    if (prim == MESA_PRIM_LINES)
        state.isp.width = (uint8_t)(width_pixels(rs->line_width) - 1u);
    if (prim == MESA_PRIM_TRIANGLES)
        polygon_mode_isp(rs, &state.isp);
    else if (state.isp.stencil_test)
        /* GL gives points and lines the front face's state, the ISP no face to choose one by */
        poulsback_fragment_one_face(&state, false);
    polygon_offset_isp(rs, prim, &state.isp);
    if (face)
        polygon_pair_isp(rs, face, &state.isp);
    state.cb0 = c->constant[1].data, state.bytes = c->constant[1].bytes;
    if (poulsback_fragment_loops_at_all(fragment)) {
        /* The loops' instances: the draw mask's pixels, twice them for a pair's face, so that both
         * faces' loops together stay within the budget. All bands of a draw have its cap. */
        struct sgx535_rect box;
        poulsback_context_draw_mask(c, &box);
        state.pixels =
            (c->banded ? c->band_pixels : poulsback_context_draw_pixels(c)) * (face ? 2u : 1u);
        state.band_pixels = (uint64_t)(box.x1 - box.x0) * (face ? 4u : 2u);
        state.vertex_loops = vertex_loops;
        state.second_face = face == PIPE_FACE_BACK;
    }
    state.frame = poulsback_ws_render_open_frame(c->render);
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; ++u)
        state.texture[u] = samplers >> u & 1u ? &textures[u] : NULL;
    *wants = state.isp.stencil_test; /* POULSBACK_WANTS_STENCIL, bit 0 */
    float units = 0.0f;
    if (state.isp.offset) {
        if (sgx_frame_core_of(c->core)->offset_apart)
            *wants |= POULSBACK_WANTS_OFFSET;
        else
            units = state.isp.offset_units;
    }
    state.viewport = poulsback_context_draw_viewport(c, units, viewport);
    *dirty = poulsback_fragment_writes_stencil(&state.isp);
    /* The ISP's stencil-update erratum needs its punch-through variant when the draw mask is
     * smaller than the target
     * (docs/internals/mesa/draw-state.md#stencil-writes-under-a-cut-draw-mask). */
    state.key.stencil_pt =
        *dirty && poulsback_context_draw_mask_cut(c, c->bound[RASTER]->u.raster.scissor);
    state.key.two_face = state.key.stencil_pt && !poulsback_fragment_one_reference(&state.isp);
    state.key.alpha_translucent = poulsback_fragment_alpha_translucent(&state);
    if (likely(!c->faces_apart)) {
        const struct poulsback_frame_fragment *drawn =
            sink ? poulsback_fragment_draw_depth_sink(fragment, &state, refusal, depth_copy)
                 : poulsback_fragment_draw(fragment, &state, refusal);
        if (drawn || *refusal != poulsback_two_references)
            return drawn;
    }
    /* The face that the draw has alone: of a pair, or beside a culled one. */
    const unsigned alone = face                               ? face
                           : rs->cull_face == PIPE_FACE_BACK  ? PIPE_FACE_FRONT
                           : rs->cull_face == PIPE_FACE_FRONT ? PIPE_FACE_BACK
                                                              : PIPE_FACE_NONE;
    if (!alone)
        return NULL;
    c->faces_apart = face != 0;
    poulsback_fragment_one_face(&state, alone == PIPE_FACE_BACK);
    return sink ? poulsback_fragment_draw_depth_sink(fragment, &state, refusal, depth_copy)
                : poulsback_fragment_draw(fragment, &state, refusal);
}

/* The key of the vertex program's variants. The textures are captured and released: each operation
 * takes its own holds. */
static int vertex_forms(struct poulsback_context *c, uint32_t samplers,
                        struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS],
                        const char **refusal)
{
    struct poulsback_texture_capture probe;
    struct poulsback_fragment_texture textures[SGX535_VERTEX_SAMPLERS];
    probe.count = 0;
    int e = poulsback_context_textures_capture(c, MESA_SHADER_VERTEX, samplers, 0, textures,
                                               refusal, &probe);
    int cleanup = poulsback_context_texture_capture_release(&probe);
    if (!e)
        poulsback_vertex_forms(samplers, textures, forms);
    return e ? e : cleanup;
}

/* A pair draws every triangle twice. */
static uint64_t polygon_pair_vertices(enum mesa_prim mode, unsigned count)
{
    if (!u_trim_pipe_prim(mode, &count))
        return 0;
    uint64_t triangles = mode == MESA_PRIM_TRIANGLES ? count / 3u
                         : mode == MESA_PRIM_QUADS   ? (uint64_t)count / 4u * 2u
                                                     : count - 2u;
    return triangles * 6u;
}

/* The vertex invocations of COUNT vertices of MODE converted to lists: the loop cap's instances. */
static uint64_t list_vertices(enum mesa_prim mode, unsigned count)
{
    if (!u_trim_pipe_prim(mode, &count))
        return 0;
    switch (mode) {
    case MESA_PRIM_LINE_STRIP:
        return 2ull * (count - 1u);
    case MESA_PRIM_LINE_LOOP:
        return 2ull * count;
    case MESA_PRIM_TRIANGLE_STRIP:
    case MESA_PRIM_TRIANGLE_FAN:
    case MESA_PRIM_POLYGON:
        return 3ull * (count - 2u);
    case MESA_PRIM_QUADS:
        return (uint64_t)count / 4u * 6u;
    case MESA_PRIM_QUAD_STRIP:
        return (uint64_t)(count - 2u) / 2u * 6u;
    default:
        return count;
    }
}
static uint32_t straight_code(uint32_t instructions, uint32_t loop_k)
{
    return instructions > loop_k ? instructions - loop_k : 0;
}
/* The rows of a band whose code outside loops stays within SGX535_LOOP_BAND, and which with its
 * loops costs at most ROOM: even, so that no 2 x 2 quad straddles two bands, and whole tiles where
 * that many fit. STRAIGHT and LOOPS are a pixel's. */
static unsigned band_rows(const struct poulsback_context *c, uint64_t straight, uint64_t loops,
                          uint64_t room)
{
    struct sgx535_rect box;
    poulsback_context_draw_mask(c, &box);
    const uint64_t width = (uint64_t)(box.x1 - box.x0);
    uint64_t rows = 4096u;
    if (straight * width > 0)
        rows = MIN2(rows, SGX535_LOOP_BAND / (straight * width));
    if (loops * width > 0)
        rows = MIN2(rows, room / ((straight + loops) * width));
    return rows >= 16u ? (unsigned)rows & ~15u : rows >= 4u ? (unsigned)rows & ~1u : 2u;
}

/* What the operations of one call share. */
struct gpu_call {
    const struct pipe_draw_info *info;
    const struct poulsback_frame_gpu_draw *prototype;
    const struct poulsback_local_area *local;
    const struct sgx535_vertex_sampler *forms; /* SGX535_VERTEX_SAMPLERS entries */
    const struct sgx535_loop_draw *loops;      /* the vertex program's, or NULL */
    uint64_t vertex_loops;                     /* their charge over all of DRAWS */
    uint32_t mask_slot;
    uint32_t box;    /* the units read inside their texel-centre box (box_units) */
    uint32_t period; /* the container units read within one period (box_units) */
    uint32_t direct; /* the NPOT units whose reads drop the USE map (bias_slots) */
    bool depth_copy, color_flat, pair;
    bool open; /* an open draw: DRAWS are several GL calls' */
    /* An open draw's: MODES[I] is DRAWS[I]'s mode, of INFO's primitive class. */
    const uint8_t *modes;
    const struct pipe_draw_start_count_bias *draws;
};

/* Whether D writes every pixel of its one colour target whatever the target held
 * (docs/internals/mesa/frames.md#covering-first-draw). */
static bool first_draw_covers(struct poulsback_context *c, const struct gpu_call *call,
                              const struct pipe_draw_start_count_bias *d)
{
    const struct pipe_draw_info *info = call->info;
    const enum mesa_prim mode =
        call->modes ? (enum mesa_prim)call->modes[d - call->draws] : info->mode;
    const struct pipe_rasterizer_state *r = &c->bound[RASTER]->u.raster;
    const struct pipe_blend_state *b = &c->bound[BLEND]->u.blend;
    const struct pipe_surface *s = &c->fb.cbufs[0];
    const struct pipe_depth_stencil_alpha_state *z = &c->bound[DEPTH]->u.depth;
    const unsigned count = mode == MESA_PRIM_TRIANGLES ? 6u : 4u;
    if ((mode != MESA_PRIM_TRIANGLES && mode != MESA_PRIM_TRIANGLE_STRIP &&
         mode != MESA_PRIM_TRIANGLE_FAN) ||
        d->count != count || call->pair || call->depth_copy || c->fb.nr_cbufs != 1 || !s->texture ||
        /* a depth or stencil attachment the draw neither tests nor writes keeps its own load */
        (c->fb.zsbuf.texture && (z->depth_enabled || z->depth_writemask || z->stencil[0].enabled ||
                                 z->stencil[1].enabled)) ||
        c->fb.samples > 1 || c->slice || c->fanout.nr_cbufs ||
        poulsback_surface_mixed(&c->fb) != POULSBACK_MIXED_NONE || b->rt[0].blend_enable ||
        b->logicop_enable || b->alpha_to_coverage ||
        !util_format_colormask_full(util_format_description(s->format), b->rt[0].colormask) ||
        z->alpha_enabled || c->bound[FS]->u.fs.nir->info.fs.uses_discard || r->rasterizer_discard ||
        r->cull_face != PIPE_FACE_NONE || r->fill_front != PIPE_POLYGON_MODE_FILL ||
        r->fill_back != PIPE_POLYGON_MODE_FILL || r->clip_plane_enable || stippled(c, mode))
        return false;
    float zw[2], xy[6][2];
    const int input = poulsback_vertex_shader_position_input(c->bound[VS]->u.vs.gpu, zw);
    if (input < 0 || !(zw[1] > 0.0f) || !(fabsf(zw[0]) <= zw[1]) ||
        (r->clip_halfz && !(zw[0] >= 0.0f)) ||
        poulsback_vertex_input_xy(c, info, d, (unsigned)input, count, xy))
        return false;
    /* Unclipped window coordinates: a clamp would merge distinct off-target vertices into one
     * corner. */
    float low[2] = {INFINITY, INFINITY}, high[2] = {-INFINITY, -INFINITY};
    for (unsigned k = 0; k < count; k++)
        for (unsigned a = 0; a < 2u; a++) {
            xy[k][a] = xy[k][a] / zw[1] * c->viewport.scale[a] + c->viewport.translate[a];
            if (!isfinite(xy[k][a]))
                return false;
            low[a] = MIN2(low[a], xy[k][a]), high[a] = MAX2(high[a], xy[k][a]);
        }
    float x0 = 0.0f, y0 = 0.0f, x1 = (float)c->fb.width, y1 = (float)c->fb.height;
    if (r->scissor)
        x0 = (float)c->scissor.minx, y0 = (float)c->scissor.miny, x1 = (float)c->scissor.maxx,
        y1 = (float)c->scissor.maxy;
    if (!(low[0] <= 0.0f && low[1] <= 0.0f && high[0] >= (float)c->fb.width &&
          high[1] >= (float)c->fb.height) ||
        x0 > 0.0f || y0 > 0.0f || x1 < (float)c->fb.width || y1 < (float)c->fb.height ||
        poulsback_context_draw_mask_cut(c, r->scissor))
        return false;
    unsigned corner[6];
    return poulsback_vertex_rect_corners(mode, xy, low, high, corner);
}

/* The backend refused FRAGMENT for an operation of CALL: what call_redrawn may draw it without, or
 * with. Nothing once a part is drawn: the refusal is this operation's, not the later parts'
 * (run_draw). Nor without the uniform-value variant of a refused program, which nothing else draws. */
static void fragment_declined(struct poulsback_context *c, const struct gpu_call *call,
                              const struct poulsback_fragment *fragment, const char *refusal)
{
    struct state *fs = c->bound[FS];
    c->declined = 0;
    if (c->call_drawn)
        return;
    if (refusal == poulsback_two_references) {
        c->declined |= c->faces_apart ? 0 : DECLINED_FACES;
        return;
    }
    if (call->period) {
        c->declined |= DECLINED_PERIOD;
        poulsback_metrics_box(POULSBACK_METRICS_BOX_DECLINED, (uint32_t)util_bitcount(call->period),
                              0);
    }
    if (fragment == fs->u.fs.twin_current) {
        c->declined |= DECLINED_TWIN;
    } else if (fragment == fs->u.fs.fold_current) {
        c->fold_short = !strncmp(refusal, "constants", 9);
        c->declined |= !fs->u.fs.refused ? DECLINED_FOLD : c->fold_short ? DECLINED_FOLD_ROOM : 0;
    } else if (room_left(c, fragment) && !strncmp(refusal, "constants", 9)) {
        c->declined |= DECLINED_ROOM;
        /* the first program's room is an epilogue's: too little for the body's own words */
        if (!refusal[9])
            room_of(fs, fragment)->tries = MAX2(room_of(fs, fragment)->tries, 1u);
    } else if (c->fold_short) {
        c->declined |= DECLINED_FOLD_ROOM;
    }
}

/* Whether a sub-draw of RUN is an unindexed list, which the shared sequence takes alone. */
static bool run_has_list(const struct poulsback_index_plan *run)
{
    for (uint32_t k = 0; k < run->part_count; k++)
        if (run->parts[k].sequence)
            return true;
    return false;
}
/* ---- Kept draws: a draw in a state that one of the last ones resolved, with other textures of the
 * same class, vertices or vertex constants, takes that one's programs and pixel state. ---- */

/* What a texture may change beside its words, for one unit. */
struct kept_unit {
    struct sgx535_fs_sampler form;
    uint32_t size[2]; /* of a unit with the linear coordinate bias, else 0 */
    bool level0, biased, npot;
};
struct poulsback_kept_draw {
    bool on;
    uint8_t wants; /* POULSBACK_WANTS_ bits */
    bool damaged, color_flat;
    bool generic; /* the program in place of a variant for its uniforms' values */
    /* the bound state by value */
    uint64_t object[STATE_KINDS];
    uint32_t state_serial; /* at the last use: equal needs no compare of the block to MIN_SAMPLES */
    struct pipe_viewport_state viewport;
    struct pipe_blend_color blend_color;
    struct pipe_stencil_ref stencil_ref;
    unsigned sample_mask, min_samples;
    unsigned vb_count;
    uint32_t vertex_serial, pixel_serial; /* constant[]'s */
    unsigned pixel_bytes;
    uint8_t pixel[256]; /* the fragment constants, where they fit */
    /* the frame; a clear of its colour starts a new job, another SEQUENCE */
    uint64_t frames, sequence;
    const struct pipe_resource *target, *depth;
    uint32_t color_format;
    /* what it was resolved to */
    const struct poulsback_fragment *program;
    uint64_t vertex_id;
    struct poulsback_vertex_bias bias;
    struct poulsback_frame_gpu_draw prototype;
    uint32_t constants[SGX535_VERTEX_CONSTANTS];
    uint32_t direct;
    struct poulsback_frame_shape shape;
    struct poulsback_fragment_kept fragment;
    struct kept_unit unit[SGX535_FS_MAX_SAMPLERS];
};
/* A hit on its way to the operation, which takes CAPTURE. */
struct poulsback_kept_use {
    struct poulsback_kept_draw *draw;
    struct poulsback_texture_capture capture;
    struct poulsback_fragment_texture textures[SGX535_FS_MAX_SAMPLERS];
};
static bool bias_unit(struct poulsback_context *c, uint32_t u, uint32_t size[2], bool *npot);

/* Whether unit U is captured one way for every draw; else box_units asks the draw's vertices, and
 * a capture without their answer may copy the texture. */
static bool kept_whole(struct poulsback_context *c, unsigned u)
{
    struct poulsback_sampler_binding b;
    uint32_t size[2];
    return !poulsback_sampler_binding_peek(c->samplers, MESA_SHADER_FRAGMENT, u, &b) &&
           !poulsback_context_box_texture(&b, &size[0], &size[1]) &&
           !poulsback_context_container_kept(c, &b);
}
/* Unit U's class with the captured texture T. */
static void kept_class(struct poulsback_context *c, unsigned u, uint32_t level0_units,
                       const struct poulsback_fragment_texture *t, struct kept_unit *k)
{
    uint32_t size[2] = {0, 0};
    k->form = t->form;
    k->level0 = level0_units >> u & 1u && t->level0;
    k->npot = false;
    k->biased = bias_unit(c, u, size, &k->npot);
    k->size[0] = k->biased ? size[0] : 0u;
    k->size[1] = k->biased ? size[1] : 0u;
    k->npot &= k->biased;
}
static bool kept_unit_same(const struct kept_unit *a, const struct kept_unit *b)
{
    return !memcmp(&a->form, &b->form, sizeof(a->form)) && a->size[0] == b->size[0] &&
           a->size[1] == b->size[1] && a->level0 == b->level0 && a->biased == b->biased &&
           a->npot == b->npot;
}
/* The states that no kept draw has, before the frame is ready. */
static bool kept_state(struct poulsback_context *c, enum mesa_prim mode, bool depth_copy)
{
    const struct state *fs = c->bound[FS];
    return fs->u.fs.backend && !stippled(c, mode) && !depth_copy && !c->mipmap_pass &&
           !c->cover_copy && !c->query_active && !c->slice && !c->fanout.nr_cbufs &&
           !c->wide.active && !c->viewport_past && !c->robust_access && !c->rooms_on;
}
static bool kept_damaged(const struct poulsback_context *c)
{
    struct pipe_scissor_state damage;
    return poulsback_context_damage(c, &damage);
}
/* Whether the bound state is K's; the frame is ready. */
static bool kept_same(struct poulsback_context *c, struct poulsback_kept_draw *k, uint64_t sequence)
{
    if (!k->on || k->sequence != sequence || k->frames != c->frames)
        return false;
    if (k->state_serial != c->state_serial) {
        for (unsigned i = 0; i < STATE_KINDS; i++)
            if (!c->bound[i] || c->bound[i]->made != k->object[i])
                return false;
        if (memcmp(&k->viewport, &c->viewport, sizeof(k->viewport)) ||
            k->sample_mask != c->sample_mask ||
            memcmp(&k->blend_color, &c->blend_color, sizeof(k->blend_color)) ||
            k->min_samples != c->min_samples ||
            memcmp(&k->stencil_ref, &c->stencil_ref, sizeof(k->stencil_ref)))
            return false;
    }
    if (k->vb_count != c->vb_count || k->target != c->scene_target ||
        k->depth != c->scene_depth_target || k->color_format != c->scene_color_format ||
        k->damaged != kept_damaged(c) || c->constant[0].lost || c->constant[1].lost)
        return false;
    if (k->pixel_serial != c->constant[1].serial) {
        const unsigned bytes = c->constant[1].bytes;
        if (bytes != k->pixel_bytes || bytes > sizeof(k->pixel) ||
            (bytes && memcmp(k->pixel, c->constant[1].data, bytes)))
            return false;
        k->pixel_serial = c->constant[1].serial;
    }
    k->state_serial = c->state_serial;
    return true;
}
/* A search found nothing, or the state has no kept draws. A client whose every draw is new, by its
 * fragment constants say, would pay for each search and store: after KEPT_MISSES in a row the next
 * calls do without, twice as many each time that no hit comes in between. After a pause one search
 * more than draws are kept shows whether states come again. */
static void kept_missed(struct poulsback_context *c)
{
    enum { KEPT_MISSES = 16, KEPT_PAUSE = 16, KEPT_PAUSE_MAX = 1024 };
    if (++c->kept.missed < KEPT_MISSES)
        return;
    c->kept.missed = KEPT_MISSES - (POULSBACK_KEPT_DRAWS + 1);
    c->kept.rest = CLAMP(2u * c->kept.rest, KEPT_PAUSE, KEPT_PAUSE_MAX);
    c->kept.pause = c->kept.rest;
}
/* The entry that a new draw takes, the longest unused, or the one just used: first in ORDER. */
static struct poulsback_kept_draw *kept_first(struct poulsback_context *c, unsigned at)
{
    const uint8_t i = c->kept.order[at];
    memmove(&c->kept.order[1], &c->kept.order[0], at);
    c->kept.order[0] = i;
    return &c->kept.draw[i];
}
/* Keeps the draw G that the first operation of a call has just appended. UNMAPPED: the units whose
 * form lost its bias to the vertex program after the capture. */
static void kept_store(struct poulsback_context *c, const struct gpu_call *call,
                       const struct poulsback_frame_gpu_draw *g,
                       const struct poulsback_frame_shape *shape,
                       const struct poulsback_fragment *program,
                       const struct poulsback_fragment_texture *textures, uint32_t unmapped,
                       uint8_t wants)
{
    const struct state *vs = c->bound[VS], *fs = c->bound[FS];
    const struct pipe_rasterizer_state *rs = &c->bound[RASTER]->u.raster;
    bool own = program == fs->u.fs.backend;
    for (unsigned i = 0; !own && i < ARRAY_SIZE(fs->u.fs.unproj); i++)
        own = program == fs->u.fs.unproj[i].fragment;
    for (unsigned i = 0; i < STATE_KINDS; i++)
        own &= c->bound[i] && c->bound[i]->made;
    if (!own || c->fold_waits || c->folded || c->fold_short || fs->u.fs.twin_current ||
        c->rooms_on || c->period_off)
        return;
    if (rs->fill_front != PIPE_POLYGON_MODE_FILL || rs->fill_back != PIPE_POLYGON_MODE_FILL ||
        call->pair || c->faces_apart || c->sent_viewport || c->uncut ||
        (call->color_flat && g->color) || call->loops || call->local->slot || call->mask_slot ||
        call->box || call->period || poulsback_vertex_shader_samplers(vs->u.vs.gpu))
        return;
    if (!c->kept.draw) {
        c->kept.draw = calloc(POULSBACK_KEPT_DRAWS, sizeof(*c->kept.draw));
        if (!c->kept.draw) /* the draw is made; the next ones go the whole way, too */
            return;
        for (unsigned i = 0; i < POULSBACK_KEPT_DRAWS; i++)
            c->kept.order[i] = (uint8_t)i;
    }
    struct poulsback_kept_draw *k = &c->kept.draw[c->kept.order[POULSBACK_KEPT_DRAWS - 1u]];
    k->on = false;
    if (!poulsback_fragment_keep(program, g->fragment, ++c->kept.generation, &k->fragment))
        return;
    for (uint32_t m = k->fragment.units; m; m &= m - 1u) {
        const unsigned u = (unsigned)__builtin_ctz(m);
        if (!kept_whole(c, u))
            return;
        kept_class(c, u, k->fragment.level0_units, &textures[u], &k->unit[u]);
        if (unmapped >> u & 1u)
            k->unit[u].form.apron = SGX535_FS_APRON_BIAS;
    }
    kept_first(c, POULSBACK_KEPT_DRAWS - 1u);
    for (unsigned i = 0; i < STATE_KINDS; i++)
        k->object[i] = c->bound[i]->made;
    k->state_serial = c->state_serial;
    k->viewport = c->viewport, k->blend_color = c->blend_color, k->stencil_ref = c->stencil_ref;
    k->sample_mask = c->sample_mask, k->min_samples = c->min_samples;
    k->vb_count = c->vb_count;
    k->vertex_serial = c->constant[0].serial;
    k->pixel_serial = c->constant[1].serial, k->pixel_bytes = c->constant[1].bytes;
    if (k->pixel_bytes && k->pixel_bytes <= sizeof(k->pixel))
        memcpy(k->pixel, c->constant[1].data, k->pixel_bytes);
    k->frames = c->frames, k->sequence = poulsback_ws_render_frame_sequence(c->render);
    k->target = c->scene_target, k->depth = c->scene_depth_target;
    k->color_format = c->scene_color_format, k->damaged = kept_damaged(c);
    k->wants = wants, k->color_flat = call->color_flat;
    uint32_t key[SGX535_FS_FOLDS];
    k->generic = fs->u.fs.folds && value_fragment(c) == fs->u.fs.backend &&
                 fold_key(fs, c->constant[1].data, c->constant[1].bytes, key);
    k->program = program;
    k->prototype = *call->prototype;
    k->vertex_id = k->prototype.program->id;
    poulsback_vertex_shader_keep(vs->u.vs.gpu, &k->bias);
    memcpy(k->constants, call->prototype->constants,
           call->prototype->constant_count * sizeof(k->constants[0]));
    k->prototype.constants = k->constants;
    k->direct = call->direct;
    k->shape = *shape;
    k->on = true;
    poulsback_metrics_kept(false);
}
/* Drops the USE map of the UNITS whose bias the vertex program carries
 * (docs/internals/mesa/resources.md#linear-coordinate-bias); the units that had one. */
static uint32_t direct_reads(struct poulsback_fragment_texture *textures, uint32_t units)
{
    uint32_t had = 0;
    for (uint32_t m = units; m; m &= m - 1u) {
        const unsigned u = (unsigned)__builtin_ctz(m);
        struct sgx535_fs_sampler *form = &textures[u].form;
        if (form->apron == SGX535_FS_APRON_BIAS && !form->wrap[0] && !form->wrap[1])
            form->apron = SGX535_FS_APRON_NONE, had |= 1u << u;
    }
    return had;
}
/* One GPU draw of the index list INDICES. WHOLE: they are all of DRAW's, or a run from DRAW; a
 * covering first draw needs that. 1 drew it. -ERANGE: draw it in bands of band_rows rows. -E2BIG
 * with vertex_sliced: draw smaller slices. A capacity error or -EOPNOTSUPP appended no draw; any
 * other error stops the context. */
static int gpu_operation(struct poulsback_context *c, const struct gpu_call *call,
                         const struct pipe_draw_start_count_bias *draw,
                         const struct poulsback_index_plan *indices, bool whole)
{
    const struct pipe_draw_info *info = call->info;
    const struct poulsback_local_area *local = call->local;
    const uint32_t mask_slot = call->mask_slot;
    const bool pair = call->pair, color_flat = call->color_flat, depth_copy = call->depth_copy;
    /* the first operation of a call alone; every later one resolves its state itself */
    struct poulsback_kept_use *const use = c->kept.next;
    const bool store = c->kept.armed;
    c->kept.next = NULL, c->kept.armed = false;
    struct poulsback_texture_capture own_capture;
    struct poulsback_fragment_texture own_textures[SGX535_FS_MAX_SAMPLERS];
    struct poulsback_texture_capture *const capture = use ? &use->capture : &own_capture;
    struct poulsback_fragment_texture *const textures = use ? use->textures : own_textures;
    struct poulsback_fragment_texture vertex_textures[SGX535_VERTEX_SAMPLERS];
    uint32_t unmapped = 0;
    const char *refusal = "a blend factor without a form";
    const struct poulsback_vertex_shader *vs = c->bound[VS]->u.vs.gpu;
    const uint32_t vertex_samplers = poulsback_vertex_shader_samplers(vs);
    struct poulsback_fragment *fragment = draw_fragment(c, info->mode);
    const struct state *fs = c->bound[FS];
    /* st has no binding for the unit of the stipple pattern. */
    const uint32_t pattern = stippled(c, info->mode) ? 1u << fs->u.fs.stipple_unit : 0;
    struct poulsback_vertex_plan inputs;
    if (!use)
        capture->count = 0;
    inputs.upload = NULL;
    bool declined = false, fatal = false;
    const bool cover =
        whole && !c->frame_cleared && c->color_load && first_draw_covers(c, call, draw);
    int e = use ? 0
                : poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT,
                                                     poulsback_fragment_samplers(fragment) &
                                                         ~pattern & ~call->period,
                                                     call->box, textures, &refusal, capture);
    if (!e && call->period) {
        for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
            if (call->period >> u & 1u)
                memcpy(&textures[u], &c->period.t[u],
                       poulsback_fragment_texture_bytes(&c->period.t[u]));
        e = poulsback_context_texture_capture_share(capture, &c->period.capture);
    }
    if (!e && pattern)
        e = poulsback_context_stipple_capture(c, &textures[fs->u.fs.stipple_unit], &refusal,
                                              capture);
    if (!e && vertex_samplers)
        e = poulsback_context_textures_capture(c, MESA_SHADER_VERTEX, vertex_samplers, 0,
                                               vertex_textures, &refusal, capture);
    /* A split, reclaim or batch change can change a texture's form after gpu_draw linked the
     * program for it. */
    if (!e && vertex_samplers) {
        struct sgx535_vertex_sampler now[SGX535_VERTEX_SAMPLERS];
        poulsback_vertex_forms(vertex_samplers, vertex_textures, now);
        if (memcmp(now, call->forms, sizeof(now))) {
            refusal = "a vertex texture's form changed";
            e = -EOPNOTSUPP;
        }
    }
    if (e) {
        declined = e == -EOPNOTSUPP;
        goto done;
    }
    /* The vertex program carries these units' bias: no USE map, so the reads stay the PDS's
     * (docs/internals/mesa/resources.md#linear-coordinate-bias). */
    unmapped = direct_reads(textures, call->direct);
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        struct poulsback_frame_gpu_draw g = *call->prototype, mate;
        struct poulsback_frame_fragment faces[2];
        uint32_t face_constants[2][SGX535_FS_MAX_CONSTANTS];
        const uint32_t *pair_constants = NULL;
        struct poulsback_object_plan objects;
        struct poulsback_load_plan load;
        uint8_t wants = 0;
        bool dirty = false;
        e = poulsback_context_load_begin(c, capture, cover, &load);
        if (e)
            break;
        const uint8_t counter = poulsback_context_query_counter_peek(c);
        struct poulsback_kept_draw *kept = use && !attempt && !counter ? use->draw : NULL;
        if (kept &&
            !poulsback_fragment_kept_textures(&kept->fragment, textures, &c->kept.generation))
            kept = NULL;
        /* the capture may have ended the frame whose copy of the memory it names */
        if (kept && kept->fragment.memory &&
            kept->sequence != poulsback_ws_render_frame_sequence(c->render))
            kept = NULL;
        if (kept)
            g.fragment = &kept->fragment.frame, wants = kept->wants;
        else
            g.fragment = gpu_fragment_bind(c, info, textures, g.color && color_flat, depth_copy,
                                           counter, pair ? PIPE_FACE_FRONT : 0, call->vertex_loops,
                                           &wants, &dirty, &refusal);
        if (!g.fragment) {
            declined = true;
            fragment_declined(c, call, fragment, refusal);
            e = -EOPNOTSUPP;
            break;
        }
        if (pair) {
            faces[0] = *g.fragment;
            if (faces[0].constant_count) {
                memcpy(face_constants[0], faces[0].constants, faces[0].constant_count * 4u);
                faces[0].constants = face_constants[0];
            }
            uint8_t back_wants;
            const struct poulsback_frame_fragment *back = gpu_fragment_bind(
                c, info, textures, g.color && color_flat, depth_copy, counter, PIPE_FACE_BACK,
                call->vertex_loops, &back_wants, &dirty, &refusal);
            if (!back) {
                declined = true;
                fragment_declined(c, call, fragment, refusal);
                e = -EOPNOTSUPP;
                break;
            }
            wants |= back_wants;
            faces[1] = *back;
            pair_constants = back->constants;
            /* the feedback words of two stencil references differ, and no others */
            if (faces[0].constant_count != faces[1].constant_count ||
                (faces[0].constant_count && !c->faces_apart &&
                 memcmp(face_constants[0], pair_constants, faces[0].constant_count * 4u))) {
                e = -EOPNOTSUPP;
                declined = true;
                refusal = "different mixed polygon face constants";
                break;
            }
            if (faces[1].constant_count) {
                memcpy(face_constants[1], faces[1].constants, faces[1].constant_count * 4u);
                faces[1].constants = face_constants[1];
            }
            g.fragment = &faces[0];
        }
        /* a draw that the counters leave out has an object before it that counts */
        struct poulsback_frame_fragment count;
        const bool apart = counter && poulsback_fragment_count(fragment, &count);
        /* each face would need an object that counts, before both */
        if (apart && pair) {
            refusal = "a discard with a stencil for each face under an occlusion query";
            declined = true;
            e = -EOPNOTSUPP;
            break;
        }
        /* The operation's charge toward its job
         * (docs/internals/compiler/index.md#splitting-a-frame-into-jobs): vertex code, and per
         * pixel of the draw mask the loops at their price and the code outside them, for each face
         * of a pair. */
        const struct sgx535_loop_draw *loops = poulsback_fragment_loops(fragment);
        const uint32_t loop_k = poulsback_fragment_loop_instructions(fragment),
                       sides = pair ? 2u : 1u;
        const uint64_t pixels = poulsback_context_draw_pixels(c);
        const uint64_t straight =
            pixels * (straight_code(g.fragment->instruction_count, loop_k) +
                      (pair ? straight_code(faces[1].instruction_count, loop_k) : 0u));
        if (c->fold_waits && !c->call_drawn &&
            ((loops && loops->passes > loops->cap) || poulsback_fragment_level_in_flow(fragment))) {
            refusal = "a loop that the budget may cut, or a level made in USE inside flow";
            declined = true;
            e = -EOPNOTSUPP;
            break;
        }
        const uint64_t fragment_loop =
            loops && pixels ? sgx535_loop_charge(loops, pixels * sides) : 0;
        /* The parts of a draw with loops in both programs are whole jobs: each one runs loops of
         * the others again. */
        const bool both = call->loops && loops;
        const bool known = (!call->loops || call->loops->known) && (!loops || loops->known);
        const uint64_t part = !known ? SGX535_LOOP_LEAST
                              : both ? SGX535_LOOP_JOB
                                     : SGX535_LOOP_PART;
        /* single_draw takes smaller slices, down to one primitive; what costs no less in slices, or
         * is a pair, whose primitives go alone already, may take all that the cap lets it. */
        const uint32_t vertex_program = call->prototype->program->instruction_count;
        const uint64_t invocations = (uint64_t)indices->count * (apart ? 2u : sides);
        const uint64_t vertex_straight =
            invocations *
            straight_code(vertex_program, poulsback_vertex_shader_loop_instructions(vs));
        const uint64_t vertex_loop = call->loops ? sgx535_loop_charge(call->loops, invocations) : 0;
        const bool cuts = call->loops && !pair && indices->count > call->loops->few;
        const uint64_t slice = !known ? SGX535_LOOP_JOB : both ? part / 2u : part;
        if (vertex_straight > SGX535_LOOP_VERTEX || (cuts && vertex_loop > slice)) {
            c->vertex_sliced = true;
            e = -E2BIG;
            break;
        }
        const uint64_t vertex_cost = vertex_straight + vertex_loop;
        /* no band makes it less: some of the part is always left to the pixels */
        const uint64_t vertex_share = MIN2(vertex_cost, part / 2u + SGX535_LOOP_VERTEX);
        /* Too much code per pixel for one draw: gpu_banded draws it in bands of the mask. */
        const bool bands = (straight > SGX535_LOOP_BAND ||
                            (fragment_loop && vertex_share + straight + fragment_loop > part)) &&
                           !c->banded && !c->mipmap_pass && !c->cover_copy;
        const uint32_t parts = indices->part_count > 1u ? indices->part_count : 1u;
        /* the run's parts go alone (run_draw), each in bands of its own */
        if ((bands || apart) && parts > 1u) {
            e = -E2BIG;
            break;
        }
        uint64_t at_once = pixels; /* of the draw, or of its highest band */
        unsigned rows = 0;
        if (bands) {
            struct sgx535_rect box;
            poulsback_context_draw_mask(c, &box);
            rows = band_rows(c, straight / pixels, loops ? loops->passes * loops->price * sides : 0,
                             part - vertex_share);
            at_once = MIN2(pixels, (uint64_t)rows * (uint64_t)(box.x1 - box.x0));
        }
        /* A mip-filtered padded volume read is charged once per sub-draw of a run and refused when
         * it and the loops pass one draw's budget; a run answers with a capacity error, so that its
         * parts go alone. */
        const uint64_t volume_part = poulsback_volume_mip_cost(
            textures, poulsback_fragment_samplers(fragment) & ~pattern, at_once,
            g.fragment->instruction_count, pair ? faces[1].instruction_count : 0);
        const uint64_t volume_cost =
            volume_part > UINT64_MAX / parts ? UINT64_MAX : volume_part * parts;
        /* Below SGX535_LOOP_SUMMED the code outside the loops is not summed: the job's sum would
         * need the draws' coverage
         * (docs/internals/compiler/index.md#open-overdraw-inside-one-draw). */
        const uint64_t summed =
            straight >= SGX535_LOOP_SUMMED || poulsback_fragment_unrolled(fragment) ? straight : 0;
        /* A run is charged once, whatever its parts cover: the lists of an open draw, which the
         * shared sequence lets go alone, keep a charge each (run_draw). */
        if (summed && call->open && run_has_list(indices)) {
            e = -E2BIG;
            break;
        }
        if (volume_cost > UINT64_MAX - vertex_cost - fragment_loop - summed) {
            e = -E2BIG;
            break;
        }
        /* The loops' charges are twice their time. What passes a part for want of a smaller one
         * counts as half a job of vertices and a job of pixels: 2 s hold the rest of it. */
        const uint64_t pixel_loop =
            loops && at_once ? sgx535_loop_charge(loops, at_once * sides) : 0;
        const uint64_t beside =
            vertex_straight +
            (MIN2(vertex_loop, SGX535_LOOP_JOB / 2u) + MIN2(pixel_loop, SGX535_LOOP_JOB)) / 2u;
        if (parts > 1u && poulsback_volume_mip_refused(beside, volume_cost)) {
            e = -E2BIG;
            break;
        }
        if (poulsback_volume_mip_refused(beside, volume_cost)) { /* before any band is drawn */
            refusal = "a mip-filtered padded volume draw estimated past one draw's budget";
            declined = true;
            e = -EOPNOTSUPP;
            break;
        }
        if (bands) {
            c->band_rows = rows;
            e = -ERANGE;
            break;
        }
        /* Loops of known rounds make short jobs. Those of pixels in the others count their time in
         * the job's sum, half their price: they are charged for their cap, which few reach. */
        const uint64_t looped = vertex_loop + fragment_loop;
        const uint64_t loop_cost =
            vertex_cost + (known ? fragment_loop : fragment_loop / 2u) + volume_cost + summed;
        if (!attempt && !c->mipmap_pass &&
            poulsback_loop_job_over(c->loop_job, loop_cost,
                                    known && looped ? part : SGX535_LOOP_JOB)) {
            /* Without the exact scratch the split goes through the attachment's own store, which
             * rounds its depth (docs/internals/compiler/index.md#splits-and-depth-precision). */
            e = !c->fb.zsbuf.texture || depth_split_ready(c) ? poulsback_context_split_frame(c)
                                                             : poulsback_context_flush_frame(c);
            /* The next job of a long draw's parts when this one has ended: another program's jobs
             * wait for one of them and not for all that the frame slots hold. Small draws, which
             * only together pass a part, go on: the wait would idle the CPU beside the GPU. */
            if (!e && known && looped > part / 4u)
                e = poulsback_ws_render_idle(c->render);
            if (e)
                break;
            c->capacity[CAPACITY_LOOP]++;
            continue;
        }
        const struct poulsback_frame_shape *shape;
        if (kept)
            shape = &kept->shape;
        else
            e = poulsback_context_draw_shape(
                c, !g.color, g.flat, u_reduced_prim(info->mode) == MESA_PRIM_TRIANGLES, &shape);
        if (!e && indices->high > 0xffffu)
            e = -E2BIG;
        if (!e) {
            e = poulsback_vertex_elements_prepare(
                c, info->index_size ? draw->index_bias : 0, indices->low, indices->high,
                indices->first_vertex, indices->gather, indices->span, indices->provoking,
                mesa_vertices_per_prim(indices->list), indices->flat, &inputs);
            if (e == -EOPNOTSUPP) { /* a fetch beyond its buffer: skipped, not fatal */
                refusal = "a vertex fetch beyond its buffer";
                declined = true;
                break;
            }
        }
        if (!e)
            e = poulsback_context_objects_draw_prepare(c, wants, c->bound[RASTER]->u.raster.scissor,
                                                       load.needed, &objects);
        if (e)
            break;
        g.cover = &objects.cover;
        poulsback_vertex_indices_list(indices, &g);
        g.element_count = inputs.element_count;
        memcpy(g.element, inputs.element, g.element_count * sizeof(*g.element));
        g.texture_bo_count =
            vertex_samplers
                ? poulsback_vertex_texture_bos(vertex_samplers, vertex_textures, g.texture_bo)
                : 0;
        if (indices->direct) {
            struct poulsback_resource_gpu buffer;
            e = poulsback_resource_buffer_peek(indices->resource, &buffer);
            if (e)
                break;
            g.index_handle = buffer.handle;
            g.index_address = buffer.gpu_va + (uint64_t)indices->start * indices->size;
        }
        uint64_t staging = (indices->stream_bytes ? indices->stream_bytes + 3u : 0u) +
                           (uint64_t)(inputs.stream_bytes ? inputs.stream_bytes + 15u : 0u);
        /* a kept draw's constants name the frame's copy that it made */
        const uint32_t memory_bytes = kept ? 0 : poulsback_fragment_memory_bytes(fragment);
        const uint32_t vs_bytes =
            mask_slot ? poulsback_vertex_shader_memory_bytes(vs, c->constant[0].bytes) : 0;
        staging += memory_staging(vs_bytes) + memory_staging(memory_bytes);
        /* counted even when the frame has an area for the stride already */
        struct poulsback_local_area fragment_local;
        poulsback_fragment_local_area(fragment, &fragment_local);
        if (kept) /* the area is the program's last draw's */
            fragment_local.slot = 0, fragment_local.stride = 0;
        staging += local->slot ? local->bytes + 15u : 0u;
        staging += fragment_local.slot ? fragment_local.bytes + 15u : 0u;
        if (staging > POULSBACK_FRAME_VERTEX_BYTES) {
            e = -E2BIG;
            break;
        }
        struct poulsback_frame_sample sample;
        if (c->mipmap_pass || c->cover_copy) {
            const char *why =
                pair ? "a pair draw"
                : pattern
                    ? "a pattern draw"
                    : poulsback_context_utility_sample(c, fragment, &textures[0], counter, &sample);
            if (!why)
                g.sample = &sample;
            else
                POULSBACK_TRACE("utility frame: TA kept, %s\n", why);
        }
        struct poulsback_frame_shape face_shapes[2];
        const struct poulsback_frame_shape *shapes[2] = {shape, shape};
        struct poulsback_frame_prepare foreground[2] = {{.shape = shape, .gpu = &g}, {0}};
        if (pair) {
            mate = g;
            const bool ccw = c->bound[RASTER]->u.raster.front_ccw;
            face_shapes[0] = face_shapes[1] = *shape;
            face_shapes[0].cull = mte_cull(PIPE_FACE_BACK, ccw);
            face_shapes[1].cull = mte_cull(PIPE_FACE_FRONT, ccw);
            shapes[0] = &face_shapes[0];
            shapes[1] = &face_shapes[1];
            mate.fragment = &faces[1];
            foreground[0].shape = shapes[0];
            foreground[1] = (struct poulsback_frame_prepare){.shape = shapes[1], .gpu = &mate};
        } else if (apart) {
            mate = g;
            mate.fragment = &count;
            foreground[1] = foreground[0];
            foreground[0].gpu = &mate;
        }
        /* The TA window bounds a frame's draws; a merged run's entry holds several sub-draws, so
         * they are counted apart. */
        const uint32_t extra = indices->part_count ? indices->part_count - 1u : 0u;
        const bool sub_draws_fit =
            !(c->run_extra + extra) || poulsback_ws_render_draws(c->render) + c->run_extra + extra <
                                           POULSBACK_FRAME_WINDOW_DRAWS;
        /* Both faces, or a draw and what counts for it, must fit before either is appended. */
        e = sub_draws_fit && poulsback_context_texture_capture_room(c, capture) &&
                    poulsback_ws_render_local_fits(c->render, local->stride, fragment_local.stride)
                ? (pair || apart
                       ? poulsback_context_operation_prepare_pair(c, &load, &objects, foreground,
                                                                  (uint32_t)staging,
                                                                  inputs.coalesced ? 1u : 0u)
                       : poulsback_context_operation_prepare(c, &load, &objects, foreground,
                                                             (uint32_t)staging,
                                                             inputs.coalesced ? 1u : 0u))
                : POULSBACK_PREPARE_NO_FIT;
        if (e == POULSBACK_PREPARE_NO_FIT) {
            e = poulsback_context_batch_continue(c, attempt);
            if (!e) {
                poulsback_vertex_elements_release(&inputs);
                continue;
            }
        }
        if (e) {
            /* nothing appended: single_draw or run_draw reclaims or splits after a capacity miss */
            fatal = e < 0 && !poulsback_context_capacity(e);
            break;
        }
        const uint64_t sequence = poulsback_ws_render_frame_sequence(c->render);
        if (mask_slot)
            e = poulsback_vertex_shader_program_memory(c->render, vs, c->constant[0].data,
                                                       c->constant[0].bytes, mask_slot,
                                                       (uint32_t *)g.constants);
        if (!e && local->slot)
            e = poulsback_local_area_take(c->render, POULSBACK_LOCAL_VERTEX, local,
                                          (uint32_t *)g.constants);
        if (!e && fragment_local.slot)
            e = poulsback_fragment_local(fragment, c->render);
        if (!e && !kept)
            e = poulsback_fragment_witness(fragment, c->render);
        /* The capture that chose the forms filled their words: a missing one is a bug. */
        if (!e && vertex_samplers &&
            !poulsback_vertex_shader_textures(vs, vertex_textures, (uint32_t *)g.constants))
            e = POULSBACK_REFUSED(-EINVAL);
        if (!e && memory_bytes)
            e = poulsback_fragment_memory(fragment, c->render, sequence, c->constant[1].data,
                                          c->constant[1].bytes);
        /* The memory and scratch addresses came after the faces' constants were copied. */
        for (uint32_t k = 0; !e && pair && k < faces[0].constant_count; k++) {
            if (face_constants[0][k] == face_constants[1][k])
                face_constants[0][k] = pair_constants[k];
            face_constants[1][k] = pair_constants[k];
        }
        if (!e)
            e = poulsback_vertex_indices_emit(c, indices, sequence, &g);
        if (!e)
            e = poulsback_vertex_elements_emit(c, &inputs, sequence, &g);
        if (!e)
            /* A load draw samples through the capture; without one only a draw that the frame has
             * makes it hold the textures. */
            e = poulsback_context_operation_commit(
                c, load.needed && !load.sampled && !load.no_color_load ? capture : NULL, &load,
                &objects);
        if (!e) {
            if (unlikely(pair)) {
                mate = g;
                mate.fragment = &faces[1];
                const struct poulsback_frame_gpu_draw draws[2] = {g, mate};
                e = poulsback_ws_render_draw_gpu_pair(c->render, shapes, draws);
            } else if (apart) {
                mate = g;
                mate.fragment = &count;
                const struct poulsback_frame_gpu_draw draws[2] = {mate, g};
                e = poulsback_ws_render_draw_gpu_pair(c->render, shapes, draws);
            } else {
                e = poulsback_ws_render_draw_gpu(c->render, shape, &g);
            }
            if (!e) {
                e = poulsback_context_texture_capture_adopt(c, capture);
                /* No query side effect until the draw, or both faces of a pair, are appended. */
                if (!e) {
                    uint8_t committed = poulsback_context_query_counter(c);
                    assert(committed == counter);
                    (void)committed;
                }
            } else if (e == -EOPNOTSUPP) {
                /* The writer left the frame as it was before the draw: the draw is skipped, and
                 * the frame goes on with its clear, load and helper objects
                 * (docs/internals/mesa/draw-state.md#a-draw-the-frame-writer-refuses). */
                refusal = writer_refusal;
                declined = true;
                if (load.covered) {
                    /* The target's colour was not loaded, as this draw was to cover it: the
                     * frame, which has nothing else, is dropped and the next one loads. */
                    c->frame_cleared = false;
                    const int dropped = poulsback_context_flush_frame(c);
                    if (dropped)
                        e = dropped, fatal = true;
                }
                break;
            }
        }
        if (e)
            fatal = true;
        else {
            /* once a call, whatever its bands and slices */
            if (loops && loops->cut && !c->call_drawn)
                poulsback_metrics_loop_truncated(poulsback_fragment_name(fragment));
            if (call->loops && call->loops->cut && !c->call_drawn)
                poulsback_metrics_loop_truncated(poulsback_vertex_shader_name(vs));
            if (store) {
                if (!attempt && !load.needed && !dirty && !counter && !summed && !volume_cost)
                    kept_store(c, call, &g, shape, fragment, textures, unmapped, wants);
            }
            if (kept) {
                poulsback_metrics_kept(true);
                if (kept->generic)
                    poulsback_metrics_fold_generic();
            }
            c->stencil_dirty |= dirty;
            c->loop_job += loop_cost;
            c->run_extra += extra;
            if (!c->t_draws++)
                c->t_frame_begin = trace_clock();
            c->t_vertices += g.count * (pair ? 2u : 1u);
            poulsback_metrics_draws(pair ? 2u : 1u, g.count * (pair ? 2u : 1u));
            if (kept ? kept->fragment.chained : poulsback_fragment_chained(fragment))
                poulsback_metrics_chained(pair ? 2u : 1u);
            const enum poulsback_fragment_fog fog =
                kept ? kept->fragment.fog : poulsback_fragment_fog(fragment);
            if (fog)
                poulsback_metrics_fog(pair ? 2u : 1u, fog == POULSBACK_FRAGMENT_FOG_BYTES);
            if (poulsback_metrics_active())
                for (uint32_t m = poulsback_fragment_samplers(fragment); m; m &= m - 1u) {
                    const struct poulsback_fragment_texture *t = &textures[__builtin_ctz(m)];
                    poulsback_metrics_sampled(sgx535_texture_words_format(&t->words),
                                              t->form.linear != 0, pair ? 2u : 1u,
                                              g.count * (pair ? 2u : 1u));
                }
        }
        break;
    }
done:
    poulsback_vertex_elements_release(&inputs);
    {
        int cleanup = poulsback_context_texture_capture_release(capture);
        if (cleanup) {
            fatal = true;
            if (!e)
                e = cleanup;
        }
    }
    if (fatal && e)
        return refuse(c, e);
    if (declined && !c->error) {
        if (c->fold_waits && !c->call_drawn)
            c->declined |= DECLINED_FOLD;
        return gpu_refused(c, refusal);
    }
    c->call_drawn |= !e;
    return e ? e : 1;
}

/* gpu_operation, or on its -ERANGE one operation per band of the draw mask, at multiples of
 * band_rows. A band without room after one reclaim ends the draw there, skipped by name; the bands
 * before it stay drawn. */
static int gpu_banded(struct poulsback_context *c, const struct gpu_call *call,
                      const struct pipe_draw_start_count_bias *draw,
                      const struct poulsback_index_plan *indices, bool whole)
{
    c->band_partial = false;
    int result = gpu_operation(c, call, draw, indices, whole);
    if (result != -ERANGE || c->error || !c->band_rows)
        return result;
    const int32_t rows = (int32_t)c->band_rows;
    struct sgx535_rect box;
    poulsback_context_draw_mask(c, &box);
    int32_t y = box.y0;
    c->band_pixels = poulsback_context_draw_pixels(c);
    c->banded = true;
    while (y < box.y1) {
        const int32_t next = MIN2((y / rows + 1) * rows, box.y1);
        c->band = (struct sgx535_rect){box.x0, y, box.x1, next};
        result = gpu_operation(c, call, draw, indices, false);
        poulsback_ws_render_retried(c->render);
        if (result < 0 && !c->error && poulsback_context_capacity(result) &&
            !poulsback_context_reclaim(c)) {
            result = gpu_operation(c, call, draw, indices, false);
            poulsback_ws_render_retried(c->render);
        }
        if (result != 1)
            break;
        y = next;
    }
    c->banded = false;
    c->band_rows = 0;
    c->band_partial = result != 1 && y > box.y0;
    if (result == -ERANGE && !c->error)
        return gpu_refused(c, "a band past its budget");
    if (result < 0 && poulsback_context_capacity(result) && !c->error && y > box.y0)
        return gpu_refused(c, "a banded draw's band without room");
    return result;
}

/* Whether the call goes on after a sub-draw's RESULT. An open draw's sub-draws are several GL
 * calls': a refused one is skipped and counted alone. A call drawn directly ends at its first
 * refused sub-draw, whose outcome draw_end takes (a mipmap pass reads it). */
static bool sub_draw_passed(struct poulsback_context *c, const struct gpu_call *call, int result)
{
    if (result == 1 || !call->open)
        return result == 1;
    poulsback_context_outcome(c, result, POULSBACK_METRICS_DRAW);
    c->refusal = NULL;
    return !c->error;
}

/* One sub-draw from its prepare's RESULT, sliced, reclaimed for and split as capacity needs;
 * releases INDICES. OWN: they are DRAW's, not a later part's of a run from DRAW. 1 drew it; after
 * another result the slices before it stay drawn. */
static int single_draw(struct poulsback_context *c, const struct gpu_call *call,
                       const struct pipe_draw_start_count_bias *draw,
                       struct poulsback_index_plan *indices, int result, bool own)
{
    const struct pipe_draw_info *info = call->info;
    bool reclaimed = false;
    if (result == -EOPNOTSUPP)
        result = gpu_refused(c, "indices the GPU path does not take");
    /* A pair is drawn a primitive at a time and never split. */
    if (result == -E2BIG) {
        int split = call->pair ? poulsback_vertex_indices_per_primitive(indices, info)
                               : poulsback_vertex_indices_split(indices, info);
        if (!split) {
            c->capacity[CAPACITY_SPLIT]++;
            result = 0;
        }
    }
    if (!result && call->pair && !indices->limit)
        result = poulsback_vertex_indices_per_primitive(indices, info);
    if (!result) {
        /* The slices borrow INDICES' canonical list. */
        uint32_t offset = 0;
        for (;;) {
            struct poulsback_index_plan slice;
            result = poulsback_vertex_indices_slice(indices, offset, &slice);
            if (result == -EOPNOTSUPP)
                result = gpu_refused(c, "indices the GPU path does not take");
            if (result)
                break;
            const bool whole = own && !offset && slice.count == indices->count;
            c->vertex_sliced = false;
            result = gpu_banded(c, call, draw, &slice, whole);
            poulsback_ws_render_retried(c->render); /* a retry's BO waits end with it */
            /* vertex code past its budget: smaller slices, no gather or reclaim */
            if (result == -E2BIG && c->vertex_sliced && !c->error) {
                c->vertex_sliced = false;
                const int split =
                    call->pair ? -E2BIG : poulsback_vertex_indices_split(indices, info);
                if (!split) {
                    c->capacity[CAPACITY_SPLIT]++;
                    continue;
                }
                /* one primitive past it, or a capacity error of the split (a skip) */
                result = split == -E2BIG
                             ? gpu_refused(c, "a primitive's vertex code past one draw's budget")
                             : split;
                break;
            }
            /* Rows wider than a frame's vertex bytes down to one primitive (a loop's closing line,
             * a fan's hub and far rim) are gathered instead. */
            if (result == -E2BIG && !c->error && indices->canonical && !slice.gather) {
                poulsback_vertex_indices_gather(&slice);
                result = gpu_banded(c, call, draw, &slice, whole);
                poulsback_ws_render_retried(c->render);
            }
            /* A capacity miss appended nothing: one reclaim, then half the slice, down to one
             * primitive. A drawn slice is 1 here, never POULSBACK_PREPARE_NO_FIT. */
            if (result < 0 && !c->error && poulsback_context_capacity(result)) {
                if (!reclaimed) {
                    reclaimed = true;
                    if (!poulsback_context_reclaim(c))
                        continue;
                }
                if (!call->pair && !poulsback_vertex_indices_split(indices, info)) {
                    c->capacity[CAPACITY_SPLIT]++;
                    continue;
                }
            }
            if (result != 1)
                break;
            offset += slice.count;
        }
    }
    poulsback_vertex_indices_release(indices);
    return result;
}

/* The joined sub-draws RUN from DRAW as one GPU operation; an empty run is drawn (1). A refusal
 * refuses the whole run of one call. After a capacity miss that one reclaim does not cure, and for
 * an open draw's refused run, the parts are drawn one by one; an open draw's run with unindexed
 * lists first as those lists and the runs between them. OWN: as single_draw's. */
static int run_draw(struct poulsback_context *c, const struct gpu_call *call,
                    const struct pipe_draw_start_count_bias *draw, struct poulsback_index_plan *run,
                    bool own)
{
    if (run->part_count < 2u)
        return run->part_count ? single_draw(c, call, draw, &run->parts[0], 0, own) : 1;
    int result;
    for (bool reclaimed = false;; reclaimed = true) {
        result = gpu_banded(c, call, draw, run, own);
        poulsback_ws_render_retried(c->render);
        if (result >= 0 || c->error || !poulsback_context_capacity(result) || result == -E2BIG ||
            reclaimed || poulsback_context_reclaim(c))
            break;
    }
    /* a run partly drawn in bands keeps them: its parts are not drawn again */
    if (result >= 0 || c->error || c->declined || c->band_partial ||
        !(poulsback_context_capacity(result) ||
          ((call->open || run->apart) && result == -EOPNOTSUPP)))
        return result;
    c->refusal = NULL;
    const bool lists = run_has_list(run);
    for (uint32_t k = 0, parts; k < run->part_count; k += parts) {
        struct poulsback_index_plan between = {.parts = &run->parts[k]};
        while (lists && k + between.part_count < run->part_count &&
               !between.parts[between.part_count].sequence &&
               poulsback_vertex_indices_join(&between, &between.parts[between.part_count]))
            ;
        parts = MAX2(between.part_count, 1u);
        result = parts > 1u ? run_draw(c, call, draw, &between, own && !k)
                            : single_draw(c, call, draw, &run->parts[k], 0, own && !k);
        /* nothing is drawn yet: the call is drawn again (call_redrawn), no part of it skipped */
        if (c->declined && !c->call_drawn)
            return result;
        if (!sub_draw_passed(c, call, result))
            return result;
    }
    return 1;
}

/* Vertices one call's box verdict reads per unit at most (a CPU route,
 * docs/internals/mesa/index.md#cpu-routes). */
#define BOX_VERTICES 8192u

/* Within 1/512 texel of the texel centres, where REPEAT's and CLAMP_TO_EDGE's taps differ by at
 * most that weight. */
static bool centres_inside(float low, float high, uint32_t size)
{
    const double e = 1.0 / 512.0;
    return (double)low * size >= 0.5 - e && (double)high * size <= size - 0.5 + e;
}

/* The units sampled at a coordinate the vertex program gives: not the stipple pattern's nor a
 * sprite's. */
static uint32_t coordinate_units(struct poulsback_context *c, enum mesa_prim mode,
                                 const struct poulsback_fragment *fragment)
{
    const uint32_t pattern = stippled(c, mode) ? 1u << c->bound[FS]->u.fs.stipple_unit : 0;
    return poulsback_fragment_samplers(fragment) & ~pattern & ~(sprite_mask(c, mode) & 0xffu);
}

/* Vertices and, for each, indices that a draw's container read is worth. */
#define PERIOD_VERTICES 256u
#define PERIOD_INDICES (6u * PERIOD_VERTICES)
/* The texels from zero that a coordinate read without USE may reach
 * (docs/internals/mesa/resources.md#npot-chain-within-one-period). */
#define PERIOD_TEXELS 256.0

/* A unit's coordinate as the vertex program gives it: s and t times SCALE plus WORD, F32. */
struct unit_map {
    uint32_t word[2], scale[2];
};
static void map_axis(struct unit_map *m, unsigned axis, float scale, float word)
{
    memcpy(&m->scale[axis], &scale, 4);
    memcpy(&m->word[axis], &word, 4);
}
/* Whether the call has at most PERIOD_INDICES, so that a scan for their range stays short. */
static bool few_indices(const struct pipe_draw_start_count_bias *draws, unsigned n)
{
    uint64_t indices = 0;
    for (unsigned i = 0; i < n && indices <= PERIOD_INDICES; i++)
        indices += draws[i].count;
    return indices <= PERIOD_INDICES;
}

/* The map of a container T (poulsback_context_container_kept), whose axes the sampler wraps as WRAP
 * has it, for coordinates from LOW to HIGH less whole periods; false where an axis that USE repeats
 * reaches past one period, or any axis farther from zero than the unit reads exactly enough. An
 * interpolated coordinate's rounding past either end of the one period reads the texel at that end:
 * the words clamp below, the container repeats its last texel above. */
static bool period_map(const struct poulsback_fragment_texture *t, const unsigned wrap[2],
                       const float low[2], const float high[2], struct unit_map *m)
{
    const uint32_t size[2] = {t->width, t->height};
    for (unsigned k = 0; k < 2u; k++) {
        const double n = size[k], p = t->stored_size[k], scale = n / p;
        double periods = 0.0, bias = 0.0;
        if (t->form.wrap[k] == SGX535_FS_WRAP_REPEAT) {
            periods = floor((double)low[k]);
            if (!((double)high[k] <= periods + 1.0))
                return false;
            bias = 1.0 / 128.0; /* as SGX535_FS_CONSTANT_APRON has it */
        } else if (wrap[k] == PIPE_TEX_WRAP_REPEAT) {
            /* the unit wraps: any whole number, the one that brings the middle nearest to zero */
            periods = floor(((double)low[k] + (double)high[k]) * 0.5);
        }
        /* past these periods the F32 sum's error nears the bias */
        if (!(fabs(periods) * p <= 8192.0) ||
            !(fabs((double)low[k] - periods) * n <= PERIOD_TEXELS) ||
            !(fabs((double)high[k] - periods) * n <= PERIOD_TEXELS))
            return false;
        map_axis(m, k, (float)scale, (float)(bias / p - periods * scale));
    }
    return true;
}

/* The ones of UNITS (coordinate_units) that the call's DRAWS read without USE, their coordinates'
 * maps into BIAS, the vertices read into *SCANNED: those inside their texel-centre box
 * (docs/internals/mesa/resources.md#npot-repeat-inside-the-box), and into *PERIOD the containers
 * within one period (docs/internals/mesa/resources.md#npot-chain-within-one-period). Filled
 * triangles and points only: the end fragments of a line, or of a polygon in LINE or POINT mode,
 * lie up to half a pixel past its vertices (GL 2.1 3.4.1). */
static uint32_t box_units(struct poulsback_context *c, const struct pipe_draw_info *info,
                          const uint8_t *modes, const struct pipe_draw_start_count_bias *draws,
                          unsigned n, const struct poulsback_fragment *fragment, uint32_t units,
                          const struct sgx535_vertex_tc *tc, uint32_t tc_count,
                          struct poulsback_vertex_bias *bias, uint32_t *period, uint32_t *scanned)
{
    uint32_t ok = 0, contained = 0, readers[SGX535_FS_MAX_SAMPLERS] = {0};
    uint32_t read[SGX535_FS_MAX_SAMPLERS] = {0};
    struct unit_map map[SGX535_FS_MAX_SAMPLERS];
    uint8_t slot[SGX535_FS_MAX_SAMPLERS];
    const struct pipe_rasterizer_state *rs = &c->bound[RASTER]->u.raster;
    const enum mesa_prim prim = u_reduced_prim(info->mode);
    memset(bias, 0, sizeof(*bias));
    *period = *scanned = 0;
    if (prim != MESA_PRIM_POINTS &&
        (prim != MESA_PRIM_TRIANGLES || rs->fill_front != PIPE_POLYGON_MODE_FILL ||
         rs->fill_back != PIPE_POLYGON_MODE_FILL))
        return 0;
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++) {
        struct poulsback_sampler_binding b;
        const struct poulsback_fragment_texture *container = NULL;
        uint32_t size[2] = {0};
        if (!(units >> u & 1u) ||
            poulsback_sampler_binding_peek(c->samplers, MESA_SHADER_FRAGMENT, u, &b) ||
            (!poulsback_context_box_texture(&b, &size[0], &size[1]) &&
             (c->period_off || !(container = poulsback_context_container_kept(c, &b)))))
            continue;
        const int location = poulsback_fragment_unit_varying(fragment, u, &readers[u]);
        const int input = location < 0 ? -1
                                       : poulsback_vertex_shader_tc_input(c->bound[VS]->u.vs.gpu,
                                                                          (uint16_t)location);
        uint32_t t = 0;
        while (input >= 0 && t < tc_count && tc[t].location != location)
            t++;
        if (input < 0 || t == tc_count) {
            poulsback_metrics_box(POULSBACK_METRICS_BOX_PROGRAM, 1, 0);
            continue;
        }
        float low[2] = {0}, high[2] = {0};
        int e = 0;
        if (container && info->index_size && !few_indices(draws, n))
            e = -E2BIG;
        else
            e = poulsback_vertex_input_bounds(c, info, draws, n, (unsigned)input,
                                              container ? PERIOD_VERTICES : BOX_VERTICES, low, high,
                                              &read[u]);
        bool inside = !e;
        if (inside && container) {
            inside = period_map(container, (unsigned[]){b.sampler.wrap_s, b.sampler.wrap_t}, low,
                                high, &map[u]);
            /* GL reads a primitive that lies on the period's upper end from its lower */
            for (unsigned k = 0; k < 2u && inside; k++)
                if (container->form.wrap[k] == SGX535_FS_WRAP_REPEAT && low[k] < high[k] &&
                    high[k] == floorf(high[k]))
                    inside = !poulsback_vertex_input_level(c, info, modes, draws, n,
                                                           (unsigned)input, k, high[k]);
        } else if (inside) {
            inside = centres_inside(low[0], high[0], size[0]) &&
                     centres_inside(low[1], high[1], size[1]);
            for (unsigned k = 0; k < 2u; k++)
                map_axis(&map[u], k, 1.0f, 1.0f / (128.0f * (float)size[k]));
        }
        if (!inside) {
            poulsback_metrics_box(e == -E2BIG ? POULSBACK_METRICS_BOX_CAP
                                  : e         ? POULSBACK_METRICS_BOX_DATA
                                              : POULSBACK_METRICS_BOX_OUTSIDE,
                                  1, read[u]);
            continue;
        }
        slot[u] = (uint8_t)t;
        ok |= 1u << u;
        contained |= (container ? 1u : 0u) << u;
    }
    if (!ok)
        return 0;
    /* Units that share a varying share its map: all of them qualify with one, or none. */
    uint32_t taken = 0;
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++) {
        bool same = ok >> u & 1u && !(readers[u] & ~ok);
        for (uint32_t v = 0; same && v < SGX535_FS_MAX_SAMPLERS; v++)
            same = !(readers[u] >> v & 1u) || !memcmp(&map[v], &map[u], sizeof(map[u]));
        if (!same) {
            if (ok >> u & 1u)
                poulsback_metrics_box(POULSBACK_METRICS_BOX_PROGRAM, 1, read[u]);
            continue;
        }
        *scanned += read[u];
        memcpy(bias->word[slot[u]], map[u].word, sizeof(map[u].word));
        if (contained >> u & 1u) {
            memcpy(bias->scale[slot[u]], map[u].scale, sizeof(map[u].scale));
            bias->scaled |= 1u << slot[u];
        }
        taken |= 1u << u;
    }
    *period = taken & contained;
    return taken & ~contained;
}

/* The bias of an axis of SIZE texels in normalized coordinates
 * (docs/internals/mesa/resources.md#linear-coordinate-bias): 1/128 texel on a POT stride image;
 * sgx535_fs_npot_bias_steps / 1024 texel on an NPOT axis of an NPOT texture, 0 on its POT axis. */
static float bias_word(uint32_t size, bool npot_texture)
{
    if (!npot_texture)
        return 1.0f / (128.0f * (float)size);
    return size & (size - 1u) ? (float)sgx535_fs_npot_bias_steps(size) / (1024.0f * (float)size)
                              : 0.0f;
}

/* Whether unit U's texture takes the linear coordinate bias. *NPOT false: a POT one-level stride
 * image, true: an NPOT texture. */
static bool bias_unit(struct poulsback_context *c, uint32_t u, uint32_t size[2], bool *npot)
{
    struct poulsback_sampler_binding b;
    if (poulsback_sampler_binding_peek(c->samplers, MESA_SHADER_FRAGMENT, u, &b))
        return false;
    *npot = !poulsback_context_stride_bias_texture(&b, &size[0], &size[1]) ||
            (size[0] & (size[0] - 1u)) || (size[1] & (size[1] - 1u));
    return !*npot || poulsback_context_bias_texture(&b, &size[0], &size[1]);
}

/* The TC slots that take the linear coordinate bias
 * (docs/internals/mesa/resources.md#linear-coordinate-bias), their words into BIAS; slots box_units
 * biased stay as they are. *LINEAR_UNITS: the units that qualify, *BIASED_UNITS: those whose reads
 * a biased slot covers, *DIRECT_UNITS: the NPOT ones among them. An NPOT unit is biased in all its
 * reads or in none: one read left without keeps the USE map, which would add the bias again. */
static uint32_t bias_slots(struct poulsback_context *c, const struct poulsback_fragment *fragment,
                           uint32_t units, const struct sgx535_vertex_tc *tc, uint32_t tc_count,
                           struct poulsback_vertex_bias *bias, uint32_t *linear_units,
                           uint32_t *biased_units, uint32_t *direct_units)
{
    uint32_t linear = 0, npot = 0, size[SGX535_FS_MAX_SAMPLERS][2],
             unit_slots[SGX535_FS_MAX_SAMPLERS] = {0};
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++) {
        bool mapped;
        if (!(units >> u & 1u) || !bias_unit(c, u, size[u], &mapped))
            continue;
        if (!mapped)
            linear |= 1u << u;
        else if (poulsback_fragment_unit_slots(fragment, u, &unit_slots[u]) && unit_slots[u])
            linear |= 1u << u, npot |= 1u << u;
    }
    const uint32_t taken = linear;
    *direct_units = 0;
    *linear_units = taken;
    if (!linear)
        return 0;
    struct poulsback_vertex_bias out;
    uint32_t slots, covered;
    /* Dropping a unit can open another's slot: chosen again, at most once per unit. */
    for (;;) {
        out = *bias;
        slots = covered = 0;
        for (uint32_t t = 0; linear && t < tc_count; t++) {
            uint32_t readers, pairs;
            /* a guest's dword (sgx535_fs_guest) belongs to another varying */
            if (bias->word[t][0] || bias->word[t][1] || tc[t].location == VARYING_SLOT_PNTC ||
                tc[t].guest_component ||
                !poulsback_fragment_varying_readers(fragment, t, &readers, &pairs) || !readers ||
                (readers & ~linear) || !pairs)
                continue;
            const uint32_t first = (uint32_t)__builtin_ctz(readers);
            bool same = true;
            for (uint32_t u = first + 1u; same && u < SGX535_FS_MAX_SAMPLERS; u++)
                same = !(readers >> u & 1u) ||
                       (size[u][0] == size[first][0] && size[u][1] == size[first][1]);
            if (!same)
                continue;
            const bool mapped = npot >> first & 1u;
            const float x = bias_word(size[first][0], mapped),
                        y = bias_word(size[first][1], mapped);
            for (uint32_t pair = 0; pair < 2u; pair++)
                if (pairs >> pair & 1u) {
                    memcpy(&out.word[t][2u * pair], &x, 4);
                    memcpy(&out.word[t][2u * pair + 1u], &y, 4);
                }
            slots |= 1u << t;
            covered |= readers;
        }
        uint32_t open = 0;
        for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
            if (npot >> u & 1u && unit_slots[u] & ~slots)
                open |= 1u << u;
        if (!open)
            break;
        linear &= ~open, npot &= ~open;
    }
    *bias = out;
    *biased_units |= covered;
    *direct_units = npot;
    return slots;
}

/* Chooses the variant that gives units a coordinate slot of their own
 * (docs/internals/mesa/resources.md#coordinates-of-their-own) into twin_current. A grouping the
 * backend refuses keeps the program. */
static void twin_prepare(struct poulsback_context *c, enum mesa_prim mode)
{
    struct state *fs = c->bound[FS];
    struct poulsback_fragment *f = fs->u.fs.backend;
    if (!f || draw_fragment(c, mode) != f)
        return;
    const uint32_t units = coordinate_units(c, mode, f) & poulsback_fragment_twin_candidates(f);
    if (!units)
        return;
    struct poulsback_fragment_coordinate at[SGX535_FS_MAX_SAMPLERS];
    uint32_t size[SGX535_FS_MAX_SAMPLERS][2], linear = 0;
    uint8_t group[SGX535_FS_MAX_SAMPLERS] = {0}, groups = 0;
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++) {
        bool npot;
        if (units >> u & 1u && bias_unit(c, u, size[u], &npot) &&
            poulsback_fragment_unit_coordinate(f, u, &at[u]) &&
            (at[u].scale[0] == UINT16_MAX ||
             MAX2(at[u].scale[0], at[u].scale[1]) < c->constant[1].bytes / 4u))
            linear |= 1u << u;
    }
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++) {
        uint32_t readers, pairs;
        if (!(linear >> u & 1u))
            continue;
        if (at[u].scale[0] == UINT16_MAX) {
            if (!poulsback_fragment_varying_readers(f, at[u].slot, &readers, &pairs) ||
                pairs != 1u || (readers & ~linear))
                continue;
            const uint32_t first = (uint32_t)__builtin_ctz(readers);
            if (size[u][0] == size[first][0] && size[u][1] == size[first][1])
                continue;
        }
        uint32_t w = 0;
        while (w < u && !(group[w] && !memcmp(&at[w], &at[u], sizeof(at[u])) &&
                          size[w][0] == size[u][0] && size[w][1] == size[u][1]))
            w++;
        group[u] = w < u ? group[w] : ++groups;
    }
    if (!groups)
        return;
    unsigned k = 0;
    while (k < 2u &&
           !(fs->u.fs.twin[k].used && !memcmp(fs->u.fs.twin[k].group, group, sizeof(group))))
        k++;
    if (k == 2u) {
        /* a value that waits may need the frame's compile (call_redrawn) */
        if (c->fold_waits || !fold_admit(c, fs))
            return;
        k = fs->u.fs.twin_next;
        fs->u.fs.twin_next = (uint8_t)(k ^ 1u);
        poulsback_fragment_destroy(fs->u.fs.twin[k].fragment);
        memcpy(fs->u.fs.twin[k].group, group, sizeof(group));
        fs->u.fs.twin[k].used = true;
        fs->u.fs.twin[k].refused_vs = NULL;
        fs->u.fs.twin[k].fragment = poulsback_fragment_create_twins(f, group);
        if (!fs->u.fs.twin[k].fragment)
            POULSBACK_TRACE("fs: no coordinates of their own, the program draws\n");
    }
    if (fs->u.fs.twin[k].refused_vs != c->bound[VS]->u.vs.gpu)
        fs->u.fs.twin_current = fs->u.fs.twin[k].fragment;
}
/* The program that a draw's, made for it alone, stands for; else its own. */
static const struct poulsback_vertex_shader *program_origin(const struct state *vs)
{
    return vs->u.vs.origin ? vs->u.vs.origin : vs->u.vs.gpu;
}
/* Drops the draw's twin variant. VERTEX: its coordinates do not link with the bound vertex program,
 * refused for that program alone, and one that a draw made for itself says nothing of the program
 * it stands for; otherwise the fragment backend refused the grouping. */
static void twin_refuse(struct poulsback_context *c, bool vertex)
{
    struct state *fs = c->bound[FS];
    for (unsigned k = 0; k < 2u; k++) {
        if (!fs->u.fs.twin[k].fragment || fs->u.fs.twin[k].fragment != fs->u.fs.twin_current)
            continue;
        if (vertex) {
            if (!c->bound[VS]->u.vs.origin)
                fs->u.fs.twin[k].refused_vs = c->bound[VS]->u.vs.gpu;
            continue;
        }
        poulsback_fragment_destroy(fs->u.fs.twin[k].fragment);
        fs->u.fs.twin[k].fragment = NULL;
    }
    fs->u.fs.twin_current = NULL;
    POULSBACK_TRACE("fs: coordinates of their own refused (%s), the program draws\n",
                    vertex ? "vertex link" : "fragment backend");
}
/* Whether the backend refused the call's fragment program before an operation of the call drew: the
 * caller then draws the call again, with USE's reads of the containers or, where none was read
 * without, with the bound program for its twin or uniform-value variant, with a variant for the
 * program whose new value waits (that program's loops may also be too long), or with more room for
 * constants, the program first and then the variant, or as a pair for each primitive, whose halves
 * have a stencil reference each. Once something is drawn, a slice, a band or a part of a run too,
 * the refusal is the call's. */
static ATTRIBUTE_NOINLINE bool declined_redrawn(struct poulsback_context *c, enum mesa_prim mode)
{
    const uint8_t declined = c->declined;
    c->declined = 0;
    if (c->call_drawn)
        return false;
    if (declined & DECLINED_FACES) {
        c->refusal = NULL;
        return c->faces_apart = true;
    }
    /* beside a value that waits DECLINED_FOLD is set too: its variant may need no more room */
    const bool room = declined == DECLINED_ROOM;
    const bool made = !room || room_make(c, mode);
    if (!made && (room_left(c, draw_fragment(c, mode)) || !c->fold_short))
        return false;
    /* no form of the program draws: at last the variant with more room */
    const bool fold_room = !made || declined == DECLINED_FOLD_ROOM;
    if (fold_room && !fold_room_make(c))
        return false;
    c->refusal = NULL;
    if (declined & DECLINED_PERIOD)
        c->period_off = true;
    else if (declined & DECLINED_TWIN)
        twin_refuse(c, false);
    else if (room || fold_room)
        POULSBACK_TRACE("fs: the %s again with more room for constants\n",
                        fold_room ? "variant" : "program");
    else if (c->fold_waits)
        fold_choose(c, true);
    else {
        /* state_draw drops the variant once the program has drawn */
        c->bound[FS]->u.fs.fold_current = NULL;
        poulsback_metrics_fold_generic();
    }
    return true;
}
static bool call_redrawn(struct poulsback_context *c, enum mesa_prim mode)
{
    return c->declined && declined_redrawn(c, mode);
}
/* Takes the containers of PERIOD for every operation of the call: another unit's capture of the
 * same texture may replace its copy between two of them. False: one is no container any more, or
 * its capture failed; the draw then makes its program without. */
static bool period_hold(struct poulsback_context *c, uint32_t period)
{
    const char *refusal;
    bool held = !poulsback_context_texture_capture_release(&c->period.capture) &&
                !poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, period, 0, c->period.t,
                                                    &refusal, &c->period.capture);
    for (uint32_t u = 0; held && u < SGX535_FS_MAX_SAMPLERS; u++)
        held = !(period >> u & 1u) || poulsback_context_container_direct(&c->period.t[u]);
    return held;
}
/* False when a scale's dword is past the draw's constants. */
static bool twin_scale(const struct poulsback_context *c, const struct poulsback_fragment *fragment,
                       uint32_t tc_count, struct poulsback_vertex_bias *bias)
{
    bias->scaled = 0;
    for (uint32_t t = 0; t < tc_count; t++) {
        uint16_t dword[2];
        if (!poulsback_fragment_slot_scale(fragment, t, dword))
            continue;
        for (unsigned k = 0; k < 2u; k++) {
            if (!c->constant[1].data || dword[k] >= c->constant[1].bytes / 4u)
                return false;
            memcpy(&bias->scale[t][k], (const uint8_t *)c->constant[1].data + 4u * dword[k], 4);
        }
        bias->scaled |= 1u << t;
    }
    return true;
}

/* Whether sub-draws, no pair's, merge into runs of one index list. An edge list cannot. A
 * looping or unrolled fragment program does not: an operation charges its job the loops of one
 * whole target, which a run would charge once for all its sub-draws. */
static bool runs_merge(const struct pipe_rasterizer_state *rs, enum mesa_prim mode,
                       const struct poulsback_fragment *fragment)
{
    return !poulsback_fragment_loops_at_all(fragment) && !poulsback_fragment_unrolled(fragment) &&
           (u_reduced_prim(mode) != MESA_PRIM_TRIANGLES || poulsback_polygon_fill_only(rs));
}

/* Where a draw of points links its size from. Without point_size_per_vertex the state's size is the
 * draw's: st stores it into the program unless it is 1, and then the program's own store must not be
 * used. create_rasterizer has made a smooth point's size one larger and a size from the program the
 * greatest. */
static uint16_t point_size_location(const struct pipe_rasterizer_state *rs)
{
    if (rs->point_size == 1.0f)
        return SGX535_VERTEX_POINT_SIZE | SGX535_VERTEX_UNWRITTEN;
    if (likely(!rs->point_smooth))
        return SGX535_VERTEX_POINT_SIZE;
    return (uint16_t)(SGX535_VERTEX_POINT_SIZE | SGX535_VERTEX_LARGER |
                      (rs->point_size == 2.0f ? SGX535_VERTEX_UNWRITTEN : 0));
}
/* The sub-draws of CALL. CALL_AGAIN: nothing is drawn, and the call has to be resolved again
 * (call_redrawn). */
#define CALL_AGAIN 2
static int call_draws(struct poulsback_context *c, const struct gpu_call *call,
                      const struct poulsback_open_draw *open, unsigned n, bool merge,
                      uint32_t flat_inputs)
{
    const struct pipe_draw_info *info = call->info;
    const struct pipe_draw_start_count_bias *draws = call->draws;
    struct poulsback_index_plan parts[POULSBACK_MERGE_PARTS];
    const bool spread = merge && poulsback_vertex_rows_in_place(c);
    struct poulsback_index_plan run = {.parts = parts, .spread = spread};
    struct pipe_draw_info part = *info;
    /* an application's glDrawRangeElements range, which Mesa passes on as valid, may be wrong */
    part.index_bounds_valid = open && open->indexed;
    unsigned first = 0; /* its index_bias is the run's */
    for (unsigned i = 0; i < n; ++i) {
        struct poulsback_index_plan indices = {0};
        if (!draws[i].count)
            continue;
        if (open)
            part.mode = open->mode[open->first + i];
        if (part.index_bounds_valid)
            part.min_index = open->bounds[open->first + i].low,
            part.max_index = open->bounds[open->first + i].high;
        int result = poulsback_vertex_indices_prepare(c, &part, &draws[i], &indices);
        if (result == 1) /* no complete primitive */
            continue;
        if (flat_inputs && (!result || result == -E2BIG)) {
            const int flat =
                poulsback_vertex_indices_flat(c, &part, &draws[i], &indices, flat_inputs);
            result = flat ? flat : result;
        }
        /* An open draw's long sub-draw that the shared index sequence takes goes alone: a run would
         * copy its indices into the stream. */
        const bool joins = merge && !result &&
                           !(open && indices.sequence && indices.count > POULSBACK_OPEN_SEQUENCE);
        if (joins &&
            (!info->index_size || !run.part_count ||
             draws[i].index_bias == draws[first].index_bias) &&
            poulsback_vertex_indices_join(&run, &indices)) {
            first = run.part_count == 1u ? i : first;
            continue;
        }
        const int drawn = run_draw(c, call, &draws[first], &run, true);
        if (run.part_count)
            run = (struct poulsback_index_plan){.parts = parts, .spread = spread};
        if (call_redrawn(c, info->mode)) {
            poulsback_vertex_indices_release(&indices);
            return CALL_AGAIN;
        }
        if (!sub_draw_passed(c, call, drawn)) {
            poulsback_vertex_indices_release(&indices);
            return drawn;
        }
        if (joins && poulsback_vertex_indices_join(&run, &indices)) {
            first = i;
            continue;
        }
        result = single_draw(c, call, &draws[i], &indices, result, true);
        if (call_redrawn(c, info->mode))
            return CALL_AGAIN;
        if (!sub_draw_passed(c, call, result))
            return result;
    }
    const int drawn = run_draw(c, call, &draws[first], &run, true);
    if (call_redrawn(c, info->mode))
        return CALL_AGAIN;
    return sub_draw_passed(c, call, drawn) ? 1 : drawn;
}
/* The call's draws on the GPU. OPEN (NULL for a call drawn at once): the open draw that DRAWS are,
 * with each sub-draw's mode, of INFO's primitive class, and index bounds. 1 drew them all, or
 * culled them whole; negative: the part drawn stays and the rest is not drawn. An open draw's
 * refused sub-draws are skipped and counted alone (sub_draw_passed). */
static int gpu_draw(struct poulsback_context *c, const struct pipe_draw_info *info,
                    const struct poulsback_open_draw *open,
                    const struct pipe_draw_start_count_bias *draws, unsigned n, bool depth_copy)
{
    const struct state *vs = c->bound[VS], *fs = c->bound[FS], *ve = c->bound[ELEMENTS];
    const struct pipe_rasterizer_state *rs = &c->bound[RASTER]->u.raster;
    const bool pair = polygon_pair(c, info->mode);
    if (!vs->u.vs.gpu)
        return gpu_refused(c, vs->u.vs.refusal[0] ? vs->u.vs.refusal
                                                  : "no vertex program for the GPU");
    if (rs->cull_face == PIPE_FACE_FRONT_AND_BACK &&
        u_reduced_prim(info->mode) == MESA_PRIM_TRIANGLES)
        return 1;
    unproj_prepare(c, info->mode);
    unguarded_prepare(c, info->mode);
    struct poulsback_fragment *fragment = draw_fragment(c, info->mode);
    if (!fragment) /* refused at its creation, and no variant for the uniforms' values */
        return gpu_refused(c, fs->u.fs.refusal);
    const bool solid = !poulsback_fragment_reads_color(fragment);
    const bool color_flat = rs->flatshade;
    /* GL 2.1 section 2.14.8: flat shading precedes clipping. The MTE makes a clipped vertex's
     * colours from its corners', so every corner takes the provoking vertex's colour inputs
     * (poulsback_vertex_indices_flat). */
    const uint32_t flat_inputs =
        !solid && color_flat && !c->uncut ? poulsback_vertex_shader_flat_inputs(vs->u.vs.gpu) : 0;
    if (ve->u.ve.count > SGX535_VERTEX_INPUTS ||
        ve->u.ve.count < poulsback_vertex_shader_inputs(vs->u.vs.gpu))
        return gpu_refused(c, "element count");
    /* A slot without an element, and the dummy element of a draw with none, is a vec4. */
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    for (uint32_t i = 0; i < ve->u.ve.count; ++i) {
        const struct pipe_vertex_element *a = &ve->u.ve.element[i];
        components[i] = ve->u.ve.components[i];
        if (!components[i] || a->vertex_buffer_index >= c->vb_count)
            return gpu_refused(c, "element format");
    }
    struct sgx535_vertex_tc tc[SGX535_VERTEX_LINK_TCS];
    uint32_t tc_count = poulsback_fragment_tcs(fragment, tc);
    for (uint32_t t = 0; t < tc_count; ++t)
        tc[t].unclamped = !rs->clamp_vertex_color;
    /* st lowers user clip planes to CLIP_DIST outputs (caps.clip_planes is 0). */
    const uint8_t clip_planes = rs->clip_plane_enable;
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
    const uint32_t vertex_samplers = poulsback_vertex_shader_samplers(vs->u.vs.gpu);
    if (vertex_samplers) {
        const char *why = "a vertex texture";
        int result = vertex_forms(c, vertex_samplers, forms, &why);
        if (result)
            return result == -EOPNOTSUPP ? gpu_refused(c, why) : result;
    }
    uint32_t tcs = tc_count;
    if (unlikely(info->mode == MESA_PRIM_POINTS))
        tc[tcs++] = (struct sgx535_vertex_tc){point_size_location(rs), 1, 0};
    /* Every program the draw may take scales its own coordinates; a twin variant that does not link
     * gives way to the program before anything is counted. */
    struct poulsback_vertex_bias bias, box_bias, scale;
    scale.scaled = 0;
    if (fragment == c->bound[FS]->u.fs.twin_current) {
        memset(&scale, 0, sizeof(scale));
        if (!twin_scale(c, fragment, tc_count, &scale) ||
            !poulsback_vertex_shader_program_biased(vs->u.vs.gpu, components, tc, tcs, clip_planes,
                                                    forms, scale.scaled ? &scale : NULL)) {
            twin_refuse(c, true);
            return gpu_draw(c, info, open, draws, n, depth_copy);
        }
    }
    uint32_t scanned = 0, box = 0, period = 0, biased = 0;
    uint32_t linear_units = 0, covered_units = 0, direct_units = 0;
    const struct poulsback_frame_gpu_program *vertex = NULL;
    const uint32_t units = coordinate_units(c, info->mode, fragment);
    if (units) {
        box = box_units(c, info, open ? open->mode + open->first : NULL, draws, n, fragment, units,
                        tc, tc_count, &bias, &period, &scanned);
        /* a slot of a twin's own has no unit of these (poulsback_fragment_unit_varying) */
        for (uint32_t t = 0; t < tc_count; t++)
            if (scale.scaled >> t & 1u)
                memcpy(bias.scale[t], scale.scale[t], sizeof(bias.scale[t]));
        bias.scaled |= scale.scaled;
        if (box | period)
            box_bias = bias;
        biased = bias_slots(c, fragment, units, tc, tc_count, &bias, &linear_units, &covered_units,
                            &direct_units);
        if (box || biased || bias.scaled)
            vertex = poulsback_vertex_shader_program_biased(vs->u.vs.gpu, components, tc, tcs,
                                                            clip_planes, forms, &bias);
    }
    /* Without the linked bias words the reads keep the USE map. */
    direct_units = vertex ? direct_units : 0;
    if (linear_units) {
        const uint32_t covered = (uint32_t)util_bitcount(covered_units);
        poulsback_metrics_bias(POULSBACK_METRICS_BIAS_VERTEX, vertex ? covered : 0);
        poulsback_metrics_bias(POULSBACK_METRICS_BIAS_LINK, vertex ? 0 : covered);
        poulsback_metrics_bias(POULSBACK_METRICS_BIAS_NONE,
                               (uint32_t)util_bitcount(linear_units & ~covered_units));
    }
    if (!vertex && (box | period) && biased)
        vertex = poulsback_vertex_shader_program_biased(vs->u.vs.gpu, components, tc, tcs,
                                                        clip_planes, forms, &box_bias);
    if (box | period)
        poulsback_metrics_box(vertex ? POULSBACK_METRICS_BOX_TAKEN : POULSBACK_METRICS_BOX_LINK,
                              (uint32_t)util_bitcount(box | period), scanned);
    if (!vertex)
        box = period = 0;
    if (period && !period_hold(c, period)) {
        poulsback_metrics_box(POULSBACK_METRICS_BOX_DECLINED, (uint32_t)util_bitcount(period), 0);
        c->period_off = true;
        return gpu_draw(c, info, open, draws, n, depth_copy);
    }
    if (!vertex)
        vertex = poulsback_vertex_shader_program_biased(
            vs->u.vs.gpu, components, tc, tcs, clip_planes, forms, scale.scaled ? &scale : NULL);
    if (!vertex && c->fold_waits) { /* a variant may read fewer coordinates */
        fold_choose(c, true);
        return gpu_draw(c, info, open, draws, n, depth_copy);
    }
    if (!vertex)
        return gpu_refused(c, poulsback_vertex_forms_expand(forms)
                                  ? "a vertex texture read past the program's limits"
                                  : "program for the elements");
    uint32_t constants[SGX535_VERTEX_CONSTANTS], mask_slot;
    struct poulsback_local_area local;
    uint64_t vertices = 0, whole = 0; /* the loop cap's vertex invocations; of one polygon's pair */
    const uint32_t vertex_k = poulsback_vertex_shader_loop_instructions(vs->u.vs.gpu);
    for (unsigned i = 0; vertex_k && i < n; ++i) {
        const enum mesa_prim mode = open ? (enum mesa_prim)open->mode[open->first + i] : info->mode;
        const uint64_t add = pair ? polygon_pair_vertices(mode, draws[i].count)
                                  : list_vertices(mode, draws[i].count);
        if (vertices > UINT64_MAX - add)
            return gpu_refused(c, "vertex loop count");
        vertices += add;
        if (pair && mode == MESA_PRIM_POLYGON)
            whole = MAX2(whole, add);
    }
    struct sgx535_loop_draw loops = {0};
    if (vertex_k && vertices > UINT64_MAX / sgx535_loop_vertex_price(vertex_k))
        return gpu_refused(c, "vertex loop count");
    if (vertex_k)
        loops = poulsback_vertex_shader_loops(vs->u.vs.gpu, c->constant[0].data,
                                              c->constant[0].bytes, vertices, whole,
                                              poulsback_fragment_loops_at_all(fragment));
    uint32_t count = poulsback_vertex_shader_constants(
        vs->u.vs.gpu, c->constant[0].data, c->constant[0].bytes, loops.cap, constants, &mask_slot);
    if (!count)
        return gpu_refused(c, "constants");
    if (!poulsback_vertex_shader_local_area(vs->u.vs.gpu, &local))
        return gpu_refused(c, "scratch area");
    struct poulsback_frame_gpu_draw prototype = {
        .program = vertex,
        .constants = constants,
        .constant_count = count,
        .constants_serial = vertex->uniform ? c->constant[0].serial : 0,
        .color = !solid,
        .flat = !solid && color_flat,
        .clip_planes = (uint8_t)util_bitcount(clip_planes)};
    /* A colour that is the only coordinate is not named: COLOR says it. Every other one is. */
    if (tc_count != !solid || info->mode == MESA_PRIM_POINTS || clip_planes) {
        prototype.tc_count = tc_count;
        for (uint32_t t = 0; t < tc_count; ++t)
            prototype.tc[t] = tc[t].components;
    }
    const bool merge = n > 1 && !pair && runs_merge(rs, info->mode, fragment);
    const struct gpu_call call = {.info = info,
                                  .prototype = &prototype,
                                  .local = &local,
                                  .forms = forms,
                                  .loops = vertex_k ? &loops : NULL,
                                  .vertex_loops =
                                      vertex_k ? sgx535_loop_charge(&loops, vertices) : 0,
                                  .mask_slot = mask_slot,
                                  .box = box,
                                  .period = period,
                                  .direct = direct_units,
                                  .depth_copy = depth_copy,
                                  .color_flat = color_flat,
                                  .pair = pair,
                                  .open = open != NULL,
                                  .modes = open ? open->mode + open->first : NULL,
                                  .draws = draws};
    const int drawn = call_draws(c, &call, open, n, merge, flat_inputs);
    return drawn == CALL_AGAIN ? gpu_draw(c, info, open, draws, n, depth_copy) : drawn;
}
/* How far the pixels of a point or line reach past the viewport that holds its centre: half its size
 * and one for the edge's rounding. 0: the viewport cuts its pixels, as it cuts a filled primitive's,
 * which have none outside, those of OpenGL ES (GLES2's point_line_tri_clip) and an outline's, whose
 * hidden edges a clip at the viewport would move. */
static float shape_reach(const struct pipe_rasterizer_state *rs, enum mesa_prim mode)
{
    const enum mesa_prim prim = u_reduced_prim(mode);
    const float size = prim == MESA_PRIM_LINES    ? (float)width_pixels(rs->line_width)
                       : prim != MESA_PRIM_POINTS ? 0.0f
                                                  : rs->point_size;
    return size > 1.0f && !rs->point_line_tri_clip ? size / 2.0f + 1.0f : 0.0f;
}
/* Whether the draw mask of the bound state grows with a viewport larger by REACH on every side, which
 * is then the context's. */
static bool shape_mask(struct poulsback_context *c, float reach)
{
    const struct pipe_viewport_state whole = c->viewport;
    struct sgx535_rect cut, grown;
    if (reach == 0.0f || c->wide.active)
        return false;
    poulsback_context_draw_mask(c, &cut);
    for (unsigned a = 0; a < 2u; a++)
        c->viewport.scale[a] += copysignf(reach, whole.scale[a]);
    poulsback_context_draw_mask(c, &grown);
    if (memcmp(&cut, &grown, sizeof(cut)))
        return true;
    c->viewport = whole;
    return false;
}
/* gpu_draw. Under a viewport past the vertex range the hardware has a narrower one, whose clip band
 * is the whole viewport's inside the range, and the program that places the vertices for it
 * (docs/internals/mesa/draw-state.md#viewports-past-the-vertex-range). The vertices of a wide
 * window's narrowed or tiled draw are in the range already. Wide points and lines have one whose
 * band is the viewport itself, and a draw mask that holds what they have outside it
 * (docs/internals/mesa/draw-state.md#wide-points-and-lines-at-the-viewports-edge). */
static int range_draw(struct poulsback_context *c, const struct pipe_draw_info *info,
                      const struct poulsback_open_draw *open,
                      const struct pipe_draw_start_count_bias *draws, unsigned n, bool depth_copy)
{
    struct state *vs = c->bound[VS];
    if (!c->viewport_apart || !vs->u.vs.gpu ||
        (c->wide.active && (c->wide.narrowed || c->wide.replay)))
        return gpu_draw(c, info, open, draws, n, depth_copy);
    const struct pipe_viewport_state whole = c->viewport;
    const bool shapes = shape_mask(c, shape_reach(&c->bound[RASTER]->u.raster, info->mode));
    if (!shapes && !c->viewport_past)
        return gpu_draw(c, info, open, draws, n, depth_copy);
    struct pipe_viewport_state part = whole;
    float words[4];
    for (unsigned a = 0; a < 2u; a++) {
        const float t = whole.translate[a], s = whole.scale[a];
        /* A step of the vertex grid outside the edge: a line cut on a pixel's edge would lose its
         * last pixel (docs/hardware/3d.md#ends-of-lines), and a centre on the edge is inside. */
        const float band = shapes ? fabsf(s) + 1.0f / 16.0f : POULSBACK_CLIP_BAND * fabsf(s);
        const float low = MAX2(t - band, POULSBACK_VERTEX_LOW),
                    high = MIN2(t + band, POULSBACK_VERTEX_HIGH);
        part.translate[a] = (low + high) / 2.0f;
        part.scale[a] = copysignf((high - low) / (2.0f * POULSBACK_CLIP_BAND), s);
        words[2u * a] = s / part.scale[a];
        words[2u * a + 1u] = (t - part.translate[a]) / part.scale[a];
    }
    struct state program = {.kind = VS,
                            .u.vs.gpu = poulsback_vertex_shader_narrowed(vs->u.vs.gpu, words),
                            .u.vs.origin = program_origin(vs)};
    struct state *ve = c->bound[ELEMENTS];
    const unsigned at = poulsback_vertex_shader_inputs(vs->u.vs.gpu), vb_count = c->vb_count;
    const bool attribute =
        program.u.vs.gpu && poulsback_vertex_shader_inputs(program.u.vs.gpu) > at;
    int drawn = -EOPNOTSUPP;
    if (!program.u.vs.gpu || (attribute && vb_count == PB_VERTEX_BUFFERS)) {
        if (c->viewport_past)
            drawn = gpu_refused(c, "a viewport past the vertex range");
    } else {
        struct state elements;
        if (attribute) {
            elements = *ve;
            elements.u.ve.element[at] = (struct pipe_vertex_element){
                .vertex_buffer_index = vb_count, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT};
            elements.u.ve.components[at] = 4;
            elements.u.ve.bytes[at] = sizeof(words);
            elements.u.ve.count = at + 1u;
            c->bound[ELEMENTS] = &elements;
            c->vb[c->vb_count++] =
                (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = words};
        }
        c->bound[VS] = &program, c->sent_viewport = &part;
        drawn = gpu_draw(c, info, open, draws, n, depth_copy);
        c->bound[VS] = vs, c->sent_viewport = NULL;
        if (attribute) {
            c->bound[ELEMENTS] = ve;
            c->vb[--c->vb_count] = (struct pipe_vertex_buffer){0};
        }
    }
    c->viewport = whole;
    /* no such program: the viewport cuts the points and lines */
    if (drawn == -EOPNOTSUPP && shapes && !c->viewport_past && !c->call_drawn && !c->error) {
        c->refusal = NULL;
        return gpu_draw(c, info, open, draws, n, depth_copy);
    }
    return drawn;
}
/* range_draw; stippled lines are first made a list of separate ones that carry their place in the
 * pattern (docs/internals/mesa/draw-state.md#line-stipple). */
static int line_draw(struct poulsback_context *c, const struct pipe_draw_info *info,
                     const struct poulsback_open_draw *open,
                     const struct pipe_draw_start_count_bias *draws, unsigned n, bool depth_copy)
{
    struct state *vs = c->bound[VS], *ve = c->bound[ELEMENTS];
    if (!stippled(c, info->mode) || !line_mode(info->mode) || !vs->u.vs.gpu)
        return range_draw(c, info, open, draws, n, depth_copy);
    const uint8_t *modes = open ? open->mode + open->first : NULL;
    struct state elements, program = {.kind = VS,
                                      .u.vs.gpu = poulsback_vertex_shader_lined(vs->u.vs.gpu),
                                      .u.vs.origin = program_origin(vs)};
    uint64_t corners = 0;
    for (unsigned i = 0; i < n; i++)
        corners += list_vertices(modes ? modes[i] : info->mode, draws[i].count);
    if (!corners)
        return 1;
    if (!program.u.vs.gpu || c->vb_count == PB_VERTEX_BUFFERS)
        return gpu_refused(c, "line stipple: no room for an input");
    struct pipe_draw_start_count_bias list = {0};
    const char *refusal =
        poulsback_vertex_stipple_lines(c, info, modes, draws, n, program.u.vs.origin,
                                       window_rows(c), corners, &elements, &list.count);
    if (refusal)
        return gpu_refused(c, refusal);
    const struct pipe_draw_info lines = {.mode = MESA_PRIM_LINES, .instance_count = 1};
    c->bound[VS] = &program, c->bound[ELEMENTS] = &elements, c->cut_entry = NULL;
    c->vb_count++;
    const int drawn = list.count ? range_draw(c, &lines, NULL, &list, 1, depth_copy) : 1;
    c->bound[VS] = vs, c->bound[ELEMENTS] = ve;
    pipe_resource_reference(&c->vb[--c->vb_count].buffer.resource, NULL);
    c->vb[c->vb_count] = (struct pipe_vertex_buffer){0};
    return drawn;
}
/* DRAW with the bound program's split one, whose elements are the program's inputs and SHARED
 * again. */
static int split_draw(struct poulsback_context *c, const struct pipe_draw_info *info,
                      const struct pipe_draw_start_count_bias *draw, uint32_t shared,
                      bool depth_copy)
{
    struct state *vs = c->bound[VS], *ve = c->bound[ELEMENTS];
    struct state program = {.kind = VS, .u.vs = {.gpu = vs->u.vs.split, .origin = vs->u.vs.gpu}},
                 elements = *ve;
    unsigned at = poulsback_vertex_shader_inputs(vs->u.vs.gpu);
    for (uint32_t left = shared; left; at++) {
        const int i = u_bit_scan(&left);
        elements.u.ve.element[at] = ve->u.ve.element[i];
        elements.u.ve.components[at] = ve->u.ve.components[i];
        elements.u.ve.bytes[at] = ve->u.ve.bytes[i];
    }
    elements.u.ve.count = at;
    c->bound[VS] = &program, c->bound[ELEMENTS] = &elements;
    const int drawn = line_draw(c, info, NULL, draw, 1, depth_copy);
    c->bound[VS] = vs, c->bound[ELEMENTS] = ve;
    return drawn;
}
/* The inputs that the colours of a flat draw of MODE share with other outputs; 0 for points and
 * where no colour is read. */
static uint32_t shared_flat_inputs(struct poulsback_context *c, enum mesa_prim mode)
{
    const struct pipe_rasterizer_state *rs = &c->bound[RASTER]->u.raster;
    const struct state *vs = c->bound[VS];
    if (!rs->flatshade || !vs->u.vs.gpu || u_reduced_prim(mode) == MESA_PRIM_POINTS)
        return 0;
    const uint32_t shared = poulsback_vertex_shader_shared_inputs(vs->u.vs.gpu);
    const struct poulsback_fragment *fragment = shared ? draw_fragment(c, mode) : NULL;
    return fragment && poulsback_fragment_reads_color(fragment) ? shared : 0;
}
/* line_draw for a flat draw whose colours share inputs with other outputs
 * (docs/internals/mesa/draw-state.md#constants-flat-shading-and-ownership): a sub-draw that the
 * clipper may cut has the split program and goes alone, those between two of them go together. */
static int shared_flat_draw(struct poulsback_context *c, const struct pipe_draw_info *info,
                            struct poulsback_open_draw *open,
                            const struct pipe_draw_start_count_bias *draws, unsigned n,
                            uint32_t shared, bool depth_copy)
{
    struct state *vs = c->bound[VS];
    if ((vs->u.vs.split_tried && !vs->u.vs.split) || !poulsback_vertex_inputs_moving(c, shared))
        return line_draw(c, info, open, draws, n, depth_copy);
    struct pipe_draw_info part = *info;
    part.index_bounds_valid = false;
    bool drawn = false;
    for (unsigned i = 0, from = 0; from < n; i++) {
        struct poulsback_flat_entry *entry = NULL;
        bool cut = false;
        if (i < n) {
            part.mode = open ? open->mode[i] : info->mode;
            cut = poulsback_vertex_draw_cut(c, &part, &draws[i], shared, &entry);
            if (!cut)
                continue;
        }
        if (cut && !vs->u.vs.split_tried) {
            vs->u.vs.split_tried = true;
            vs->u.vs.split = poulsback_vertex_shader_create_split(vs->u.vs.nir, vs->u.vs.gpu);
            if (!vs->u.vs.split) { /* the first cut one: nothing is drawn yet */
                POULSBACK_TRACE("vs: no split colours: cut flat primitives mix them\n");
                return line_draw(c, info, open, draws, n, depth_copy);
            }
        }
        for (unsigned step = from == i; step < 1u + cut; step++) {
            int e = -EOPNOTSUPP;
            c->call_drawn = false;
            if (!step) { /* those before it */
                if (open)
                    open->first = from;
                c->uncut = true;
                e = line_draw(c, info, open, &draws[from], i - from, depth_copy);
                c->uncut = false;
                if (open)
                    open->first = 0;
            } else {
                c->cut_entry = entry;
                e = split_draw(c, &part, &draws[i], shared, depth_copy);
                c->cut_entry = NULL;
                if (e == -EOPNOTSUPP && !c->call_drawn) {
                    c->refusal = NULL;
                    e = line_draw(c, &part, NULL, &draws[i], 1, depth_copy);
                }
            }
            drawn |= c->call_drawn;
            if (e != 1 && !open)
                return e;
            if (e != 1) { /* several GL calls: a refused one is skipped and counted alone */
                poulsback_context_outcome(c, e, POULSBACK_METRICS_DRAW);
                c->refusal = NULL;
                if (c->error)
                    return e;
            }
        }
        from = i + cut;
    }
    c->call_drawn = drawn;
    return 1;
}
/* Of a program without a form for any state or uniform value. */
static int unbacked_draw(struct poulsback_context *c)
{
    const struct state *vs = c->bound[VS], *fs = c->bound[FS];
    return gpu_refused(c, !vs || !fs ? "a program or state object is missing"
                          : fs->u.fs.refused && !fs->u.fs.folds ? fs->u.fs.refusal
                          : !vs->u.vs.gpu ? vs->u.vs.refusal[0] ? vs->u.vs.refusal
                                                                : "no vertex program for the GPU"
                                          : "no fragment program for the GPU");
}
/* The call as a kept draw, or KEPT_NONE: nothing is drawn, and the call goes the whole way. */
#define KEPT_NONE 1
static ATTRIBUTE_NOINLINE int kept_draw(struct poulsback_context *c,
                                        const struct pipe_draw_info *info,
                                        const struct poulsback_open_draw *open,
                                        const struct pipe_draw_start_count_bias *draws, unsigned n,
                                        bool depth_copy)
{
    static const struct sgx535_vertex_sampler no_forms[SGX535_VERTEX_SAMPLERS];
    static const struct poulsback_local_area no_local;
    struct poulsback_kept_use use;
    c->kept.armed = false;
    if (!kept_state(c, info->mode, depth_copy)) {
        kept_missed(c);
        return KEPT_NONE;
    }
    int e = poulsback_context_ensure_frame(c);
    if (e)
        return e;
    if (poulsback_context_depth_only(c) || !kept_state(c, info->mode, depth_copy)) {
        kept_missed(c);
        return KEPT_NONE;
    }
    c->scene_color_format = scene_color_snapshot(c);
    c->kept.armed = true;
    const uint64_t prepared = poulsback_metrics_clock(); /* a miss costs its search, too */
    const uint64_t sequence = poulsback_ws_render_frame_sequence(c->render);
    struct poulsback_fragment *program = NULL;
    struct poulsback_vertex_shader *vertex = NULL;
    struct kept_unit unit[SGX535_FS_MAX_SAMPLERS];
    bool captured = false, classed = true;
    use.draw = NULL;
    use.capture.count = 0;
    for (unsigned i = 0; c->kept.draw && i < POULSBACK_KEPT_DRAWS && classed && !use.draw; i++) {
        struct poulsback_kept_draw *k = &c->kept.draw[c->kept.order[i]];
        if (!kept_same(c, k, sequence))
            continue;
        if (!program) {
            program = draw_fragment(c, info->mode);
            vertex = c->bound[VS]->u.vs.gpu;
        }
        /* the program's object may have been replaced or have linked others in this one's place */
        if (k->program != program || !program ||
            !poulsback_fragment_holds(program, k->fragment.frame.id, false) ||
            !poulsback_vertex_shader_again(vertex, k->prototype.program, k->vertex_id, &k->bias))
            continue;
        if (!captured) {
            const char *refusal;
            captured = true;
            for (uint32_t m = k->fragment.units; classed && m; m &= m - 1u)
                classed = kept_whole(c, (unsigned)__builtin_ctz(m));
            classed = classed && !poulsback_context_textures_capture(
                                     c, MESA_SHADER_FRAGMENT, k->fragment.units, 0, use.textures,
                                     &refusal, &use.capture);
            for (uint32_t m = k->fragment.units; classed && m; m &= m - 1u) {
                const unsigned u = (unsigned)__builtin_ctz(m);
                kept_class(c, u, k->fragment.level0_units, &use.textures[u], &unit[u]);
            }
        }
        bool same = classed;
        for (uint32_t m = k->fragment.units; same && m; m &= m - 1u)
            same = kept_unit_same(&k->unit[__builtin_ctz(m)], &unit[__builtin_ctz(m)]);
        if (same)
            use.draw = kept_first(c, i);
    }
    struct poulsback_kept_draw *k = use.draw;
    if (k && k->vertex_serial != c->constant[0].serial) {
        uint32_t mask_slot;
        k->prototype.constant_count = poulsback_vertex_shader_constants(
            vertex, c->constant[0].data, c->constant[0].bytes, 0, k->constants, &mask_slot);
        k->vertex_serial = c->constant[0].serial;
        k->prototype.constants_serial = k->prototype.program->uniform ? k->vertex_serial : 0;
        if (!k->prototype.constant_count)
            k->on = false, k = NULL;
    }
    if (!k) {
        kept_missed(c);
        e = poulsback_context_texture_capture_release(&use.capture);
        poulsback_metrics_elapsed(POULSBACK_METRICS_NS_VERTEX_GPU, prepared);
        return e ? refuse(c, e) : KEPT_NONE;
    }
    const struct gpu_call call = {.info = info,
                                  .prototype = &k->prototype,
                                  .local = &no_local,
                                  .forms = no_forms,
                                  .direct = k->direct,
                                  .color_flat = k->color_flat,
                                  .open = open != NULL,
                                  .modes = open ? open->mode + open->first : NULL,
                                  .draws = draws};
    poulsback_fragment_holds(program, k->fragment.frame.id, true);
    c->kept.armed = false;
    c->kept.missed = 0, c->kept.rest /= 2u;
    c->kept.next = &use;
    const int drawn =
        call_draws(c, &call, open, n,
                   n > 1 && runs_merge(&c->bound[RASTER]->u.raster, info->mode, program), 0);
    poulsback_metrics_elapsed(POULSBACK_METRICS_NS_VERTEX_GPU, prepared);
    if (c->kept.next) { /* no operation: no complete primitive, or indices it does not take */
        c->kept.next = NULL;
        e = poulsback_context_texture_capture_release(&use.capture);
        if (e)
            return refuse(c, e);
    }
    return drawn == CALL_AGAIN ? KEPT_NONE : MIN2(drawn, 0);
}
static int state_draw(struct poulsback_context *, const struct pipe_draw_info *,
                      struct poulsback_open_draw *, const struct pipe_draw_start_count_bias *,
                      unsigned, bool);
/* Points whose program has no form with a smooth edge: squares of the asked size. */
static ATTRIBUTE_NOINLINE int hard_points_draw(struct poulsback_context *c,
                                               const struct pipe_draw_info *info,
                                               const struct pipe_draw_start_count_bias *draws,
                                               unsigned n, bool depth_copy)
{
    struct state *smooth = c->bound[RASTER], hard = *smooth;
    hard.u.raster.point_smooth = hard.u.raster.point_quad_rasterization = 0;
    hard.u.raster.sprite_coord_enable = 0;
    hard.u.raster.point_size -= 1.0f;
    c->refusal = NULL;
    c->bound[RASTER] = &hard;
    c->state_serial++; /* struct poulsback_packed names objects by address */
    const int e = state_draw(c, info, NULL, draws, n, depth_copy);
    c->bound[RASTER] = smooth;
    c->state_serial++;
    return e;
}
/* draw() has admitted the call's arguments. */
static int state_draw(struct poulsback_context *c, const struct pipe_draw_info *info,
                      struct poulsback_open_draw *open,
                      const struct pipe_draw_start_count_bias *draws, unsigned n, bool depth_copy)
{
    c->call_drawn = false;
    if (c->kept.pause)
        c->kept.pause--;
    else if (u_reduced_prim(info->mode) == MESA_PRIM_TRIANGLES) {
        const int kept = kept_draw(c, info, open, draws, n, depth_copy);
        if (kept != KEPT_NONE)
            return kept;
    }
    /* Neither form is folded, so a program that needs its uniforms' values has none of them. */
    if (c->bound[FS]->u.fs.refused && (stippled(c, info->mode) || sprite_mask(c, info->mode)))
        return sprite_mask(c, info->mode) == POULSBACK_SMOOTH_POINT
                   ? hard_points_draw(c, info, draws, n, depth_copy)
                   : gpu_refused(c, c->bound[FS]->u.fs.refusal);
    if (!stipple_prepare(c, info->mode) || !sprite_prepare(c, info->mode))
        return sprite_mask(c, info->mode) == POULSBACK_SMOOTH_POINT
                   ? hard_points_draw(c, info, draws, n, depth_copy)
                   : -EOPNOTSUPP;
    unproj_prepare(c, info->mode);
    int e = c->mipmap_pass || poulsback_context_cover_target(c) ? poulsback_context_frame_start(c)
                                                                : poulsback_context_ensure_frame(c);
    if (e)
        return e;
    if (!state_supported(c, !c->frame_cleared) || !primitive_state_supported(c, info->mode))
        return -EOPNOTSUPP;
    c->scene_color_format = scene_color_snapshot(c);
    fold_prepare(c, info->mode);
    twin_prepare(c, info->mode);
    const uint64_t prepared = poulsback_metrics_clock();
    struct state *fs = c->bound[FS];
    const uint32_t shared = shared_flat_inputs(c, info->mode);
    const int drawn = shared ? shared_flat_draw(c, info, open, draws, n, shared, depth_copy)
                             : line_draw(c, info, open, draws, n, depth_copy);
    poulsback_metrics_elapsed(POULSBACK_METRICS_NS_VERTEX_GPU, prepared);
    if (c->fold_waits)
        poulsback_metrics_fold_generic();
    if (c->rooms_on)
        rooms_settle(c, info->mode);
    /* The backend refused the variant (fold_last, the call's) and the program drew: the slot keeps
     * its key and leaves the next draws to the program at once. Where the program is refused too,
     * at its creation or by this state, a later state may draw the variant again. One that has only
     * too few constants stands aside: it draws where the program does not (fold_room_make). */
    if (c->folded && !fs->u.fs.fold_current && c->call_drawn && c->fold_short) {
        fs->u.fs.fold_slot[fs->u.fs.fold_last].aside = true;
    } else if (c->folded && !fs->u.fs.fold_current && c->call_drawn) {
        struct poulsback_fragment **refused_variant =
            &fs->u.fs.fold_slot[fs->u.fs.fold_last].fragment;
        struct poulsback_room *r = &fs->u.fs.fold_slot[fs->u.fs.fold_last].room;
        poulsback_fragment_destroy(*refused_variant);
        poulsback_fragment_destroy(r->other);
        *refused_variant = r->other = NULL;
        POULSBACK_TRACE("fs: a uniform-value variant refused at its draw, the program draws\n");
    }
    e = poulsback_context_texture_capture_release(&c->period.capture);
    if (e)
        return refuse(c, e);
    if (likely(drawn >= 0))
        return 0;
    /* the backend found no room for the edge only at the draw */
    if (drawn == -EOPNOTSUPP && !c->call_drawn && !c->error &&
        sprite_mask(c, info->mode) == POULSBACK_SMOOTH_POINT)
        return hard_points_draw(c, info, draws, n, depth_copy);
    return drawn;
}
static void draw_end(struct poulsback_context *c, int e)
{
    if (c->bound[FS])
        c->bound[FS]->u.fs.fold_current = c->bound[FS]->u.fs.twin_current = NULL;
    c->fold_waits = c->folded = c->fold_short = false;
    c->period_off = c->faces_apart = false;
    c->scene_color_format = 0;
    c->kept.armed = false;
    if (c->mipmap_pass)
        c->mipmap_pass->draw_error = e;
    poulsback_context_outcome(c, e, POULSBACK_METRICS_DRAW);
}
/* POULSBACK_SELFCHECK: a digest of the state a draw reads, which nothing may change while a draw is
 * open: a hook goes through ctx, which draws it first. */
static uint64_t open_key(const struct poulsback_context *c)
{
    uint64_t h = UINT64_C(14695981039346656037);
#define KEY(data, bytes)                                                                           \
    for (size_t k_ = 0; k_ < (size_t)(bytes); ++k_)                                                \
        h = (h ^ ((const uint8_t *)(data))[k_]) * UINT64_C(1099511628211);
    /* Every member from bound to state_serial, in the struct's order. */
    const size_t from = offsetof(struct poulsback_context, bound);
    KEY((const uint8_t *)c + from,
        offsetof(struct poulsback_context, state_serial) + sizeof(c->state_serial) - from);
    KEY(c->stipple.pattern, sizeof(c->stipple.pattern));
    KEY(&c->query_active, sizeof(c->query_active));
    KEY(&c->query_paused, sizeof(c->query_paused));
    for (unsigned k = 0; k < 2; k++) {
        KEY(&c->constant[k].bytes, sizeof(c->constant[k].bytes));
        KEY(c->constant[k].data, c->constant[k].data ? c->constant[k].bytes : 0u);
    }
    const uint32_t binds = c->samplers ? poulsback_sampler_bank_binds(c->samplers) : 0;
    KEY(&binds, sizeof(binds));
#undef KEY
    return h;
}
static void open_check(const struct poulsback_context *c)
{
    if (POULSBACK_SELFCHECK && open_key(c) != c->open.key) {
        fprintf(stderr, "poulsback: the bound state changed under an open draw\n");
        abort();
    }
}
/* Adds to HULL the bytes each vertex buffer gives vertices FIRST to LAST, a row's DMA padding
 * included. Bindings of one resource share one hull, as fetch_span (poulsback_vertex.c) has it. */
static void open_hull(const struct poulsback_context *c, uint64_t first, uint64_t last,
                      uint64_t hull[PB_VERTEX_BUFFERS][2])
{
    const struct state *ve = c->bound[ELEMENTS];
    for (unsigned e = 0; ve && e < ve->u.ve.count; e++) {
        const struct pipe_vertex_element *a = &ve->u.ve.element[e];
        const unsigned i = a->vertex_buffer_index;
        if (i >= c->vb_count)
            continue;
        const uint64_t origin = (uint64_t)c->vb[i].buffer_offset + a->src_offset;
        hull[i][0] = MIN2(hull[i][0], origin + first * a->src_stride);
        hull[i][1] =
            MAX2(hull[i][1], origin + last * a->src_stride + ((ve->u.ve.bytes[e] + 3u) & ~3u));
    }
    uint64_t shared[PB_VERTEX_BUFFERS][2];
    for (unsigned i = 0; i < c->vb_count; i++) {
        shared[i][0] = hull[i][0], shared[i][1] = hull[i][1];
        for (unsigned j = 0; j < c->vb_count; j++)
            if (j != i && c->vb[j].buffer.resource == c->vb[i].buffer.resource) {
                shared[i][0] = MIN2(shared[i][0], hull[j][0]);
                shared[i][1] = MAX2(shared[i][1], hull[j][1]);
            }
    }
    memcpy(hull, shared, c->vb_count * sizeof(shared[0]));
}
/* Widens the open draw's hulls by the vertices FIRST to LAST of a joining call (none: FIRST past
 * LAST), or changes nothing (false): every hull that grows is checked against open transfers, as
 * the draw's fetch is. */
static bool open_widen(struct poulsback_context *c, uint64_t first, uint64_t last)
{
    struct poulsback_open_draw *o = &c->open;
    uint64_t hull[PB_VERTEX_BUFFERS][2];
    const size_t hull_bytes = c->vb_count * sizeof(hull[0]);
    memcpy(hull, o->hull, hull_bytes);
    if (first <= last)
        open_hull(c, first, last, hull);
    for (unsigned i = 0; o->count && i < c->vb_count; i++) {
        const void *data;
        size_t bytes;
        if (hull[i][0] < hull[i][1] &&
            (hull[i][0] != o->hull[i][0] || hull[i][1] != o->hull[i][1]) &&
            poulsback_resource_buffer_fetch_borrow(c->vb[i].buffer.resource, hull[i][0], hull[i][1],
                                                   &data, &bytes)) {
            poulsback_metrics_open(POULSBACK_METRICS_OPEN_JOIN_TRANSFER);
            return false;
        }
    }
    memcpy(o->hull, hull, hull_bytes);
    return true;
}
static void open_put(struct poulsback_open_draw *o, unsigned mode, unsigned start, unsigned count)
{
    o->mode[o->count] = (uint8_t)mode;
    o->draw[o->count++] = (struct pipe_draw_start_count_bias){start, count, 0};
}
/* Adds the call's sub-draws to the open draw, or nothing (false). */
static bool open_add(struct poulsback_context *c, const struct pipe_draw_info *info,
                     const struct pipe_draw_start_count_bias *draws, unsigned n)
{
    struct poulsback_open_draw *o = &c->open;
    unsigned k = 0;
    for (unsigned i = 0; i < n; i++)
        k += draws[i].count != 0;
    if (k > POULSBACK_OPEN_DRAWS - o->count)
        return false;
    /* o->shift: the vertices the absorbed vertex-buffer calls moved the opening binding by. */
    uint64_t first = UINT64_MAX, last = 0;
    for (unsigned i = 0; i < n; i++) {
        if ((uint64_t)draws[i].start + o->shift + draws[i].count > UINT_MAX) {
            poulsback_metrics_open(POULSBACK_METRICS_OPEN_VB_SPAN);
            return false;
        }
        if (draws[i].count) {
            first = MIN2(first, (uint64_t)draws[i].start + o->shift);
            last = MAX2(last, (uint64_t)draws[i].start + o->shift + draws[i].count - 1u);
        }
    }
    if (!open_widen(c, first, last))
        return false;
    for (unsigned i = 0; i < n; i++)
        if (draws[i].count)
            open_put(o, info->mode, draws[i].start + o->shift, draws[i].count);
    return true;
}
/* Per buffer the stride and the bytes LO to HI of a row that its elements read (HI 0: none). False
 * unless every buffer is a user pointer whose elements share one nonzero stride. */
static bool user_rows(const struct poulsback_context *c, const struct pipe_vertex_buffer *vb,
                      uint32_t stride[PB_VERTEX_BUFFERS], uint32_t lo[PB_VERTEX_BUFFERS],
                      uint32_t hi[PB_VERTEX_BUFFERS])
{
    const struct state *ve = c->bound[ELEMENTS];
    if (!ve || !ve->u.ve.count || !c->vb_count)
        return false;
    for (unsigned i = 0; i < c->vb_count; i++) {
        if (!vb[i].is_user_buffer)
            return false;
        stride[i] = poulsback_context_vertex_stride(ve, i), lo[i] = UINT32_MAX, hi[i] = 0;
    }
    for (unsigned e = 0; e < ve->u.ve.count; e++) {
        const struct pipe_vertex_element *a = &ve->u.ve.element[e];
        const unsigned i = a->vertex_buffer_index;
        if (i >= c->vb_count || !a->src_stride || stride[i] != a->src_stride)
            return false;
        lo[i] = MIN2(lo[i], a->src_offset);
        hi[i] = MAX2(hi[i], (uint32_t)a->src_offset + ve->u.ve.bytes[e]);
    }
    /* a row wider than its stride overlaps the next one: no copy row by row */
    for (unsigned i = 0; i < c->vb_count; i++)
        if (hi[i] && hi[i] - lo[i] > stride[i])
            return false;
    return true;
}
/* P or its larger copy, *ROOM its new size; NULL: P stays the caller's. */
static void *grown(void *p, size_t *room, size_t need)
{
    if (need <= *room)
        return p;
    const size_t size = MAX2(need, 2u * *room);
    void *q = realloc(p, size);
    if (q)
        *room = size;
    return q;
}
/* Room in the open draw for the K sub-draws and the indices of a call; false: none. */
static bool open_room(struct poulsback_open_draw *o, const struct pipe_draw_start_count_bias *draws,
                      unsigned n, unsigned *k)
{
    uint64_t indices = o->indices;
    *k = 0;
    for (unsigned i = 0; i < n; i++)
        *k += draws[i].count != 0, indices += draws[i].count;
    if (*k > POULSBACK_OPEN_DRAWS - o->count || indices > POULSBACK_OPEN_INDICES)
        return false;
    uint16_t *const index =
        *k ? grown(o->index, &o->index_room, (size_t)indices * sizeof(*index)) : o->index;
    if (*k && !index)
        return false;
    o->index = index;
    return true;
}
/* Adds a call's sub-draws to an open draw of user pointers, copying their rows (lowest to highest
 * vertex read) and indices now: the application may change its memory after the call. False:
 * nothing joined. */
static bool user_add(struct poulsback_context *c, const struct pipe_draw_info *info,
                     const struct pipe_draw_start_count_bias *draws, unsigned n)
{
    struct poulsback_open_draw *o = &c->open;
    const struct pipe_vertex_buffer *vb = o->latest;
    uint32_t stride[PB_VERTEX_BUFFERS], lo[PB_VERTEX_BUFFERS], hi[PB_VERTEX_BUFFERS];
    if ((info->index_size && (!info->has_user_indices || !info->index.user)) ||
        !user_rows(c, vb, stride, lo, hi))
        return false;
    unsigned k;
    uint64_t rows = o->rows;
    if (!open_room(o, draws, n, &k))
        return false;
    if (!k)
        return true;
    int64_t first[POULSBACK_OPEN_DRAWS];
    uint32_t span[POULSBACK_OPEN_DRAWS];
    uint16_t *out = o->index + o->indices;
    for (unsigned i = 0, j = 0; i < n; i++) {
        const struct pipe_draw_start_count_bias *d = &draws[i];
        if (!d->count)
            continue;
        int64_t low = d->start, high = (int64_t)d->start + d->count - 1;
        if (info->index_size) {
            const void *at =
                (const uint8_t *)info->index.user + (size_t)d->start * info->index_size;
            uint32_t min, max;
            poulsback_index_take(out, at, info->index_size, d->count, &min, &max);
            out += d->count;
            low = (int64_t)min + d->index_bias, high = (int64_t)max + d->index_bias;
        }
        const uint64_t own = (uint64_t)(high - low + 1);
        uint64_t bytes = 0;
        for (unsigned b = 0; b < c->vb_count; b++)
            if (hi[b])
                bytes += (own - 1u) * stride[b] + hi[b] - lo[b];
        rows += own;
        if (low < 0 || own > 4u * (uint64_t)d->count + 32u || bytes > POULSBACK_OPEN_CALL_BYTES ||
            rows > POULSBACK_OPEN_ROWS)
            return false;
        first[j] = low, span[j++] = (uint32_t)(high - low + 1);
    }
    for (unsigned i = 0; i < c->vb_count; i++) {
        /* the copy keeps the stride, which GL does not bound: the most rows at 256 bytes */
        const uint64_t need = hi[i] ? (rows - 1u) * stride[i] + hi[i] : 0;
        if (need > 256u * POULSBACK_OPEN_ROWS)
            return false;
        uint8_t *row = hi[i] ? grown(o->row[i], &o->row_room[i], (size_t)need) : o->row[i];
        if (hi[i] && !row)
            return false;
        o->row[i] = row;
    }
    for (unsigned i = 0, j = 0; i < n; i++) {
        const struct pipe_draw_start_count_bias *d = &draws[i];
        if (!d->count)
            continue;
        for (unsigned b = 0; b < c->vb_count; b++)
            if (hi[b])
                memcpy(o->row[b] + (size_t)o->rows * stride[b] + lo[b],
                       (const uint8_t *)vb[b].buffer.user + vb[b].buffer_offset +
                           first[j] * (int64_t)stride[b] + lo[b],
                       (size_t)(span[j] - 1u) * stride[b] + hi[b] - lo[b]);
        /* 65,536 rows at most are open, so an index's low 16 bits are enough to move it to them */
        const uint16_t to = (uint16_t)(o->rows + (info->index_size ? d->index_bias - first[j] : 0));
        out = o->index + o->indices;
        if (info->index_size)
            for (unsigned q = 0; q < d->count; q++)
                out[q] = (uint16_t)(out[q] + to);
        else
            for (unsigned q = 0; q < d->count; q++)
                out[q] = (uint16_t)(to + q);
        o->bounds[o->count].low = (uint16_t)o->rows;
        o->bounds[o->count].high = (uint16_t)(o->rows + span[j] - 1u);
        open_put(o, info->mode, o->indices, d->count);
        o->rows += span[j++];
        o->indices += d->count;
    }
    return true;
}
/* Adds a call's sub-draws to an open draw of buffers and user indices, copying the indices now,
 * moved by its bias and o->shift to the vertices of the opening binding. False: nothing joined, as
 * where a vertex is past 16 bits. */
static ATTRIBUTE_NOINLINE bool indexed_add(struct poulsback_context *c,
                                           const struct pipe_draw_info *info,
                                           const struct pipe_draw_start_count_bias *draws,
                                           unsigned n)
{
    struct poulsback_open_draw *o = &c->open;
    if (!info->index_size || !info->has_user_indices || !info->index.user)
        return false;
    unsigned k;
    if (!open_room(o, draws, n, &k))
        return false;
    if (!k)
        return true;
    uint16_t *out = o->index + o->indices;
    uint64_t first = UINT64_MAX, last = 0;
    for (unsigned i = 0, j = o->count; i < n; i++) {
        const struct pipe_draw_start_count_bias *d = &draws[i];
        if (!d->count)
            continue;
        const void *at = (const uint8_t *)info->index.user + (size_t)d->start * info->index_size;
        const int64_t to = (int64_t)d->index_bias + o->shift;
        uint32_t min = 0, max;
        /* mostly a list that does not fit shows it at once: nothing is copied for it */
        memcpy(&min, at, info->index_size);
        if (min + to < 0 || min + to > UINT16_MAX)
            return false;
        poulsback_index_take(out, at, info->index_size, d->count, &min, &max);
        if (min + to < 0 || max + to > UINT16_MAX)
            return false;
        if (to)
            for (unsigned q = 0; q < d->count; q++)
                out[q] = (uint16_t)(out[q] + to);
        out += d->count;
        o->bounds[j].low = (uint16_t)(min + to), o->bounds[j++].high = (uint16_t)(max + to);
        first = MIN2(first, (uint64_t)(min + to));
        last = MAX2(last, (uint64_t)(max + to));
    }
    if (!open_widen(c, first, last))
        return false;
    for (unsigned i = 0; i < n; o->indices += draws[i++].count)
        if (draws[i].count)
            open_put(o, info->mode, o->indices, draws[i].count);
    return true;
}
/* An open draw with copied indices. USER: the vertex bindings point at the row copies, too, until
 * draw_close restores them. */
static ATTRIBUTE_NOINLINE int indexed_draw(struct poulsback_context *c,
                                           struct poulsback_open_draw *open)
{
    struct pipe_draw_info info = open->info;
    info.index_size = 2, info.has_user_indices = true, info.index.user = open->index;
    for (unsigned i = 0; open->user && i < c->vb_count; i++)
        c->vb[i] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = open->row[i]};
    return state_draw(c, &info, open, open->draw, open->count, false);
}
/* A copy that served one call. */
static void user_lone(struct poulsback_context *c)
{
    if (++c->user_lone >= POULSBACK_USER_LONE)
        c->user_lone = 0, c->user_rest = POULSBACK_USER_REST;
}
/* Whether a call opens a draw instead of drawing (docs/internals/mesa/draw-state.md#open-calls): it
 * must merge into runs and need no variant per mode nor the state of a blit, depth copy or
 * mipmap. */
static bool open_start(struct poulsback_context *c, const struct pipe_draw_info *info,
                       const struct pipe_draw_start_count_bias *draws, unsigned n, bool depth_copy)
{
    const bool user = c->vb_count && c->vb[0].is_user_buffer;
    const bool copied = user || info->index_size;
    if ((info->index_size && !user && !info->has_user_indices) || depth_copy || c->mipmap_pass ||
        (c->blitter && c->blitter->running) || stippled(c, info->mode) ||
        sprite_mask(c, info->mode) || c->bound[FS]->u.fs.refused ||
        !runs_merge(&c->bound[RASTER]->u.raster, info->mode, draw_fragment(c, info->mode)) ||
        poulsback_vertex_shader_loop_instructions(c->bound[VS]->u.vs.gpu))
        return false;
    if (copied && c->user_rest) { /* lone calls lately: drawn at once, not copied */
        if (!c->user_skipped || c->user_skip_serial != c->state_serial) {
            c->user_rest--;
            c->user_skipped = true;
            c->user_skip_serial = c->state_serial;
            return false;
        }
        c->user_rest = c->user_lone = 0; /* a call that would have joined the skipped one */
    }
    if (copied) {
        if (c->robust_access) /* its indexed sub-draws would go alone (gpu_draw) */
            return false;
        c->open.indices = 0;
        c->open.calls = 1;
    }
    if (user) {
        memcpy(c->open.latest, c->vb, sizeof(c->open.latest));
        c->open.user = c->open.indexed = true;
        c->open.rows = 0;
        c->open.info = *info;
        if (!user_add(c, info, draws, n)) {
            c->open.user = c->open.indexed = false;
            c->open.count = 0;
            return false;
        }
        if (POULSBACK_SELFCHECK)
            c->open.key = open_key(c);
        return true;
    }
    for (unsigned i = 0; i < c->vb_count; i++)
        if (c->vb[i].is_user_buffer)
            return false;
    c->open.info = *info;
    c->open.shift = 0;
    for (unsigned i = 0; i < PB_VERTEX_BUFFERS; i++)
        c->open.hull[i][0] = UINT64_MAX, c->open.hull[i][1] = 0;
    if (copied && !indexed_add(c, info, draws, n)) {
        user_lone(c);
        return false;
    }
    if (!copied && !open_add(c, info, draws, n))
        return false;
    c->open.indexed = copied;
    if (POULSBACK_SELFCHECK)
        c->open.key = open_key(c);
    return true;
}
/* Whether a call joins the open draw. No hook ran since it opened: ctx would have drawn it. */
static bool open_join(struct poulsback_context *c, const struct pipe_draw_info *info,
                      const struct pipe_draw_start_count_bias *draws, unsigned n)
{
    if (c->depth_copy || u_reduced_prim(info->mode) != u_reduced_prim(c->open.info.mode) ||
        (!c->open.indexed ? info->index_size || !open_add(c, info, draws, n)
         : c->open.user   ? !user_add(c, info, draws, n)
                          : !indexed_add(c, info, draws, n)))
        return false;
    c->open.calls++;
    open_check(c);
    poulsback_metrics_open(POULSBACK_METRICS_OPEN_JOINED);
    return true;
}
/* What draw() makes of a call's arguments, read once and without any state. */
enum call_arguments {
    CALL_TAKEN,
    CALL_INDIRECT, /* no direct sub-draws */
    CALL_SHAPE,    /* instanced, or an index size or primitive the GPU path has no list for */
    CALL_SPAN,     /* a sub-draw's vertices end past 32 bits */
};
static enum call_arguments call_arguments(const struct pipe_draw_info *info,
                                          const struct pipe_draw_indirect_info *indirect,
                                          const struct pipe_draw_start_count_bias *draws,
                                          unsigned n)
{
    if (!info || indirect || (n && !draws))
        return CALL_INDIRECT;
    if (info->start_instance || info->instance_count != 1 ||
        (info->index_size && info->index_size != 1 && info->index_size != 2 &&
         info->index_size != 4) ||
        info->mode > MESA_PRIM_POLYGON)
        return CALL_SHAPE;
    /* Mesa leaves index_bias unset without indices. */
    for (unsigned i = 0; i < n; i++)
        if ((uint64_t)draws[i].start + draws[i].count > UINT_MAX)
            return CALL_SPAN;
    return CALL_TAKEN;
}
void poulsback_context_draw_close(struct poulsback_context *c)
{
    if (!c->open.count)
        return;
    /* The draw enters hooks: they must find nothing open. */
    struct poulsback_open_draw open;
    memcpy(&open, &c->open, offsetof(struct poulsback_open_draw, mode));
    memcpy(open.mode, c->open.mode, open.count * sizeof(open.mode[0]));
    if (open.indexed)
        memcpy(open.bounds, c->open.bounds, open.count * sizeof(open.bounds[0]));
    memcpy(open.draw, c->open.draw, open.count * sizeof(open.draw[0]));
    c->open.count = 0;
    c->open.shift = 0;
    c->open.user = c->open.indexed = false;
    if (!c->error) {
        open_check(c);
        c->refusal = NULL;
        draw_end(c, open.indexed ? indexed_draw(c, &open)
                                 : state_draw(c, &open.info, &open, open.draw, open.count, false));
    }
    if (open.indexed) {
        if (open.user)
            memcpy(c->vb, open.latest, sizeof(c->vb));
        if (open.calls > 1)
            c->user_lone = 0;
        else
            user_lone(c);
    }
    /* drawn, refused or dropped: the binding is the latest vertex-buffer call's again */
    if (open.shift)
        for (unsigned i = 0; i < c->vb_count; i++)
            c->vb[i].buffer_offset = open.vb_offset[i];
}
/* A face Gallium leaves disabled takes face 0's state. */
static bool stencil_writes(const struct pipe_stencil_state *s)
{
    return s->enabled && s->writemask &&
           (s->fail_op != PIPE_STENCIL_OP_KEEP || s->zfail_op != PIPE_STENCIL_OP_KEEP ||
            s->zpass_op != PIPE_STENCIL_OP_KEEP);
}
static void draw(struct pipe_context *p, const struct pipe_draw_info *info, unsigned drawid,
                 const struct pipe_draw_indirect_info *indirect,
                 const struct pipe_draw_start_count_bias *draws, unsigned n);

/* Copies the window's depth into c->fanout_depth. False: the copy failed. */
static bool fanout_depth(struct poulsback_context *c)
{
    struct pipe_context *p = &c->base;
    const struct pipe_resource *depth = c->fanout.zsbuf.texture;
    struct pipe_resource **copy = &c->fanout_depth;
    if (!*copy || (*copy)->format != depth->format || (*copy)->width0 != depth->width0 ||
        (*copy)->height0 != depth->height0) {
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = depth->format,
                                        .width0 = depth->width0,
                                        .height0 = depth->height0,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW};
        pipe_resource_reference(copy, NULL);
        *copy = p->screen->resource_create(p->screen, &t);
    }
    if (!*copy)
        return false;
    struct pipe_blit_info b = {
        .src = {.resource = c->fanout.zsbuf.texture, .format = depth->format},
        .dst = {.resource = *copy, .format = depth->format},
        .mask = util_format_get_mask(depth->format)};
    u_box_2d(0, 0, (int)depth->width0, (int)depth->height0, &b.src.box);
    b.dst.box = b.src.box;
    /* the open frame's own drop is none of the copy's; the copy's shows when its frame is submitted
     */
    poulsback_context_outcome(c, poulsback_context_flush_frame(c), POULSBACK_METRICS_DRAW);
    const unsigned skipped = c->skipped, dropped = c->capacity[CAPACITY_DROP];
    c->blit_refusal = NULL;
    c->fanout_writes = p_atomic_read(poulsback_resource_depth_writes(c->fanout.zsbuf.texture));
    p->blit(p, &b);
    poulsback_context_outcome(c, poulsback_context_flush_frame(c), POULSBACK_METRICS_DRAW);
    return !c->error && !c->blit_refusal && !c->framebuffer_pending && c->skipped == skipped &&
           c->capacity[CAPACITY_DROP] == dropped;
}

/* A narrowed wide stage covers its own draw's vertices only. */
static bool joinable(const struct poulsback_context *c)
{
    return !(c->wide.active && c->wide.narrowed);
}
/* A rectangle larger than the wide stage, once per tile: a fan of its corners clipped to the tile,
 * from interpolated rows in user vertex buffers. The tiles are disjoint: no pixel blends or counts
 * for a query twice. */
static void wide_replay(struct poulsback_context *c)
{
    struct poulsback_wide *w = &c->wide;
    const struct pipe_draw_info fan = {.mode = MESA_PRIM_TRIANGLE_FAN, .instance_count = 1};
    const struct pipe_draw_start_count_bias four = {.count = 4};
    struct pipe_vertex_buffer bound[PB_VERTEX_BUFFERS];
    const struct sgx535_rect *tiles = w->tiles;
    const unsigned count = w->tile_count;
    memcpy(bound, c->vb, sizeof(bound));
    for (unsigned t = 0; t < count && !c->error; t++) {
        const float win[4] = {
            MAX2(w->rect.x0, (float)tiles[t].x0), MAX2(w->rect.y0, (float)tiles[t].y0),
            MIN2(w->rect.x1, (float)tiles[t].x1), MIN2(w->rect.y1, (float)tiles[t].y1)};
        uint32_t used;
        poulsback_vertex_rect_rows(c, &w->rect, &w->viewport, win, w->rows, &used);
        for (unsigned b = 0; b < PB_VERTEX_BUFFERS; b++)
            if (used >> b & 1u)
                c->vb[b] =
                    (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = w->rows[b]};
        w->replay = true;
        w->tile = tiles[t];
        draw(&c->base, &fan, 0, NULL, &four, 1);
        poulsback_context_draw_close(c); /* its rows are read before the next tile's */
        w->replay = false;
        memcpy(c->vb, bound, sizeof(bound));
    }
}
/* A call that joins no open draw. */
static ATTRIBUTE_NOINLINE void draw_apart(struct pipe_context *p, const struct pipe_draw_info *info,
                                          unsigned drawid,
                                          const struct pipe_draw_indirect_info *indirect,
                                          const struct pipe_draw_start_count_bias *draws,
                                          unsigned n, enum call_arguments arguments)
{
    struct poulsback_context *c = (struct poulsback_context *)p;
    unsigned i;
    int e = 0;
    poulsback_context_draw_close(c);
    c->refusal = NULL;
    e = poulsback_context_framebuffer_ready(c);
    if (e) {
        poulsback_context_outcome(c, e, POULSBACK_METRICS_DRAW);
        return;
    }
    if (no_framebuffer(c))
        return;
    if (c->error)
        return;
    if (c->fanout.nr_cbufs > 1) {
        /* GL_FRONT_AND_BACK: the draw once for each of the two targets, the first alone counting
         * for an occlusion query. Both must meet the depth and stencil from before the draw: where
         * it writes them, the first target has a copy. */
        const struct pipe_depth_stencil_alpha_state *z =
            c->bound[DEPTH] ? &c->bound[DEPTH]->u.depth : NULL;
        const bool writes = z && c->fanout.zsbuf.texture &&
                            ((z->depth_enabled && z->depth_writemask) ||
                             stencil_writes(&z->stencil[0]) || stencil_writes(&z->stencil[1]));
        /* only one target takes the stage: a wide drawable's first is bound alone too */
        const bool wide = c->fanout.width > 2048 || c->fanout.height > 2048;
        struct pipe_resource *depth = c->fanout.zsbuf.texture;
        const bool current =
            c->fanout_current &&
            p_atomic_read(poulsback_resource_depth_writes(depth)) == c->fanout_writes;
        if (writes && (wide || (!current && !fanout_depth(c)))) {
            refused(c, wide ? "a depth or stencil write into two colour targets"
                            : "no copy of the depth for a second colour target");
            skip(c, POULSBACK_METRICS_DRAW);
            return;
        }
        struct pipe_framebuffer_state all = c->fanout, one;
        const bool query_paused = c->query_paused;
        const unsigned skipped = c->skipped, dropped = c->capacity[CAPACITY_DROP];
        memset(&c->fanout, 0, sizeof(c->fanout));
        for (unsigned t = 0; t < all.nr_cbufs && !c->error; t++) {
            if (t || wide || writes) {
                poulsback_surface_fanout_target(&all, t, &one);
                if (writes && !t)
                    one.zsbuf.texture = c->fanout_depth;
                p->set_framebuffer_state(p, &one);
                c->query_paused = t ? true : query_paused;
            }
            draw(p, info, drawid, indirect, draws, n);
            poulsback_context_draw_close(c); /* within this target's query state */
        }
        c->query_paused = query_paused;
        p->set_framebuffer_state(p, &all); /* submits the last target's frame */
        /* both passes wrote the same values, unless one is missing */
        c->fanout_current =
            c->fanout_depth && (writes ? !c->framebuffer_pending && c->skipped == skipped &&
                                             c->capacity[CAPACITY_DROP] == dropped
                                       : current);
        util_unreference_framebuffer_state(&all);
        return;
    }
    if (arguments == CALL_INDIRECT) {
        refused(c, "an indirect draw");
        skip(c, POULSBACK_METRICS_DRAW);
        return;
    }
    const bool depth_copy = poulsback_context_depth_copy_draw(c, info, draws, n);
    /* A call of empty sub-draws needs no bound state. gl_DrawID is not advertised. */
    (void)drawid;
    for (i = 0; i < n && !draws[i].count; i++) {
    }
    if (!info->instance_count || i == n)
        return;
    if (arguments == CALL_SHAPE) {
        refused(c, "instancing, or a primitive other than points, lines or triangles");
        skip(c, POULSBACK_METRICS_DRAW);
        return;
    }
    if (arguments == CALL_SPAN) {
        e = refuse(c, -EINVAL);
        goto done;
    }
    /* After the empty and refused calls: the stage follows the vertices of a draw with work. */
    if (c->wide.active && (e = poulsback_context_wide_draw(c, info, draws, n))) {
        if (e == POULSBACK_WIDE_REPLAY)
            wide_replay(c);
        else
            poulsback_context_outcome(c, e, POULSBACK_METRICS_DRAW);
        return;
    }
    if (!c->bound[VS] || !c->bound[VS]->u.vs.gpu || !c->bound[FS] ||
        (!c->bound[FS]->u.fs.backend && !c->bound[FS]->u.fs.folds)) {
        e = unbacked_draw(c);
        goto done;
    }
    if (open_start(c, info, draws, n, depth_copy))
        return;
    e = state_draw(c, info, NULL, draws, n, depth_copy);
done:
    draw_end(c, e);
}
/* Not ctx(p): a call may join the open draw. draw_apart() is not inlined: each call that joins
 * would pay for its frame and registers. */
static void draw(struct pipe_context *p, const struct pipe_draw_info *info, unsigned drawid,
                 const struct pipe_draw_indirect_info *indirect,
                 const struct pipe_draw_start_count_bias *draws, unsigned n)
{
    struct poulsback_context *c = (struct poulsback_context *)p;
    const enum call_arguments arguments = call_arguments(info, indirect, draws, n);
    if (c->open.count && arguments == CALL_TAKEN && joinable(c) && open_join(c, info, draws, n))
        return;
    draw_apart(p, info, drawid, indirect, draws, n, arguments);
}
static void flush(struct pipe_context *p, struct pipe_fence_handle **f, unsigned flags)
{
    struct poulsback_context *c = ctx(p);
    int e;
    const uint64_t written = poulsback_metrics_clock();
    /* after a flush another context may write the window's depth */
    c->fanout_current = false;
    if (!c->fanout.nr_cbufs)
        pipe_resource_reference(&c->fanout_depth, NULL);
    /* a fence or swap after a clear follows it */
    e = poulsback_context_pending_commit(c, NULL);
    if (e && !poulsback_context_capacity(e) && e != -EOPNOTSUPP)
        fail(c, e);
    c->swap_flush = (flags & PIPE_FLUSH_END_OF_FRAME) != 0;
    c->swap_depth.covers = (flags & PIPE_FLUSH_POULSBACK_WHOLE_SCREEN) != 0;
    e = poulsback_context_flush_frame(c);
    /* A fence covers a frame that a refusal kept open: it is submitted or dropped now. It can be
     * kept twice, before its SUBMIT and at it. */
    for (unsigned kept = 0; kept < 2 && f && c->frame && poulsback_context_capacity(e); kept++)
        e = poulsback_context_flush_frame(c);
    if (c->swap_flush)
        poulsback_context_swapped(c);
    c->swap_flush = false;
    if (flags & PIPE_FLUSH_END_OF_FRAME)
        poulsback_context_picture_ended(c);
    poulsback_metrics_elapsed(POULSBACK_METRICS_NS_FRAME_WRITER, written);
    if (e && !poulsback_context_capacity(e))
        fail(c, e);
    e = poulsback_context_colour_copy_store(c);
    if (e && c->colour_copy.held)
        fail(c, e);
    /* a store refused for capacity earlier stays pending and is tried again */
    e = poulsback_context_wide_store(c);
    if (e && !poulsback_context_capacity(e))
        fail(c, e);
    /* After a flush another context may draw into the drawable: the next frame that loads colour
     * loads it again. A pending store keeps the newest pixels on the stage. */
    if (!c->wide.pending)
        c->wide.loaded = false;
    poulsback_context_wide_trim(c);
    e = poulsback_ws_render_reap(c->render);
    if (e && e != -EBUSY)
        fail(c, e);
    poulsback_ws_render_witnesses_done(c->render);
    e = poulsback_ws_render_error(c->render);
    if (e)
        fail(c, e);
    /* A failed or still pending operation answers with the failed fence, never with the last job's;
     * before the first job the answer is signalled, never NULL. Both are preallocated. The failed
     * fence is finished at once, so unless the context stopped, its jobs end first: a program may
     * write over what they read. */
    if (f) {
        struct pipe_fence_handle *out = c->last_fence ? c->last_fence : c->signalled_fence;
        if (c->error || c->slice || c->depth_mip.active || c->colour_copy.written ||
            c->wide.pending || c->wide.fill.fills) {
            if (!c->error && c->last_fence)
                (void)p->screen->fence_finish(p->screen, NULL, c->last_fence, OS_TIMEOUT_INFINITE);
            out = c->failed_fence;
        }
        p->screen->fence_reference(p->screen, f, out);
    }
    if ((flags & PIPE_FLUSH_END_OF_FRAME) && poulsback_metrics_on())
        poulsback_metrics_swap(p->screen);
}
static void destroy(struct pipe_context *p)
{
    struct poulsback_context *c = ctx(p);
    unsigned i;
    int e;
    /* the work below may still skip, and the application may have freed its callback's data; what
     * Mesa released through the context before this call could still report */
    u_default_set_debug_callback(p, NULL);
    /* held clears reach their targets, which may outlive the context */
    e = poulsback_context_pending_commit(c, NULL);
    if (e)
        fprintf(stderr, "poulsback: held clear not rendered at context destroy (%d)\n", e);
    poulsback_context_pending_release(c);
    e = poulsback_context_flush_frame(c);
    /* A context that stopped, before or in this flush, submits no frame: nothing of its last one is
     * queued, and it goes with the context. A job whose outcome is unknown holds the render, which
     * keeps everything. */
    if (c->error && !poulsback_ws_render_error(c->render)) {
        poulsback_ws_render_discard(c->render);
        poulsback_context_frame_closed(c);
        e = poulsback_context_flush_frame(c);
    }
    /* A frame refused for capacity queued nothing: it is dropped by name. Its slice is cancelled
     * when no part was published, else resolved from its published parts; a resolve refused for
     * capacity gives the slice up. A held slice, or a part whose publication is unknown, keeps the
     * context (docs/internals/mesa/frames.md#slices-at-context-destroy). */
    if (poulsback_context_capacity(e)) {
        if (c->frame)
            poulsback_context_frame_dropped(c, e);
        poulsback_ws_render_discard(c->render);
        poulsback_context_frame_closed(c);
        e = 0;
    }
    poulsback_context_chain_given_up(c);
    if (!e) {
        e = poulsback_context_colour_copy_store(c);
        if (e && !c->colour_copy.held) {
            /* A refused store published nothing, and no later flush can retry it. */
            const int release =
                c->colour_copy.leased
                    ? poulsback_resource_stage_end(c->colour_copy.surface.texture, p, false)
                    : 0;
            if (release) {
                fprintf(stderr,
                        "poulsback: colour copy store failed (%d), lease release failed (%d)\n", e,
                        release);
                poulsback_context_colour_copy_hold(c, e);
            } else {
                fprintf(stderr, "poulsback: colour copy dropped with its context (%d)\n", e);
                c->colour_copy.leased = c->colour_copy.written = c->colour_copy.loaded = false;
                e = 0;
            }
        }
    }
    /* nor can one retry a wide store */
    if (!e && !c->error && poulsback_context_wide_store(c)) {
        fprintf(stderr, "poulsback: wide stage store dropped with its context\n");
        c->wide.pending = false;
        c->wide.fill.fills = 0;
    }
    if (!e)
        e = poulsback_context_slice_resolve(c);
    const bool stopped = e && e == c->error && !c->frame;
    if (c->slice && (poulsback_context_capacity(e) || stopped)) {
        const int refusal = e;
        e = poulsback_context_slice_destroy(c);
        if (!e) {
            c->capacity[CAPACITY_DROP]++;
            fprintf(stderr, "poulsback: slice dropped with its context (%d): %s\n", refusal,
                    stopped ? "the context stopped" : "no room");
        }
    }
    if (e) {
        fail(c, e);
        return;
    }
    poulsback_metrics_sample(p->screen);
    if (c->capacity[CAPACITY_RECLAIM] || c->capacity[CAPACITY_SPLIT] ||
        c->capacity[CAPACITY_SKIP] || c->capacity[CAPACITY_DROP] || c->capacity[CAPACITY_LOOP])
        fprintf(stderr,
                "poulsback: capacity: %u reclaims, %u splits, %u skipped, %u frames dropped, "
                "%u loop-budget jobs\n",
                c->capacity[CAPACITY_RECLAIM], c->capacity[CAPACITY_SPLIT],
                c->capacity[CAPACITY_SKIP], c->capacity[CAPACITY_DROP], c->capacity[CAPACITY_LOOP]);
    if (c->blitter)
        util_blitter_destroy(c->blitter), c->blitter = NULL;
    poulsback_context_query_destroy(c);
    /* From here on a failure keeps the whole context graph: the GPU or a HOLD may still use it. */
    e = poulsback_sampler_bank_close(c->samplers);
    if (e) {
        fail(c, e);
        return;
    }
    e = poulsback_ws_render_destroy(c->render);
    if (e) {
        fail(c, e);
        return;
    }
    e = poulsback_sampler_bank_destroy(c->samplers);
    if (e) {
        fail(c, e);
        return;
    }
    c->samplers = NULL;
    poulsback_context_bind_state(c, NULL, VS);
    poulsback_context_bind_state(c, NULL, FS);
    poulsback_context_bind_state(c, NULL, ELEMENTS);
    list_for_each_entry_safe(struct state, s, &c->states, link) if (s->kind == VS || s->kind == FS)
    {
        s->caller = false;
        poulsback_context_release_state(c, s);
    }
    /* stream_uploader and const_uploader are one object, released only after the render's
     * teardown, as row_uploader is (free_context). */
    u_upload_destroy(p->stream_uploader);
    p->stream_uploader = p->const_uploader = NULL;
    for (i = 0; i < PB_VERTEX_BUFFERS; i++)
        free(c->open.row[i]);
    free(c->open.index);
    free(c->index_scratch);
    poulsback_vertex_flat_release(c->flat);
    free(c->flat);
    for (i = 0; i < STATE_KINDS; i++)
        if (c->bound[i]) {
            struct state *s = c->bound[i];
            c->bound[i] = NULL;
            poulsback_context_release_state(c, s);
        }
    list_for_each_entry_safe(struct state, s, &c->states, link)
    {
        s->caller = false;
        poulsback_context_release_state(c, s);
    }
    pipe_resource_reference(&c->scene_target, NULL);
    pipe_resource_reference(&c->stipple.texture, NULL);
    pipe_resource_reference(&c->depth_only_sink, NULL);
    pipe_resource_reference(&c->scene_depth_target, NULL);
    pipe_resource_reference(&c->depth_mip.canonical, NULL);
    pipe_resource_reference(&c->depth_mip.native, NULL);
    pipe_resource_reference(&c->fanout_depth, NULL);
    pipe_resource_reference(&c->colour_copy.surface.texture, NULL);
    pipe_resource_reference(&c->colour_copy.image, NULL);
    poulsback_context_wide_release(c);
    pipe_resource_reference(&c->read_stage, NULL);
    poulsback_context_textures_release(c);
    poulsback_context_texture_units_release(c);
    poulsback_fragment_destroy(c->load_fragment);
    util_unreference_framebuffer_state(&c->fb);
    util_unreference_framebuffer_state(&c->bound_fb);
    util_unreference_framebuffer_state(&c->pending_fb);
    util_unreference_framebuffer_state(&c->fanout);
    for (i = 0; i < c->vb_count; i++)
        if (!c->vb[i].is_user_buffer)
            pipe_resource_reference(&c->vb[i].buffer.resource, NULL);
    for (i = 0; i < 2; i++)
        free(c->constant[i].data);
    p->screen->fence_reference(p->screen, &c->last_fence, NULL);
    free_context(c);
}
/* A context that was not made, and why, for the screen's message. */
static struct pipe_context *not_created(struct poulsback_context *c, int e)
{
    if (c) {
        if (c->render)
            poulsback_ws_render_destroy(c->render);
        if (c->base.stream_uploader)
            u_upload_destroy(c->base.stream_uploader);
        free_context(c);
    }
    errno = -e;
    return NULL;
}
struct pipe_context *poulsback_context_create(struct pipe_screen *s, void *priv, unsigned flags)
{
    struct poulsback_context *c;
    int e;
    /* Robust access: a draw reads a buffer inside its bytes or is skipped by name, its indices are
     * a copy made before their range is read, its constants a copy made at the binding. Losing
     * the context on a reset is st/mesa's part, through the reset hooks. */
    if (!s || !s->fence_reference || !s->fence_finish ||
        (flags & ~(unsigned)(PIPE_CONTEXT_DEBUG | PIPE_CONTEXT_LOSE_CONTEXT_ON_RESET |
                             PIPE_CONTEXT_ROBUST_BUFFER_ACCESS)))
        return not_created(NULL, -EINVAL);
    c = calloc(1, sizeof(*c));
    if (!c)
        return not_created(NULL, -ENOMEM);
    list_inithead(&c->states);
    poulsback_lost_view_init(&c->lost);
    c->base.screen = s;
    c->base.priv = priv;
    c->buffers_in_parts = poulsback_resource_buffers_in_parts(s);
    c->failed_fence = poulsback_fence_create_failed(-EIO);
    c->signalled_fence = poulsback_fence_create_signalled();
    if (!c->failed_fence || !c->signalled_fence)
        return not_created(c, -ENOMEM);
    c->sample_mask = UINT_MAX;
    c->moves.picture = 1;
    c->robust_access = flags & PIPE_CONTEXT_ROBUST_BUFFER_ACCESS;
    c->base.stream_uploader = u_upload_create_default(&c->base);
    if (!c->base.stream_uploader)
        return not_created(c, -ENOMEM);
    c->base.const_uploader = c->base.stream_uploader;
    c->row_uploader = u_upload_create(&c->base, POULSBACK_ROW_UPLOADER_BYTES,
                                      PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_STREAM, 0);
    e = c->row_uploader ? poulsback_resource_render_create(s, &c->render) : -ENOMEM;
    if (e)
        return not_created(c, e);
    c->core = poulsback_resource_core(s);
    u_index_init();
    e = poulsback_sampler_bank_create(&c->base, &c->samplers);
    if (e)
        return not_created(c, e);
    poulsback_metrics_bind(c->base.screen, true);
    c->base.destroy = destroy;
    c->base.draw_vbo = draw;
    c->base.flush = flush;
    poulsback_context_swap_depth_init(c);
    poulsback_context_frame_init(c);
    poulsback_context_state_init(c);
    return &c->base;
}
