// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The context's bound state: CSO objects, shaders, buffers, samplers and
 * views, the small setters, and the resource and blit hooks. */
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_texture.h"
#include "sgx535_fs_nir.h"
#include "sgx535_texture_layout.h"
#include "sgx_frame_core.h"
#include "nir_builder.h"
#include "util/u_blitter.h"
#include "util/u_debug_cb.h"
#include "util/u_transfer.h"

/* Gallium passes a context only the CSOs it created (shareable_shaders is off), so the owner tag
 * admits the cast. */
static struct state *find(struct poulsback_context *c, void *p, enum state_kind k)
{
    struct state *s = p;
    if (!s || s->owner != c || s->kind != k)
        return NULL;
    if (POULSBACK_SELFCHECK) {
        bool listed = false;
        list_for_each_entry(struct state, it, &c->states, link) listed |= it == s;
        if (!listed)
            return NULL;
    }
    return s;
}
/* Before any submission and with the bound state intact, so the context goes on. */
static void state_no_memory(const char *what)
{
    fprintf(stderr, "poulsback: %s: no host memory\n", what);
}
static struct state *allocate(struct poulsback_context *c, enum state_kind k)
{
    struct state *s = calloc(1, sizeof(*s));
    if (!s) {
        state_no_memory("a state object");
        return NULL;
    }
    s->owner = c;
    s->kind = k;
    s->refs = 1;
    s->caller = true;
    s->made = ++c->states_made;
    list_add(&s->link, &c->states);
    return s;
}
void poulsback_context_release_state(struct poulsback_context *c, struct state *s)
{
    if (!s || --s->refs)
        return;
    if (s->kind == VS) {
        ralloc_free(s->u.vs.nir);
        poulsback_vertex_shader_destroy(s->u.vs.gpu);
        poulsback_vertex_shader_destroy(s->u.vs.split);
    }
    if (s->kind == FS) {
        ralloc_free(s->u.fs.nir);
        poulsback_fragment_destroy(s->u.fs.backend);
        poulsback_fragment_destroy(s->u.fs.stipple[0].fragment);
        poulsback_fragment_destroy(s->u.fs.stipple[1].fragment);
        poulsback_fragment_destroy(s->u.fs.sprite);
        for (unsigned i = 0; i < 4u; i++)
            poulsback_fragment_destroy(s->u.fs.unproj[i].fragment);
        poulsback_fragment_destroy(s->u.fs.unguarded);
        for (unsigned i = 0; i < ROOMS; i++)
            poulsback_fragment_destroy(s->u.fs.room[i].other);
        for (unsigned i = 0; i < POULSBACK_FOLD_SLOTS; i++) {
            poulsback_fragment_destroy(s->u.fs.fold_slot[i].fragment);
            poulsback_fragment_destroy(s->u.fs.fold_slot[i].room.other);
        }
        for (unsigned i = 0; i < 2u; i++)
            poulsback_fragment_destroy(s->u.fs.twin[i].fragment);
    }
    list_del(&s->link);
    free(s);
    c->state_serial++; /* struct poulsback_packed names objects by address */
}
static void keep_vertex_unorm(struct poulsback_context *c)
{
    const struct state *vs = c->bound[VS], *ve = c->bound[ELEMENTS];
    c->vertex_unorm = vs && ve ? poulsback_vertex_shader_passed(vs->u.vs.gpu, ve->u.ve.unorm8) : 0;
}
void poulsback_context_bind_state(struct poulsback_context *c, void *p, enum state_kind k)
{
    struct state *s = p ? find(c, p, k) : NULL, *old = c->bound[k];
    if (p && (!s || !s->caller)) {
        fail(c, -EINVAL);
        return;
    }
    if (s)
        ++s->refs;
    c->bound[k] = s;
    c->state_serial++;
    c->object_serial += k == RASTER || k == BLEND || k == DEPTH;
    if (k == VS || k == FS || k == ELEMENTS)
        c->unproj_known = false;
    if (k == VS || k == ELEMENTS)
        keep_vertex_unorm(c);
    poulsback_context_release_state(c, old);
}
static void remove_state(struct pipe_context *p, void *data, enum state_kind k)
{
    struct poulsback_context *c = ctx(p);
    struct state *s = find(c, data, k);
    if (!s || !s->caller) {
        fail(c, -EINVAL);
        return;
    }
    s->caller = false;
    poulsback_context_release_state(c, s);
}
#define BIND_DELETE(name, kind)                                                                    \
    static void bind_##name(struct pipe_context *p, void *s)                                       \
    {                                                                                              \
        poulsback_context_bind_state(ctx(p), s, kind);                                             \
    }                                                                                              \
    static void delete_##name(struct pipe_context *p, void *s)                                     \
    {                                                                                              \
        remove_state(p, s, kind);                                                                  \
    }
#define RAW_STATE(name, kind, type, member)                                                        \
    static void *create_##name(struct pipe_context *p, const type *v)                              \
    {                                                                                              \
        struct state *s;                                                                           \
        if (!v) {                                                                                  \
            fail(ctx(p), -EINVAL);                                                                 \
            return NULL;                                                                           \
        }                                                                                          \
        s = allocate(ctx(p), kind);                                                                \
        if (s)                                                                                     \
            s->u.member = *v;                                                                      \
        return s;                                                                                  \
    }                                                                                              \
    BIND_DELETE(name, kind)
RAW_STATE(raster, RASTER, struct pipe_rasterizer_state, raster)
/* A smooth point is a sprite with a unit of its own and a size one pixel larger, a square that holds
 * every pixel the disc touches (docs/internals/mesa/draw-state.md#smooth-points). */
static void *create_rasterizer(struct pipe_context *p, const struct pipe_rasterizer_state *v)
{
    struct state *s = create_raster(p, v);
    if (s) {
        struct pipe_rasterizer_state *r = &s->u.raster;
        if (r->point_smooth)
            r->sprite_coord_enable = POULSBACK_SMOOTH_POINT;
        r->point_quad_rasterization |= r->point_smooth;
        if (r->point_size_per_vertex) /* the greatest */
            r->point_size = POULSBACK_POINT_SIZE_MAX;
        r->point_size += r->point_smooth;
    }
    return s;
}
RAW_STATE(blend, BLEND, struct pipe_blend_state, blend)
RAW_STATE(depth, DEPTH, struct pipe_depth_stencil_alpha_state, depth)
static void *create_elements(struct pipe_context *p, unsigned count,
                             const struct pipe_vertex_element *e)
{
    struct state *s;
    unsigned i;
    /* st binds no elements for a vertex shader that reads no input
     * (poulsback_vertex_elements_prepare). */
    if (count > PIPE_MAX_ATTRIBS || (count && !e)) {
        fail(ctx(p), -EINVAL);
        return NULL;
    }
    for (i = 0; i < count; i++)
        if (e[i].vertex_buffer_index >= PB_VERTEX_BUFFERS || e[i].instance_divisor ||
            e[i].dual_slot) {
            fail(ctx(p), -EOPNOTSUPP);
            return NULL;
        }
    s = allocate(ctx(p), ELEMENTS);
    if (s) {
        s->u.ve.count = count;
        if (count)
            memcpy(s->u.ve.element, e, count * sizeof(*e));
        for (i = 0; i < count; i++) {
            s->u.ve.components[i] = poulsback_vertex_element(e[i].src_format);
            s->u.ve.bytes[i] = (uint8_t)util_format_get_blocksize(e[i].src_format);
            if (e[i].src_format == PIPE_FORMAT_R8G8B8A8_UNORM ||
                e[i].src_format == PIPE_FORMAT_B8G8R8A8_UNORM)
                s->u.ve.unorm8 |= 1u << i;
        }
    }
    return s;
}
BIND_DELETE(elements, ELEMENTS)
/* Gallium's utility shaders come as TGSI. */
static const struct pipe_shader_state *as_nir(struct pipe_context *p,
                                              const struct pipe_shader_state *v,
                                              struct pipe_shader_state *converted)
{
    if (!v || v->type != PIPE_SHADER_IR_TGSI || !v->tokens || v->stream_output.num_outputs)
        return v;
    *converted = (struct pipe_shader_state){
        .type = PIPE_SHADER_IR_NIR, .ir.nir = poulsback_nir_from_tgsi(v->tokens, p->screen)};
    return converted->ir.nir ? converted : v;
}
/* Frees the NIR it was handed. */
static void *refuse_shader(struct poulsback_context *c, const struct pipe_shader_state *v)
{
    if (v && v->type == PIPE_SHADER_IR_NIR)
        ralloc_free(v->ir.nir);
    fail(c, -EOPNOTSUPP);
    return NULL;
}
/* A program refused for a resource limit (poulsback_link_limit) fails its link, as GL 2.1 2.15.2
 * and GLSL ES 1.00 Appendix A 7 allow. Any other refusal links as a CSO whose draws are skipped: a
 * client that treats a failed link as fatal keeps running. linker_error takes the message as a
 * format, so no '%'. False, the state kept: no memory for it. */
static bool refuse_link(struct poulsback_context *c, struct state *s,
                        const struct pipe_shader_state *caller, const char *stage,
                        const char *reason)
{
    char message[192];
    snprintf(message, sizeof(message), "poulsback: %s program cannot run on the GPU: %s", stage,
             reason ? reason : "shader");
    for (char *at = message; *at; at++)
        *at = *at == '%' ? ' ' : *at;
    char *copy = strdup(message);
    if (!copy)
        return false;
    ((struct pipe_shader_state *)caller)->error_message = copy;
    poulsback_context_release_state(c, s);
    return true;
}
static void *create_vs(struct pipe_context *p, const struct pipe_shader_state *v)
{
    const struct pipe_shader_state *caller = v;
    struct pipe_shader_state converted;
    struct state *s;
    v = as_nir(p, v, &converted);
    if (!v || (v->type != PIPE_SHADER_IR_NIR && v->type != PIPE_SHADER_IR_TGSI) ||
        v->stream_output.num_outputs)
        return refuse_shader(ctx(p), v);
    s = allocate(ctx(p), VS);
    if (v->type == PIPE_SHADER_IR_NIR) {
        /* A refused program has no other form: its draws are skipped. */
        if (s) {
            const char *refusal;
            /* The hardware draws any size it is given: every gl_PointSize store is clamped to the
             * advertised range. */
            if (v->ir.nir->info.outputs_written & VARYING_BIT_PSIZ)
                NIR_PASS(_, v->ir.nir, nir_lower_point_size, POULSBACK_POINT_SIZE_MIN,
                         POULSBACK_POINT_SIZE_MAX);
            s->u.vs.gpu = poulsback_vertex_shader_create(ctx(p)->core, v->ir.nir, &refusal);
            if (!s->u.vs.gpu) {
                snprintf(s->u.vs.refusal, sizeof(s->u.vs.refusal),
                         "a vertex program the GPU path refused: %s", refusal ? refusal : "shader");
                if (poulsback_trace_on()) {
                    POULSBACK_TRACE("vs: refused, its draws are skipped: %s\n", refusal);
                    nir_print_shader(v->ir.nir, stderr);
                }
            } else if (caller->report_compile_error) {
                refusal = poulsback_vertex_shader_trial(s->u.vs.gpu);
                if (refusal) {
                    poulsback_vertex_shader_destroy(s->u.vs.gpu);
                    s->u.vs.gpu = NULL;
                }
            }
            /* GMA 500 draws vertices of any size GL reaches; for GMA 600 only 44 dwords are known
             * to be right. */
            if (s->u.vs.gpu && !poulsback_gma500(p->screen))
                poulsback_vertex_shader_limit_outputs(s->u.vs.gpu, 44);
            if (!s->u.vs.gpu && caller->report_compile_error && poulsback_link_limit(refusal) &&
                refuse_link(ctx(p), s, caller, "vertex", refusal)) {
                ralloc_free(v->ir.nir);
                return NULL;
            }
            if (!s->u.vs.gpu && !s->u.vs.refusal[0])
                snprintf(s->u.vs.refusal, sizeof(s->u.vs.refusal),
                         "a vertex program the GPU path refused: %s", refusal ? refusal : "shader");
        }
        if (s && s->u.vs.gpu && poulsback_vertex_shader_shared_inputs(s->u.vs.gpu))
            s->u.vs.nir = v->ir.nir;
        else
            ralloc_free(v->ir.nir);
    }
    return s;
}
BIND_DELETE(vs, VS)
static void *create_fs(struct pipe_context *p, const struct pipe_shader_state *v)
{
    const struct pipe_shader_state *caller = v;
    struct poulsback_context *c = ctx(p);
    struct pipe_shader_state converted;
    struct state *s;
    v = as_nir(p, v, &converted);
    if (!v || v->type != PIPE_SHADER_IR_NIR || !v->ir.nir || v->stream_output.num_outputs)
        return refuse_shader(c, v);
    s = allocate(c, FS);
    if (!s) {
        ralloc_free(v->ir.nir);
        return NULL;
    }
    s->u.fs.nir = v->ir.nir;
    /* The state owns the NIR from here; finalizing it twice is harmless. */
    poulsback_nir_finalize_fragment(s->u.fs.nir);
    s->u.fs.sprite_units = poulsback_nir_sprite_units(s->u.fs.nir);
    {
        const char *refusal;
        s->u.fs.backend = poulsback_fragment_create(c->core, s->u.fs.nir, &refusal);
        if (!s->u.fs.backend && caller->report_compile_error && poulsback_link_limit(refusal) &&
            refuse_link(c, s, caller, "fragment", refusal)) /* frees the NIR */
            return NULL;
        if (!s->u.fs.backend) {
            s->u.fs.refused = true;
            snprintf(s->u.fs.refusal, sizeof(s->u.fs.refusal), "%s", refusal);
            /* with its uniforms' values it may draw (docs/internals/mesa/draw-state.md
             * #programs-refused-at-their-creation) */
            s->u.fs.folds = (uint8_t)sgx535_fs_nir_fold_candidates(s->u.fs.nir, s->u.fs.fold);
            if (s->u.fs.folds)
                POULSBACK_TRACE("fs: refused before its uniforms are known: %s\n", refusal);
            else {
                poulsback_metrics_skipped(POULSBACK_METRICS_PROGRAM, refusal);
                fprintf(stderr, "poulsback: fragment program refused: %s\n", refusal);
            }
        } else {
            s->u.fs.guarded = poulsback_fragment_guarded(s->u.fs.backend);
            s->u.fs.proj_mask = poulsback_nir_proj_tex_mask(s->u.fs.nir);
            s->u.fs.folds =
                (uint8_t)poulsback_fragment_folds(s->u.fs.backend, s->u.fs.nir, s->u.fs.fold);
        }
    }
    return s;
}
BIND_DELETE(fs, FS)
uint32_t poulsback_context_vertex_stride(const struct state *ve, unsigned i)
{
    uint32_t stride = 0;
    bool read = false;
    for (unsigned e = 0; ve && e < ve->u.ve.count; e++) {
        const struct pipe_vertex_element *a = &ve->u.ve.element[e];
        if (a->vertex_buffer_index != i)
            continue;
        if (read && stride != a->src_stride)
            return UINT32_MAX;
        read = true, stride = a->src_stride;
    }
    return stride;
}
/* Whether the open calls take this vertex-buffer call: the same buffers, each moved on by the same
 * whole number of its strides (one of stride 0 not at all). They keep the binding they opened with;
 * later calls start that many vertices on. Open user-pointer calls take any call of as many user
 * pointers. */
static bool vertex_buffers_taken(struct poulsback_context *c, unsigned n,
                                 const struct pipe_vertex_buffer *v)
{
    struct poulsback_open_draw *o = &c->open;
    if (!o->count)
        return false;
    enum poulsback_metrics_open why = POULSBACK_METRICS_OPEN_VB_BUFFERS;
    uint64_t k = 0;
    bool moved = false;
    if (n != c->vb_count || n > PB_VERTEX_BUFFERS || (n && !v))
        goto ended;
    if (o->user) { /* the next calls' rows are copied from the latest user pointers */
        for (unsigned i = 0; i < n; i++)
            if (!v[i].is_user_buffer)
                goto ended;
        memcpy(o->latest, v, n * sizeof(*v));
        poulsback_metrics_open(POULSBACK_METRICS_OPEN_VB_ABSORBED);
        return true;
    }
    for (unsigned i = 0; i < n; i++) {
        why = POULSBACK_METRICS_OPEN_VB_BUFFERS;
        if (v[i].is_user_buffer || c->vb[i].is_user_buffer ||
            v[i].buffer.resource != c->vb[i].buffer.resource)
            goto ended;
        const uint64_t latest = o->shift ? o->vb_offset[i] : c->vb[i].buffer_offset;
        const uint32_t stride = poulsback_context_vertex_stride(c->bound[ELEMENTS], i);
        why = POULSBACK_METRICS_OPEN_VB_BACK;
        if (v[i].buffer_offset < latest)
            goto ended;
        const uint64_t delta = v[i].buffer_offset - latest;
        why = POULSBACK_METRICS_OPEN_VB_STRIDE;
        if (stride == UINT32_MAX || (!stride && delta) || (stride && delta % stride) ||
            (stride && moved && delta / stride != k))
            goto ended;
        if (stride)
            k = delta / stride, moved = true;
    }
    why = POULSBACK_METRICS_OPEN_VB_SPAN;
    if (k > UINT_MAX - o->shift)
        goto ended;
    if (k) {
        o->shift += (unsigned)k;
        for (unsigned i = 0; i < n; i++)
            o->vb_offset[i] = v[i].buffer_offset;
    }
    poulsback_metrics_open(POULSBACK_METRICS_OPEN_VB_ABSORBED);
    return true;
ended:
    poulsback_metrics_open(why);
    return false;
}
static void vertex_buffers(struct pipe_context *p, unsigned n, const struct pipe_vertex_buffer *v)
{
    if (vertex_buffers_taken((struct poulsback_context *)p, n, v))
        return;
    struct poulsback_context *c = ctx(p);
    unsigned i;
    struct pipe_vertex_buffer next[PB_VERTEX_BUFFERS] = {0};
    if (n > PB_VERTEX_BUFFERS || (n && !v)) {
        fail(c, -EINVAL);
        return;
    }
    /* The caller may pass a reference only a bound slot holds: take every new one before dropping
     * an old one. */
    for (i = 0; i < n; i++) {
        struct pipe_resource *new_ref = NULL;
        next[i] = v[i];
        if (!next[i].is_user_buffer) {
            pipe_resource_reference(&new_ref, next[i].buffer.resource);
            next[i].buffer.resource = new_ref;
        }
    }
    for (i = 0; i < PB_VERTEX_BUFFERS; i++) {
        if (!c->vb[i].is_user_buffer)
            pipe_resource_reference(&c->vb[i].buffer.resource, NULL);
        c->vb[i] = next[i];
    }
    c->vb_count = n;
}
/* Read before ctx, so an unchanged call ends no open calls. */
static bool constants_unchanged(const struct poulsback_context *c, mesa_shader_stage stage,
                                uint index, const struct pipe_constant_buffer *b)
{
    const unsigned k = stage == MESA_SHADER_VERTEX ? 0 : 1, bytes = b ? b->buffer_size : 0;
    if ((stage != MESA_SHADER_VERTEX && stage != MESA_SHADER_FRAGMENT) || index ||
        bytes > POULSBACK_VERTEX_UNIFORM_BYTES || (bytes & 3u) || (b && b->buffer) ||
        c->constant[k].lost || c->constant[k].bytes != bytes)
        return false;
    if (!bytes)
        return true;
    if (!b->user_buffer || (uintptr_t)b->user_buffer > UINTPTR_MAX - b->buffer_offset ||
        (uintptr_t)b->user_buffer + b->buffer_offset > UINTPTR_MAX - (bytes - 1u))
        return false;
    return !memcmp(c->constant[k].data, (const uint8_t *)b->user_buffer + b->buffer_offset, bytes);
}
/* The stage's draws are refused until an update succeeds, rather than drawn with the old
 * uniforms. */
static void constants_lost(struct poulsback_context *c, unsigned k)
{
    c->constant[k].lost = true;
    c->state_serial++; /* state_supported caches its answer per serial */
    state_no_memory("a constant update");
}
static void kept(const struct poulsback_context *c)
{
    if (c->open.count)
        poulsback_metrics_open(POULSBACK_METRICS_OPEN_KEPT);
}
/* User memory alone: the screen reports no preference for buffers in slot 0, its only one. */
static void constants(struct pipe_context *p, mesa_shader_stage stage, uint index,
                      const struct pipe_constant_buffer *b)
{
    if (constants_unchanged((struct poulsback_context *)p, stage, index, b)) {
        kept((struct poulsback_context *)p);
        return;
    }
    struct poulsback_context *c = ctx(p);
    uint8_t *copy = NULL;
    unsigned k = stage == MESA_SHADER_VERTEX ? 0 : 1, bytes = b ? b->buffer_size : 0;
    if (!b && index) /* unbinding a slot this context never binds */
        return;
    if ((stage != MESA_SHADER_VERTEX && stage != MESA_SHADER_FRAGMENT) || index ||
        bytes > POULSBACK_VERTEX_UNIFORM_BYTES || (bytes & 3u) || (b && b->buffer)) {
        fail(c, -EOPNOTSUPP);
        return;
    }
    if (bytes && (!b->user_buffer || (uintptr_t)b->user_buffer > UINTPTR_MAX - b->buffer_offset ||
                  (uintptr_t)b->user_buffer + b->buffer_offset > UINTPTR_MAX - (bytes - 1u))) {
        fail(c, -EINVAL);
        return;
    }
    if (bytes) {
        if (c->constant[k].bytes == bytes) { /* the replaced copy's memory again */
            copy = c->constant[k].data;
            c->constant[k].data = NULL;
        } else if (!(copy = malloc(bytes))) {
            constants_lost(c, k);
            return;
        }
        memcpy(copy, (const void *)((uintptr_t)b->user_buffer + b->buffer_offset), bytes);
    }
    free(c->constant[k].data);
    c->constant[k].data = copy;
    c->constant[k].serial++;
    if (c->constant[k].lost)
        c->constant[k].lost = false, c->state_serial++;
    c->constant[k].bytes = bytes;
}
int poulsback_context_depth_mip_prepare(struct poulsback_context *c)
{
    struct poulsback_ws_depth *depth = NULL;
    int e;
    if (!c->depth_mip.canonical || c->depth_mip.active)
        return 0;
    e = poulsback_resource_depth_acquire(c->depth_mip.native, c->render, &depth);
    if (!e)
        e = poulsback_ws_depth_unref(depth);
    if (!e)
        e = poulsback_resource_stage_begin(c->depth_mip.canonical, &c->base);
    if (e)
        return e;
    c->depth_mip.active = true;
    c->depth_mip.resolving = true;
    bool held = false;
    e = poulsback_resource_stage_copy(&c->base, c->depth_mip.canonical, c->depth_mip.level, 0,
                                      c->depth_mip.native, false, &held);
    c->depth_mip.resolving = false;
    if (e) {
        const bool hold = held || e != -ENOMEM;
        if (!poulsback_resource_stage_end(c->depth_mip.canonical, &c->base, hold) && !hold)
            c->depth_mip.active = false;
    }
    return e;
}

int poulsback_context_depth_mip_finish(struct poulsback_context *c, bool submitted,
                                       struct pipe_fence_handle *fence)
{
    int e = 0;
    if (!c->depth_mip.active)
        return 0;
    c->depth_mip.resolving = true;
    if (submitted) {
        e = fence ? poulsback_fence_wait(c->base.screen, fence) : -EIO;
        if (!e)
            e = poulsback_resource_stage_copy(&c->base, c->depth_mip.canonical, c->depth_mip.level,
                                              0, c->depth_mip.native, true, NULL);
    }
    if (e) {
        (void)poulsback_resource_stage_end(c->depth_mip.canonical, &c->base, true);
        c->depth_mip.resolving = false;
        return e;
    }
    e = poulsback_resource_stage_end(c->depth_mip.canonical, &c->base, false);
    if (!e)
        c->depth_mip.active = c->depth_mip.submitted = false;
    c->depth_mip.resolving = false;
    return e;
}

static void colour_copy_release(struct poulsback_context *c)
{
    pipe_resource_reference(&c->colour_copy.surface.texture, NULL);
    pipe_resource_reference(&c->colour_copy.image, NULL);
    c->colour_copy.loaded = false;
}

/* A mipmap pass borrows the binding: the stride copy stays, as the restored framebuffer can bind it
 * again. */
static int colour_copy_bind(struct poulsback_context *c, const struct pipe_framebuffer_state *fb,
                            bool mip_target, bool fanout)
{
    struct pipe_screen *screen = c->base.screen;
    const struct pipe_resource *incoming = fb->cbufs[0].texture;
    if (incoming && incoming->screen != screen)
        return -EINVAL;
    if (mip_target || fanout || !poulsback_context_copied_target(c, fb)) {
        const int e = poulsback_surface_framebuffer_set(screen, &c->fb, fb);
        if (!e && !mip_target)
            colour_copy_release(c);
        return e;
    }

    struct pipe_framebuffer_state original = {0};
    int e = poulsback_surface_framebuffer_set(screen, &original, fb);
    if (e)
        return e;
    const struct pipe_surface *s = &original.cbufs[0], *k = &c->colour_copy.surface;
    struct pipe_resource *image = c->colour_copy.image, *allocated = NULL;
    if (!image || k->texture != s->texture || k->format != s->format || k->level != s->level ||
        k->first_layer != s->first_layer) {
        const struct pipe_resource desc = {.target = PIPE_TEXTURE_2D,
                                           .format = s->texture->format,
                                           .width0 = u_minify(s->texture->width0, s->level),
                                           .height0 = u_minify(s->texture->height0, s->level),
                                           .depth0 = 1,
                                           .array_size = 1,
                                           .bind =
                                               PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW};
        image = allocated = screen->resource_create(screen, &desc);
    }
    if (image) {
        struct pipe_framebuffer_state staged = original;
        staged.cbufs[0] = (struct pipe_surface){.format = s->format, .texture = image};
        e = poulsback_surface_framebuffer_set(screen, &c->fb, &staged);
        if (!e) {
            if (allocated) {
                pipe_resource_reference(&c->colour_copy.surface.texture, s->texture);
                c->colour_copy.surface = *s;
                pipe_resource_reference(&c->colour_copy.image, image);
                c->colour_copy.loaded = false;
            }
            if (!c->colour_copy.named)
                fprintf(stderr,
                        "poulsback: colour surface %s on %s %ux%u level %u: drawn through a stride "
                        "copy\n",
                        util_format_name(s->format), util_format_name(s->texture->format),
                        s->texture->width0, s->texture->height0, s->level);
            c->colour_copy.named = true;
        }
    } else {
        e = -ENOMEM;
    }
    pipe_resource_reference(&allocated, NULL);
    util_unreference_framebuffer_state(&original);
    return e;
}
/* Neither a held clear's capacity refusal (the flush keeps or drops its frame) nor a refused target
 * (the clear's own skip) stops the context. */
static bool pending_outcome(struct poulsback_context *c, int e)
{
    if (e && !poulsback_context_capacity(e) && e != -EOPNOTSUPP)
        fail(c, e);
    return !c->error;
}
static bool pending_used(struct poulsback_context *c, const struct pipe_resource *r)
{
    return pending_outcome(c, r ? poulsback_context_pending_commit(c, r) : 0);
}
/* The binding waits: poulsback_context_framebuffer_ready makes it before the next draw or clear,
 * which is skipped and counted meanwhile. */
static void framebuffer_wait(struct poulsback_context *c, const struct pipe_framebuffer_state *fb)
{
    util_copy_framebuffer_state(&c->pending_fb, fb);
    c->framebuffer_pending = true;
    c->state_serial++;
}
static void framebuffer(struct pipe_context *p, const struct pipe_framebuffer_state *fb)
{
    struct poulsback_context *c = ctx(p);
    struct pipe_framebuffer_state first, staged;
    struct pipe_resource *native = NULL, *canonical = NULL;
    const struct pipe_framebuffer_state *bind = fb;
    const bool fanout = poulsback_surface_fanout(fb);
    const struct poulsback_mipmap_pass *pass = c->mipmap_pass;
    const bool mip_target = pass && poulsback_framebuffer_level(fb, pass->resource, pass->level);
    int e = 0;
    c->fanout_current = false;
    /* Keep the 32x32 mipmap tail frame open across its five util_blitter sub-draws. */
    if (pass && pass->tail_open && mip_target &&
        poulsback_framebuffer_level(&c->fb, pass->resource, pass->level) && !fanout &&
        !fb->zsbuf.texture && fb->width == c->fb.width && fb->height == c->fb.height &&
        fb->cbufs[0].format == c->fb.cbufs[0].format)
        return;
    /* small pieces copied into rows one by one would each load and store a whole twiddled level */
    for (unsigned i = 0; !c->small_blit && i < fb->nr_cbufs; i++)
        poulsback_resource_target(fb->cbufs[i].texture);
    /* a held clear the new binding uses otherwise than whole is rendered first */
    if (!pending_outcome(c, poulsback_context_pending_bind(c, fb)))
        return;
    /* A depth mip level is drawn through a level-0 image of its size (a Z16 1D texture is no depth
     * target). */
    if (!fanout && fb->zsbuf.texture && fb->zsbuf.texture->last_level) {
        struct pipe_resource *r = fb->zsbuf.texture;
        struct sgx535_texture_layout layout;
        const unsigned level = fb->zsbuf.level;
        if (r->screen == p->screen &&
            (r->target == PIPE_TEXTURE_2D ||
             (r->target == PIPE_TEXTURE_1D && r->format != PIPE_FORMAT_Z16_UNORM)) &&
            (r->bind & PIPE_BIND_DEPTH_STENCIL) &&
            (r->format == PIPE_FORMAT_Z16_UNORM || r->format == PIPE_FORMAT_Z24X8_UNORM ||
             r->format == PIPE_FORMAT_Z24_UNORM_S8_UINT) &&
            fb->zsbuf.format == r->format && level <= r->last_level && level < 32 &&
            !fb->zsbuf.first_layer && !fb->zsbuf.last_layer && !fb->zsbuf.nr_samples &&
            fb->width <= MAX2(r->width0 >> level, 1u) &&
            fb->height <= MAX2(r->height0 >> level, 1u) &&
            !poulsback_resource_texture(r, &layout) && level < layout.levels) {
            /* The whole level, which the copies move. */
            struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                      .format = r->format,
                                      .width0 = MAX2(r->width0 >> level, 1u),
                                      .height0 = MAX2(r->height0 >> level, 1u),
                                      .depth0 = 1,
                                      .array_size = 1,
                                      .bind = PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW};
            native = p->screen->resource_create(p->screen, &t);
            if (!native) {
                framebuffer_wait(c, fb);
                return;
            }
            pipe_resource_reference(&canonical, r);
            staged = *fb;
            staged.zsbuf.texture = native;
            staged.zsbuf.level = 0;
            bind = &staged;
        }
    }
    if (fanout) {
        struct pipe_framebuffer_state checked = {0};
        /* Every target is checked before the flush or either binding changes. */
        for (unsigned i = 0; !e && i < fb->nr_cbufs; i++) {
            poulsback_surface_fanout_target(fb, i, &first);
            e = poulsback_surface_framebuffer_set(p->screen, &checked, &first);
        }
        util_unreference_framebuffer_state(&checked);
        if (e) {
            c->state_serial++;
            fail(c, e);
            return;
        }
        poulsback_surface_fanout_target(fb, 0, &first);
        bind = &first;
    }
    poulsback_context_clear_defer(c, fb);
    e = poulsback_context_flush_frame(c);
    if (!e)
        e = poulsback_context_colour_copy_store(c);
    if ((poulsback_context_capacity(e) && c->slice) ||
        (e && e == c->colour_copy.error && c->colour_copy.written && !c->colour_copy.held &&
         !c->error)) {
        struct pipe_framebuffer_state checked = {0};
        const int validation = poulsback_surface_framebuffer_set(p->screen, &checked, bind);
        util_unreference_framebuffer_state(&checked);
        if (validation) {
            fail(c, validation);
            pipe_resource_reference(&canonical, NULL);
            pipe_resource_reference(&native, NULL);
            return;
        }
        util_copy_framebuffer_state(&c->pending_fb, fb);
        c->framebuffer_pending = true;
        c->state_serial++;
        pipe_resource_reference(&canonical, NULL);
        pipe_resource_reference(&native, NULL);
        return;
    }
    /* a drawable over 2048 binds its wide stage (a mipmap pass or a fanout never has one) */
    struct pipe_framebuffer_state wide;
    if (!e)
        c->wide.active = false;
    if (!e && !mip_target && !fanout) {
        const int wide_bound = poulsback_context_wide_bind(c, bind, &wide);
        if (wide_bound < 0)
            e = wide_bound;
        else if (wide_bound)
            bind = &wide;
    }
    if (!e)
        e = colour_copy_bind(c, bind, mip_target, fanout);
    else if (pass && !mip_target && !c->colour_copy.held && !c->colour_copy.written) {
        /* The caller's binding back; the submit error stays the result. */
        const int restore = colour_copy_bind(c, bind, false, fanout);
        if (restore)
            POULSBACK_TRACE("mipmap: framebuffer restore error %d\n", restore);
    }
    if (!e) {
        if (!mip_target)
            for (unsigned i = 0; i < fb->nr_cbufs; i++) {
                struct pipe_resource *target = fb->cbufs[i].texture;
                poulsback_resource_shadow_disqualify(target);
                /* not one that the CPU copies to and from the stride copy */
                if (target && !c->colour_copy.image)
                    (void)poulsback_resource_texture_move(target, &c->moves, true);
            }
        util_unreference_framebuffer_state(&c->pending_fb);
        memset(&c->pending_fb, 0, sizeof(c->pending_fb));
        c->framebuffer_pending = false;
        util_unreference_framebuffer_state(&c->fanout);
        if (fanout)
            util_copy_framebuffer_state(&c->fanout, fb);
        pipe_resource_reference(&c->depth_mip.canonical, NULL);
        pipe_resource_reference(&c->depth_mip.native, NULL);
        c->depth_mip.level = fb->zsbuf.level;
        pipe_resource_reference(&c->depth_mip.canonical, canonical);
        pipe_resource_reference(&c->depth_mip.native, native);
    }
    /* A target without a form: nothing is bound, its draws and clears are skipped, the context goes
     * on. So it is when a mipmap pass restores it, but not for the pass's own level. */
    const bool unbound = e == -EOPNOTSUPP && !mip_target && !c->colour_copy.written;
    /* GL_NONE without a depth buffer has nothing to draw into */
    c->target_refused = unbound && (fb->nr_cbufs || fb->zsbuf.texture);
    if (unbound) {
        static const struct pipe_framebuffer_state none;
        util_unreference_framebuffer_state(&c->pending_fb);
        memset(&c->pending_fb, 0, sizeof(c->pending_fb));
        c->framebuffer_pending = false;
        util_unreference_framebuffer_state(&c->fanout);
        c->wide.active = false;
        e = colour_copy_bind(c, &none, false, false);
        pipe_resource_reference(&c->depth_mip.canonical, NULL);
        pipe_resource_reference(&c->depth_mip.native, NULL);
    }
    poulsback_context_wide_states(c);
    POULSBACK_TRACE("framebuffer %ux%u cbufs %u (%s) zs %s -> %d\n", fb->width, fb->height,
                    fb->nr_cbufs, fb->nr_cbufs ? util_format_name(fb->cbufs[0].format) : "-",
                    fb->zsbuf.texture ? util_format_name(fb->zsbuf.format) : "-", e);
    if (poulsback_context_capacity(e) && !c->error)
        framebuffer_wait(c, fb);
    else if (e)
        fail(ctx(p), e);
    pipe_resource_reference(&canonical, NULL);
    pipe_resource_reference(&native, NULL);
    if (!e) {
        if (fb != &c->bound_fb)
            util_copy_framebuffer_state(&c->bound_fb, fb);
        /* A wide drawable the window system dropped is released now, not at the next flush. */
        poulsback_context_wide_trim(c);
        poulsback_context_pending_replay(c);
    }
}
int poulsback_context_framebuffer_ready(struct poulsback_context *c)
{
    if (!c->framebuffer_pending)
        return 0;
    /* A flush that drops its frame resolves the slice at the next one. */
    int e = poulsback_context_kept_frame_submit(c);
    const unsigned drops = c->capacity[CAPACITY_DROP];
    if (!e)
        e = poulsback_context_flush_frame(c);
    if (poulsback_context_capacity(e) && !c->frame && c->capacity[CAPACITY_DROP] != drops)
        e = poulsback_context_flush_frame(c);
    if (e)
        return e;
    struct pipe_framebuffer_state pending = c->pending_fb;
    memset(&c->pending_fb, 0, sizeof(c->pending_fb));
    c->framebuffer_pending = false;
    framebuffer(&c->base, &pending);
    util_unreference_framebuffer_state(&pending);
    if (c->framebuffer_pending && c->colour_copy.written && !c->error) {
        c->refusal = "framebuffer change awaits colour copy";
        return -EOPNOTSUPP;
    }
    if (c->framebuffer_pending && !c->error) {
        c->refusal = "framebuffer change awaits memory";
        return -ENOMEM;
    }
    return c->error;
}
static void *create_sampler(struct pipe_context *p, const struct pipe_sampler_state *s)
{
    void *out = NULL;
    int e = poulsback_sampler_state_create(ctx(p)->samplers, s, &out);
    if (e)
        fail(ctx(p), e);
    return out;
}
static void bind_samplers(struct pipe_context *p, mesa_shader_stage stage, unsigned start,
                          unsigned count, void **states)
{
    const struct poulsback_context *c = (const struct poulsback_context *)p;
    if (c->samplers &&
        poulsback_sampler_states_unchanged(c->samplers, stage, start, count, states)) {
        kept(c);
        return;
    }
    int e = poulsback_sampler_states_bind(ctx(p)->samplers, stage, start, count, states);
    if (e)
        fail(ctx(p), e);
}
static void delete_sampler(struct pipe_context *p, void *state)
{
    int e = poulsback_sampler_state_delete(ctx(p)->samplers, state);
    if (e)
        fail(ctx(p), e);
}
/* Detiles R's depth planes in place before they are sampled, after waiting for the jobs that hold
 * them. If the map fails they stay tiled and their readers refuse them. */
static void untile(struct pipe_context *p, struct pipe_resource *r)
{
    struct pipe_transfer *t = NULL;
    const struct pipe_box one = {.width = 1, .height = 1, .depth = 1};
    if (r && r->target != PIPE_BUFFER && poulsback_resource_depth_untile(r) &&
        p->texture_map(p, r, 0, PIPE_MAP_READ, &one, &t))
        p->texture_unmap(p, t);
}
static struct pipe_sampler_view *create_sampler_view(struct pipe_context *p,
                                                     struct pipe_resource *r,
                                                     const struct pipe_sampler_view *t)
{
    struct pipe_sampler_view *out = NULL;
    untile(p, r);
    int e = poulsback_sampler_view_create(ctx(p)->samplers, r, t, &out);
    if (e)
        fail(ctx(p), e);
    return out;
}
static void set_sampler_views(struct pipe_context *p, mesa_shader_stage stage, unsigned start,
                              unsigned count, unsigned trailing, struct pipe_sampler_view **views)
{
    const struct poulsback_context *c = (const struct poulsback_context *)p;
    if (c->samplers &&
        poulsback_sampler_views_unchanged(c->samplers, stage, start, count, trailing, views)) {
        kept(c);
        return;
    }
    int e = poulsback_sampler_views_bind(ctx(p)->samplers, stage, start, count, trailing, views);
    if (e)
        fail(ctx(p), e);
    /* A unit without a view keeps no texture alive for its words, those of an earlier binding. */
    for (unsigned i = 0; !e && stage == MESA_SHADER_FRAGMENT && i < count + trailing; i++)
        if ((!views || i >= count || !views[i]) && start + i < SGX535_FS_MAX_SAMPLERS)
            pipe_resource_reference(&ctx(p)->texture_unit[start + i].resource, NULL);
    /* a view of a target with a held clear samples the clear (pending clears) */
    for (unsigned i = 0; !e && views && i < count; i++)
        if (views[i] && !pending_used(ctx(p), views[i]->texture))
            return;
}
static void destroy_sampler_view(struct pipe_context *p, struct pipe_sampler_view *view)
{
    int e = poulsback_sampler_view_destroy(p, view);
    if (e)
        fail(ctx(p), e);
}
/* more than a picture of many passes and mipmap levels has */
#define PICTURE_FRAMES 64u
void poulsback_context_frame_closed(struct poulsback_context *c)
{
    c->picture_frames += c->frame;
    if (c->picture_frames >= PICTURE_FRAMES)
        poulsback_context_picture_ended(c);
    c->frame = c->frame_cleared = c->frame_cover = c->frame_refused = false;
    c->clear_only = false;
    c->frame_renamed_bytes = 0;
    c->no_depth_load = false;
    c->frame_stencil_cleared = false;
    c->frame_zs_entry_valid = 0;
    c->loop_job = 0;
    c->run_extra = 0;
    c->user_skipped = false;
    if (c->scene_target)
        p_atomic_dec(poulsback_resource_targets(c->scene_target));
    pipe_resource_reference(&c->scene_target, NULL);
    pipe_resource_reference(&c->scene_depth_target, NULL);
    c->scene_depth_ready = false;
}
/* Whether any rectangle of it reaches the framebuffer: the draw mask cuts it to the target. */
bool poulsback_context_viewport_reaches(const struct poulsback_context *c)
{
    for (unsigned k = 0; k < 2; k++) {
        const float t = c->viewport.translate[k], s = fabsf(c->viewport.scale[k]),
                    size = (float)(k ? c->fb.height : c->fb.width);
        if (!(s >= 0.5f) || !(t - s < size) || !(t + s > 0.0f))
            return false;
    }
    return true;
}
/* The damage bounds of the lone window back buffer; true when they can make the frame a region
 * (docs/internals/mesa/frames.md#region-frames). The frontend sets them from the context's own
 * thread and resets them at the swap and for each new back buffer. */
bool poulsback_context_damage(const struct poulsback_context *c, struct pipe_scissor_state *out)
{
    /* a wide window's: its bounds in the stage's pixels (the stage keeps the rest loaded) */
    const struct pipe_resource *cb = c->wide.active        ? c->wide.window
                                     : c->fb.nr_cbufs == 1 ? c->fb.cbufs[0].texture
                                                           : NULL;
    struct pipe_scissor_state damage;
    if (!cb || !(cb->bind & (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED)) ||
        !poulsback_resource_damage(cb, &damage))
        return false;
    if (c->wide.active)
        poulsback_wide_scissor(&c->wide.view, &damage, &damage);
    *out = damage;
    return ((((uint32_t)out->maxx + 15u) & ~15u) < c->fb.width ||
            (((uint32_t)out->maxy + 15u) & ~15u) < c->fb.height ||
            (!c->fb.zsbuf.texture && (out->minx >= 16u || out->miny >= 16u)));
}
/* The move of window depth for the UNITS of glPolygonOffset, one step of the depth buffer each,
 * beside what ISPB's field adds for those it reaches (sgx535_isp_words): the field's unit shrinks
 * with the depth to less than a step, which a stored depth does not keep, and this one's does not.
 * The field stays: the viewport's move is lost at the corners that the near plane makes, as the
 * hardware cuts their depth to 0. */
static float offset_move(enum pipe_format depth, float units)
{
    return CLAMP(units * (depth == PIPE_FORMAT_Z16_UNORM ? 0x1p-16f : 0x1p-24f), -1.0f, 1.0f);
}
/* The MTE's words (Tx, Sx, Ty, Sy, Tz, Sz) of a draw whose polygon offset has UNITS (0: none);
 * NULL: the whole window, top-down, depth 0 to 1. A back buffer whose damage can make a region gets
 * them too, to name the draw's cover. */
const uint32_t *poulsback_context_draw_viewport(const struct poulsback_context *c, float units,
                                                uint32_t words[6])
{
    const struct pipe_viewport_state *v = c->sent_viewport ? c->sent_viewport : &c->viewport;
    struct pipe_scissor_state damage;
    const float move = offset_move(c->fb.zsbuf.format, units);
    if (move == 0 && !poulsback_context_damage(c, &damage) && v->scale[1] < 0 &&
        v->scale[2] == .5f && v->translate[2] == .5f && v->scale[0] == (float)c->fb.width / 2.0f &&
        v->translate[0] == (float)c->fb.width / 2.0f &&
        v->scale[1] == -(float)c->fb.height / 2.0f && v->translate[1] == (float)c->fb.height / 2.0f)
        return NULL;
    for (unsigned i = 0; i < 3; i++) {
        memcpy(&words[2 * i], &v->translate[i], 4);
        memcpy(&words[2 * i + 1], &v->scale[i], 4);
    }
    const float depth = v->translate[2] + move;
    memcpy(&words[4], &depth, 4);
    return words;
}
static void viewport(struct pipe_context *p, unsigned start, unsigned n,
                     const struct pipe_viewport_state *v)
{
    struct poulsback_context *c = ctx(p);
    if (start || n != 1 || !v) {
        fail(c, -EOPNOTSUPP);
        return;
    }
    c->viewport = c->wide.viewport = *v;
    c->have_viewport = true;
    poulsback_context_wide_states(c);
}
static void scissor(struct pipe_context *p, unsigned start, unsigned n,
                    const struct pipe_scissor_state *s)
{
    if (start || n != 1 || !s) {
        fail(ctx(p), -EOPNOTSUPP);
        return;
    }
    ctx(p)->wide.scissor = *s;
    if (ctx(p)->wide.active)
        poulsback_wide_scissor(&ctx(p)->wide.view, s, &ctx(p)->scissor);
    else
        ctx(p)->scissor = *s;
}
static void blend_color(struct pipe_context *p, const struct pipe_blend_color *color)
{
    if (!color) {
        fail(ctx(p), -EINVAL);
        return;
    }
    memcpy(&ctx(p)->blend_color, color, sizeof(*color));
    ctx(p)->state_serial++;
}
/* Row 0 is the window's top. st calls this on every validation. */
static void polygon_stipple(struct pipe_context *p, const struct pipe_poly_stipple *s)
{
    struct poulsback_context *c = ctx(p);
    if (!s) {
        fail(c, -EINVAL);
        return;
    }
    if (memcmp(c->stipple.pattern, s->stipple, sizeof(c->stipple.pattern))) {
        memcpy(c->stipple.pattern, s->stipple, sizeof(c->stipple.pattern));
        c->stipple.current = false;
    }
}
/* One in-order GPU queue and CPU-coherent buffers: nothing to do. */
static void barrier(struct pipe_context *p, unsigned flags)
{
    ctx(p);
    (void)flags;
}
/* A resource handed to the display (present) or another API: its held clear is rendered. */
static void flush_resource(struct pipe_context *p, struct pipe_resource *r)
{
    pending_used(ctx(p), r);
}
static void invalidate_resource(struct pipe_context *p, struct pipe_resource *r)
{
    struct poulsback_context *c = ctx(p);
    if (r && r->target == PIPE_BUFFER) {
        poulsback_resource_buffer_invalidate(p, r);
        return;
    }
    poulsback_resource_zs_set_valid(r, false);
    /* the open frame's own depth attachment is discarded at the frame's swap unless a clear or
     * a draw comes first (docs/internals/mesa/frames.md#discarded-window-depth) */
    if (c->frame && r && r == c->scene_depth_target) {
        c->zs_discard = true;
        c->zs_discard_draws = poulsback_ws_render_draws(c->render);
    }
}
/* CPU access to the open frame's target submits the frame first. */
static bool scene_writes(const struct poulsback_context *c, const struct pipe_resource *r)
{
    return r == c->scene_target || r == c->scene_depth_target ||
           r == c->colour_copy.surface.texture || (c->slice && r == c->fb.cbufs[0].texture) ||
           (c->wide.active && r == c->wide.window);
}
/* A map or blit of the canonical texture must see the copied level's publication first. */
static int scene_access(struct pipe_context *p, const struct pipe_resource *r)
{
    struct poulsback_context *c = ctx(p);
    const bool copied = r && r == c->colour_copy.surface.texture;
    if ((c->frame && r && (scene_writes(c, r) || poulsback_context_samples(c, r))) ||
        (copied && c->colour_copy.written))
        p->flush(p, NULL, 0);
    /* another access to the drawable finds the stage's pixels stored and loads them again */
    if (r && r == c->wide.window) {
        const int e = poulsback_context_wide_store(c);
        if (e)
            return e;
        c->wide.loaded = false;
    }
    if (copied) {
        if (c->colour_copy.written || c->colour_copy.held || c->frame)
            return c->colour_copy.error ? c->colour_copy.error : -EBUSY;
        c->colour_copy.loaded = false;
    }
    return 0;
}
/* Whether R is a depth attachment; makes its planes. */
static bool depth_planes(struct pipe_context *p, struct pipe_resource *r)
{
    struct poulsback_depth_capture_description description;
    struct poulsback_ws_depth *depth = NULL;
    if (!r || poulsback_resource_depth_capture_description(r, &description))
        return false;
    if (ctx(p)->render && !poulsback_resource_depth_acquire(r, ctx(p)->render, &depth))
        poulsback_ws_depth_unref(depth);
    return true;
}
/* Renamed storage of an unsubmitted frame is charged to the BO budget: a few renames of 1 MiB. */
#define FRAME_RENAME_BYTES (UINT64_C(4) << 20)
/* A hold without an image is of depth planes, which are never renamed. */
static bool frame_holds_current(const struct poulsback_context *c, struct pipe_resource *r)
{
    for (uint32_t i = 0; i < c->frame_texture_count; i++)
        if (c->frame_texture[i] == r &&
            (!c->frame_image[i] || poulsback_resource_current_image(r, c->frame_image[i])))
            return true;
    return false;
}
static void sampled_write(struct poulsback_context *c, struct pipe_resource *r, unsigned level,
                          unsigned usage, const struct pipe_box *box)
{
    const bool discard = poulsback_resource_whole_write(r, level, usage, box);
    const uint64_t budget = FRAME_RENAME_BYTES - c->frame_renamed_bytes;
    uint64_t charged = 0;
    int ret;
    if (!frame_holds_current(c, r))
        return;
    ret = poulsback_resource_shadow_retire(r, c->frame_image, c->frame_texture_count, budget,
                                           &charged);
    if (!ret) {
        c->frame_renamed_bytes += charged;
        POULSBACK_TRACE("texture %ux%u shadow given up in its frame\n", r->width0, r->height0);
        return;
    }
    if (ret != -EOPNOTSUPP) {
        poulsback_metrics_rename(POULSBACK_METRICS_RENAME_OTHER, 0);
        POULSBACK_TRACE("texture %ux%u shadow not given up (%d): frame flushed\n", r->width0,
                        r->height0, ret);
    } else if (!poulsback_resource_texture_rename(r, budget, discard, &charged)) {
        c->frame_renamed_bytes += charged;
        POULSBACK_TRACE("texture %ux%u renamed in its frame\n", r->width0, r->height0);
        return;
    }
    c->base.flush(&c->base, NULL, 0);
}
/* KEPT or OPENS (not a buffer of theirs): the calls stay open. Only an unsynchronised write-only
 * map outside the bytes they fetch (open.hull), or one that flushes explicitly, leaves them open. */
static enum poulsback_metrics_open open_map(const struct poulsback_context *c,
                                            const struct pipe_resource *r, unsigned usage,
                                            const struct pipe_box *box)
{
    if ((usage & (PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_DISCARD_WHOLE_RESOURCE)) !=
        PIPE_MAP_UNSYNCHRONIZED)
        return POULSBACK_METRICS_OPEN_MAP_USAGE;
    enum poulsback_metrics_open why = POULSBACK_METRICS_OPENS;
    for (unsigned i = 0; i < c->vb_count; i++) {
        const uint64_t *hull = c->open.hull[i];
        if (c->vb[i].is_user_buffer || c->vb[i].buffer.resource != r || hull[0] >= hull[1])
            continue;
        if ((usage & (PIPE_MAP_READ | PIPE_MAP_WRITE)) != PIPE_MAP_WRITE)
            return POULSBACK_METRICS_OPEN_MAP_USAGE;
        if (!POULSBACK_RESOURCE_MAP_FLUSHES(usage) &&
            (!box || box->x < 0 || box->width <= 0 ||
             ((uint64_t)box->x < hull[1] && hull[0] < (uint64_t)box->x + (uint64_t)box->width)))
            return POULSBACK_METRICS_OPEN_MAP_OVERLAP;
        why = POULSBACK_METRICS_OPEN_MAP_KEPT;
    }
    return why;
}
static void *map_buffer(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                        unsigned usage, const struct pipe_box *box, struct pipe_transfer **out)
{
    struct poulsback_context *c = (struct poulsback_context *)p;
    if (c->open.count) {
        const enum poulsback_metrics_open why = open_map(c, r, usage, box);
        if (why != POULSBACK_METRICS_OPENS)
            poulsback_metrics_open(why);
        if (why != POULSBACK_METRICS_OPENS && why != POULSBACK_METRICS_OPEN_MAP_KEPT)
            ctx(p);
    }
    return c->buffer_map(p, r, level, usage, box, out);
}
static bool box_inside(const struct pipe_box *b, const struct pipe_resource *r)
{
    return !b->z && b->depth == 1 && b->x >= 0 && b->y >= 0 && b->width > 0 && b->height > 0 &&
           (int64_t)b->x + b->width <= r->width0 && (int64_t)b->y + b->height <= r->height0;
}
/* After this context's jobs and ordered against other clients by the images' reservations; the CPU
 * does not wait. The fence becomes the context's last. *PUBLICATION NOT: refused before
 * submission. */
int poulsback_context_image_job(struct poulsback_context *c, struct pipe_resource *dst,
                                struct pipe_resource *src, const struct poulsback_engine_copy *copy,
                                enum poulsback_publication *publication)
{
    struct pipe_screen *screen = c->base.screen;
    struct poulsback_ws_image *to = NULL, *from = NULL;
    struct pipe_fence_handle *fence = NULL;
    *publication = POULSBACK_PUBLICATION_NOT;
    p_atomic_inc(poulsback_resource_targets(dst));
    int e = poulsback_resource_image_acquire(dst, &to);
    if (!e)
        e = poulsback_resource_image_acquire(src, &from);
    if (!e)
        e = poulsback_ws_render_copy(c->render, to, from, copy, &fence, publication);
    p_atomic_dec(poulsback_resource_targets(dst));
    for (unsigned i = 0; i < 2; i++) {
        struct poulsback_ws_image *image = i ? from : to;
        const int cleanup = image ? poulsback_ws_image_unref(image) : 0;
        if (!e)
            e = cleanup;
    }
    if (!e)
        screen->fence_reference(screen, &c->last_fence, fence);
    if (fence)
        screen->fence_reference(screen, &fence, NULL);
    return e;
}
static int image_copy_job(struct poulsback_context *c, struct pipe_resource *dst, int x, int y,
                          struct pipe_resource *src, const struct pipe_box *box,
                          enum poulsback_publication *publication)
{
    const struct poulsback_engine_copy copy = {
        x, y, box->x, box->y, (uint32_t)box->width, (uint32_t)box->height};
    return poulsback_context_image_job(c, dst, src, &copy, publication);
}
/* Write-combined images read uncached (docs/internals/mesa/index.md#owned-image-client): from this
 * many pixels a read goes through a write-back copy the 2D core makes. */
#define STAGED_READ_PIXELS 4096u
/* A read-only map through a write-back stage. False: map R itself. True with *MAP NULL: the context
 * stopped. The context's stage only grows and is replaced only while no transfer holds it;
 * otherwise a temporary serves the map. */
static bool staged_read(struct poulsback_context *c, struct pipe_resource *r, unsigned level,
                        unsigned usage, const struct pipe_box *box, struct pipe_transfer **out,
                        void **map)
{
    struct poulsback_ws_image *image = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    if (usage != PIPE_MAP_READ || c->error || !poulsback_ws_render_has_2d(c->render) || level ||
        r->target != PIPE_TEXTURE_2D || !box || !box_inside(box, r) ||
        (uint64_t)(unsigned)box->width * (unsigned)box->height < STAGED_READ_PIXELS ||
        poulsback_resource_image_acquire(r, &image))
        return false;
    /* the GPU copy reads only an image with a layout (poulsback_ws_render_copy): no stage for
     * another */
    struct poulsback_image_info info;
    const bool copyable = !poulsback_ws_image_info(image, &info);
    const bool write_combined = poulsback_ws_image_write_combined(image);
    if (poulsback_ws_image_unref(image) || !write_combined || !copyable)
        return false;
    struct pipe_screen *screen = c->base.screen;
    const unsigned w = (unsigned)box->width, h = (unsigned)box->height;
    struct pipe_resource *stage = NULL, *cached = c->read_stage;
    /* the context's reference alone: no transfer reads it */
    const bool idle = cached && p_atomic_read(&cached->reference.count) == 1;
    const bool same = idle && cached->format == r->format;
    struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                              .format = r->format,
                              .width0 = w,
                              .height0 = (uint16_t)h,
                              .depth0 = 1,
                              .array_size = 1,
                              .bind = PIPE_BIND_RENDER_TARGET};
    const char *how = "reused";
    bool keep = false;
    if (same && cached->width0 >= w && cached->height0 >= h) {
        pipe_resource_reference(&stage, cached);
    } else {
        if (same) {
            t.width0 = MAX2(cached->width0, w);
            t.height0 = (uint16_t)MAX2(cached->height0, h);
        }
        stage = screen->resource_create(screen, &t);
        how = cached && !idle ? "temporary" : same ? "grown" : "new";
        keep = stage && (!cached || idle);
        /* a grown stage past the image bound: the box alone, as a temporary */
        if (!stage && same) {
            t.width0 = w;
            t.height0 = (uint16_t)h;
            stage = screen->resource_create(screen, &t);
            how = "temporary";
        }
    }
    int e = stage ? image_copy_job(c, stage, 0, 0, r, box, &publication) : -ENOMEM;
    *map = NULL;
    if (!e && keep)
        pipe_resource_reference(&c->read_stage, stage);
    if (!e) {
        struct pipe_fence_handle *fence = NULL;
        screen->fence_reference(screen, &fence, c->last_fence);
        e = poulsback_ws_fence_wait(screen, fence);
        /* The copy is retired; another job may still run (-EBUSY). */
        if (!e && (e = poulsback_ws_render_reap(c->render)) == -EBUSY)
            e = 0;
        if (!e)
            poulsback_ws_render_witnesses_done(c->render);
    }
    if (!e)
        *map = c->resource_map(
            &c->base, stage, 0, PIPE_MAP_READ,
            &(struct pipe_box){.width = box->width, .height = box->height, .depth = 1}, out);
    const unsigned stage_w = stage ? stage->width0 : 0, stage_h = stage ? stage->height0 : 0;
    pipe_resource_reference(&stage, NULL);
    /* -EBUSY: R is mapped or staged; its own map refuses or resolves that. */
    if (publication == POULSBACK_PUBLICATION_NOT && e && !poulsback_ws_render_error(c->render) &&
        (e == -EOPNOTSUPP || e == -EBUSY || poulsback_context_capacity(e))) {
        POULSBACK_TRACE("staged read %ux%u read directly (%d)\n", w, h, e);
        return false;
    }
    if (!*map) {
        fail(c, e ? e : -EIO); /* the stage's map does not return its cause */
        return true;
    }
    POULSBACK_TRACE("staged read %ux%u through a %s %ux%u stage\n", w, h, how, stage_w, stage_h);
    return true;
}
static void *map_texture(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                         unsigned usage, const struct pipe_box *box, struct pipe_transfer **out)
{
    struct poulsback_context *c = ctx(p);
    if (!pending_used(c, r))
        return NULL;
    if (usage & PIPE_MAP_WRITE)
        c->fanout_current = false;
    /* a wide window's depth has no planes of its own: its values are the stage's planes' */
    if (r && poulsback_texture_wide_depth(r)) {
        c->refusal = "a map of a wide window's depth";
        poulsback_context_outcome(c, -EOPNOTSUPP, POULSBACK_METRICS_MAP);
        return NULL;
    }
    if (r && usage & PIPE_MAP_WRITE)
        p_atomic_inc(poulsback_resource_depth_writes(r));
    poulsback_context_swap_depth_accessed(c, r);
    if (c->frame && r && !(usage & PIPE_MAP_READ) && !scene_writes(c, r) &&
        poulsback_context_samples(c, r))
        sampled_write(c, r, level, usage, box);
    else if (scene_access(p, r))
        return NULL;
    else if (r && r->target != PIPE_BUFFER && !(usage & PIPE_MAP_READ) &&
             poulsback_resource_whole_write(r, level, usage, box) &&
             poulsback_resource_sampled_pending(r)) {
        /* Fresh storage instead of a wait for the submitted readers; a refusal waits. */
        uint64_t charged = 0;
        if (!poulsback_resource_texture_rename(r, FRAME_RENAME_BYTES - c->frame_renamed_bytes, true,
                                               &charged)) {
            c->frame_renamed_bytes += charged;
            POULSBACK_TRACE("texture %ux%u renamed past its submitted readers\n", r->width0,
                            r->height0);
        }
    }
    /* The failed depth-only scene can still own these planes. */
    if (c->error && poulsback_context_depth_only(c) && r == c->scene_depth_target)
        return NULL;
    depth_planes(p, r);
    void *staged;
    if (r && staged_read(c, r, level, usage, box, out, &staged))
        return staged;
    return c->resource_map(p, r, level, usage, box, out);
}
static bool unmodified(const struct pipe_blit_info *b)
{
    return !b->dst_sample && !b->scissor_enable && !b->swizzle_enable &&
           !b->window_rectangle_include && !b->num_window_rectangles && !b->alpha_blend;
}
static bool copy_options(const struct pipe_blit_info *b)
{
    return b->src.box.width == b->dst.box.width && b->src.box.height == b->dst.box.height &&
           b->src.box.depth == b->dst.box.depth && unmodified(b);
}
/* Whether D takes S's texels as they are: both sides in the resource's own format or, into a volume,
 * in its linear twin, as st copies sRGB texels. Only into a volume, where a draw rewrites the whole
 * mip for each slice: one into a 2D texture is a job like any other, and the CPU waits for none. */
static bool same_texels(const struct pipe_blit_info *b, const struct pipe_resource *d,
                        const struct pipe_resource *s)
{
    if (b->dst.format != b->src.format)
        return false;
    return (b->dst.format == d->format && b->src.format == s->format) ||
           (d->target == PIPE_TEXTURE_3D && b->dst.format == util_format_linear(d->format) &&
            b->src.format == util_format_linear(s->format));
}
static bool plain_copy(const struct pipe_blit_info *b)
{
    const struct pipe_resource *d = b->dst.resource, *s = b->src.resource;
    const struct util_format_description *f;
    if (!d || !s || !same_texels(b, d, s) || d->nr_samples > 1 || s->nr_samples > 1 ||
        !copy_options(b))
        return false;
    f = util_format_description(b->dst.format);
    return f && f->colorspace == UTIL_FORMAT_COLORSPACE_RGB &&
           !(b->mask & ~(0u | PIPE_MASK_RGBA)) && util_format_colormask_full(f, b->mask);
}
static bool image_copy(const struct pipe_blit_info *b)
{
    return plain_copy(b) && !b->dst.level && !b->src.level &&
           box_inside(&b->dst.box, b->dst.resource) && box_inside(&b->src.box, b->src.resource);
}
static void upright(struct pipe_box *b)
{
    if (b->width < 0) {
        b->x += b->width;
        b->width = -b->width;
    }
    if (b->height < 0) {
        b->y += b->height;
        b->height = -b->height;
    }
}
/* R's own format or the one st reads it as (st_CopyTexSubImage); any other of the same size would
 * reorder channels. */
static bool cpu_view(enum pipe_format format, const struct pipe_resource *r)
{
    return format == r->format ||
           format == util_format_intensity_to_red(
                         util_format_luminance_to_red(util_format_linear(r->format)));
}
static bool mask_covers(enum pipe_format format, unsigned mask)
{
    const struct util_format_description *d = util_format_description(format);
    if (!d)
        return false;
    return d->colorspace == UTIL_FORMAT_COLORSPACE_ZS
               ? (mask & util_format_get_mask(format)) == util_format_get_mask(format)
               : util_format_colormask_full(d, mask);
}
/* Whether B moves depth alone, or stencil alone, between maps of D24S8 words. X8 is no stencil. */
static bool word_part(const struct pipe_blit_info *b)
{
    const enum pipe_format s8 = PIPE_FORMAT_Z24_UNORM_S8_UINT, x8 = PIPE_FORMAT_Z24X8_UNORM;
    const enum pipe_format df = b->dst.format, sf = b->src.format;
    return b->mask == PIPE_MASK_S
               ? df == s8 && sf == s8
               : b->mask == PIPE_MASK_Z && (df == s8 || df == x8) && (sf == s8 || sf == x8);
}
/* The stencil, or else the depth, of COUNT words; the other part of OUT stays. */
static void part_row(uint8_t *out, const uint8_t *in, unsigned count, bool stencil)
{
    for (unsigned x = 0; x < count; x++, out += 4, in += 4)
        if (stencil)
            out[3] = in[3];
        else
            memcpy(out, in, 3);
}
/* TO without what S leaves out, and FROM without the texels of that. */
static void scissored(const struct pipe_scissor_state *s, bool flip_x, bool flip_y,
                      struct pipe_box *from, struct pipe_box *to)
{
    const int left = MAX2((int)s->minx - to->x, 0), top = MAX2((int)s->miny - to->y, 0),
              right = MAX2(to->x + to->width - (int)s->maxx, 0),
              bottom = MAX2(to->y + to->height - (int)s->maxy, 0);
    from->x += flip_x ? right : left, from->y += flip_y ? bottom : top;
    to->x += left, to->y += top;
    from->width = to->width -= left + right, from->height = to->height -= top + bottom;
}
/* The CPU copy (docs/internals/mesa/index.md#cpu-routes); a false return has written nothing. A
 * texture in EMGD's layouts takes no 2D-core copy. */
static bool cpu_copy(struct pipe_context *p, const struct pipe_blit_info *b)
{
    struct pipe_resource *dst = b->dst.resource, *src = b->src.resource;
    const enum pipe_format df = b->dst.format, sf = b->src.format;
    struct pipe_box from = b->src.box, to = b->dst.box;
    const bool flip_x = (from.width < 0) != (to.width < 0),
               flip_y = (from.height < 0) != (to.height < 0),
               part = word_part(b) && !(df == sf && mask_covers(df, b->mask));
    struct pipe_blit_info unclipped = *b;
    struct pipe_transfer *t = NULL;
    uint8_t *copy, *map;
    size_t row, layer;
    unsigned rows, src_rows;
    unclipped.scissor_enable = false;
    upright(&from);
    upright(&to);
    if (!dst || !src || dst->target == PIPE_BUFFER || src->target == PIPE_BUFFER ||
        !unmodified(&unclipped) || b->render_condition_enable || dst->nr_samples > 1 ||
        src->nr_samples > 1 || from.width <= 0 || from.height <= 0 || from.depth <= 0 ||
        to.width != from.width || to.height != from.height || to.depth != from.depth ||
        !cpu_view(df, dst) || !cpu_view(sf, src) || !(part || mask_covers(df, b->mask)))
        return false;
    if (df != sf && !part) {
        const struct util_format_description *d = util_format_description(df),
                                             *s = util_format_description(sf);
        if (!d || !s || d->colorspace == UTIL_FORMAT_COLORSPACE_ZS ||
            s->colorspace == UTIL_FORMAT_COLORSPACE_ZS || d->block.width != 1 ||
            d->block.height != 1 || s->block.width != 1 || s->block.height != 1 ||
            util_format_is_srgb(df) != util_format_is_srgb(sf) ||
            util_format_is_pure_integer(df) != util_format_is_pure_integer(sf))
            return false;
    } else if ((flip_x || flip_y || b->scissor_enable) &&
               (util_format_get_blockwidth(df) != 1 || util_format_get_blockheight(df) != 1)) {
        return false;
    }
    if (b->scissor_enable) {
        scissored(&b->scissor, flip_x, flip_y, &from, &to);
        if (from.width <= 0 || from.height <= 0)
            return true;
    }
    row = util_format_get_stride(df, (unsigned)from.width);
    rows = util_format_get_nblocksy(df, (unsigned)from.height);
    src_rows = util_format_get_nblocksy(sf, (unsigned)from.height);
    layer = row * (size_t)rows;
    if (!row || rows != src_rows)
        return false;
    const unsigned depth = (unsigned)from.depth;
    copy = malloc(layer * depth);
    map = copy ? p->texture_map(p, src, b->src.level, PIPE_MAP_READ, &from, &t) : NULL;
    bool ok = map != NULL;
    for (unsigned z = 0; ok && z < (unsigned)from.depth; z++)
        for (unsigned y = 0; ok && y < rows; y++) {
            const uint8_t *in =
                map + z * t->layer_stride + (size_t)(flip_y ? rows - 1 - y : y) * t->stride;
            uint8_t *out = copy + z * layer + (size_t)y * row;
            if (df == sf || part)
                memcpy(out, in, row);
            else
                ok = util_format_translate(df, out, (unsigned)row, 0, 0, sf, in,
                                           (unsigned)t->stride, 0, 0, (unsigned)from.width, 1);
            const unsigned pixel = util_format_get_blocksize(df);
            for (unsigned x = 0; ok && flip_x && x < (unsigned)from.width / 2; x++)
                for (unsigned k = 0; k < pixel; k++) {
                    const uint8_t a = out[x * pixel + k];
                    out[x * pixel + k] = out[((unsigned)from.width - 1u - x) * pixel + k];
                    out[((unsigned)from.width - 1u - x) * pixel + k] = a;
                }
        }
    if (map)
        p->texture_unmap(p, t);
    if (ok) {
        map = p->texture_map(p, dst, b->dst.level,
                             PIPE_MAP_WRITE | (part ? PIPE_MAP_READ : PIPE_MAP_DISCARD_RANGE), &to,
                             &t);
        ok = map != NULL;
        for (unsigned z = 0; ok && z < (unsigned)to.depth; z++)
            for (unsigned y = 0; y < rows; y++) {
                uint8_t *out = map + z * t->layer_stride + (size_t)y * t->stride;
                const uint8_t *in = copy + z * layer + (size_t)y * row;
                if (part)
                    part_row(out, in, (unsigned)to.width, b->mask == PIPE_MASK_S);
                else
                    memcpy(out, in, row);
            }
        if (map)
            p->texture_unmap(p, t);
    }
    free(copy);
    return ok;
}
/* An unknown render outcome keeps the stage and its canonical lease. */
void poulsback_context_colour_copy_hold(struct poulsback_context *c, int error)
{
    if (c->colour_copy.held)
        return;
    struct pipe_resource *canonical = c->colour_copy.surface.texture;
    if (!c->colour_copy.leased)
        c->colour_copy.leased = !poulsback_resource_stage_begin(canonical, &c->base);
    if (c->colour_copy.leased)
        (void)poulsback_resource_stage_end(canonical, &c->base, true);
    c->colour_copy.held = true;
    c->colour_copy.error = error;
}

static void colour_copy_completed(const struct pipe_resource *image)
{
    poulsback_metrics_target_copy((uint64_t)util_format_get_stride(image->format, image->width0) *
                                  image->height0);
}

static int colour_copy(struct poulsback_context *c, bool store)
{
    const struct pipe_surface *s = &c->colour_copy.surface;
    struct pipe_resource *image = c->colour_copy.image;
    bool held = false;
    const int e = poulsback_resource_stage_copy(&c->base, s->texture, s->level, s->first_layer,
                                                image, store, &held);
    if (held || e == -EIO)
        poulsback_context_colour_copy_hold(c, e);
    return e ? POULSBACK_REFUSED(e) : 0;
}

int poulsback_context_colour_copy_load(struct poulsback_context *c)
{
    if (!c->colour_copy.image || c->fb.cbufs[0].texture != c->colour_copy.image)
        return 0;
    if (c->colour_copy.error) {
        c->refusal = "colour copy awaits publication";
        return -EOPNOTSUPP;
    }
    if (c->colour_copy.loaded)
        return 0;
    const int e = colour_copy(c, false);
    c->colour_copy.loaded = !e;
    if (!e)
        colour_copy_completed(c->colour_copy.image);
    if (c->colour_copy.held)
        fail(c, e);
    if (e && !c->colour_copy.held && !poulsback_context_capacity(e)) {
        c->refusal = "colour copy load refused";
        return -EOPNOTSUPP;
    }
    return e;
}

int poulsback_context_colour_copy_store(struct poulsback_context *c)
{
    if (c->colour_copy.held)
        return c->colour_copy.error;
    if (c->frame)
        return 0;
    if (!c->colour_copy.written) {
        c->colour_copy.loaded = false;
        return 0;
    }
    struct pipe_resource *canonical = c->colour_copy.surface.texture;
    int e = c->error;
    if (e) {
        poulsback_context_colour_copy_hold(c, e);
        return e;
    }
    if (!c->colour_copy.leased) {
        e = poulsback_resource_stage_begin(canonical, &c->base);
        c->colour_copy.leased = !e;
        if (e)
            (void)POULSBACK_REFUSED(e);
        if (e == -EIO) {
            c->colour_copy.held = true;
            c->colour_copy.error = e;
            return e;
        }
    }
    if (!e)
        e = colour_copy(c, true);
    if (!e) {
        e = poulsback_resource_stage_end(canonical, &c->base, false);
        if (e) {
            (void)POULSBACK_REFUSED(e);
            poulsback_context_colour_copy_hold(c, e);
        } else {
            c->colour_copy.leased = c->colour_copy.written = c->colour_copy.loaded = false;
            colour_copy_completed(c->colour_copy.image);
        }
    }
    c->colour_copy.error = e;
    return e;
}
static void blit_skip(struct poulsback_context *c, const char *why);
/* Between buffers: the resource layer's. */
static void copy_region(struct pipe_context *p, struct pipe_resource *dst, unsigned dst_level,
                        unsigned dstx, unsigned dsty, unsigned dstz, struct pipe_resource *src,
                        unsigned src_level, const struct pipe_box *box)
{
    if (!dst || !src || !box || dst->target == PIPE_BUFFER || src->target == PIPE_BUFFER) {
        ctx(p)->resource_copy(p, dst, dst_level, dstx, dsty, dstz, src, src_level, box);
        return;
    }
    if (!pending_used(ctx(p), src) || !pending_used(ctx(p), dst))
        return;
    /* a raw copy: the formats are equal, none is converted */
    if (dst->format != src->format) {
        blit_skip(ctx(p), "a texture copy between two formats");
        return;
    }
    const struct pipe_blit_info copy = {
        .dst = {.resource = dst,
                .level = dst_level,
                .box = {.x = (int)dstx,
                        .width = box->width,
                        .y = (int)dsty,
                        .height = box->height,
                        .z = (int16_t)dstz,
                        .depth = box->depth},
                .format = dst->format},
        .src = {.resource = src, .level = src_level, .box = *box, .format = src->format},
        .mask = ~0u};
    if (!cpu_copy(p, &copy))
        blit_skip(ctx(p), "a texture copy the CPU path refused");
    else
        poulsback_resource_shadow_dirty(dst, dst_level, dst_level);
}
static void blitter_save(struct poulsback_context *c)
{
    void *states[PIPE_MAX_SAMPLERS];
    struct pipe_sampler_view *views[PIPE_MAX_SAMPLERS];
    unsigned n;
    static void (*const save[])(struct blitter_context *, void *) = {
        util_blitter_save_vertex_elements, util_blitter_save_vertex_shader,
        util_blitter_save_rasterizer,      util_blitter_save_fragment_shader,
        util_blitter_save_blend,           util_blitter_save_depth_stencil_alpha};
    static const enum state_kind kinds[] = {ELEMENTS, VS, RASTER, FS, BLEND, DEPTH};
    for (unsigned i = 0; i < ARRAY_SIZE(kinds); i++)
        save[i](c->blitter, c->bound[kinds[i]]);
    util_blitter_save_vertex_buffers(c->blitter, c->vb, c->vb_count);
    /* the caller's, which the restore sets again (a wide stage's are moved from them) */
    util_blitter_save_viewport(c->blitter, &c->wide.viewport);
    util_blitter_save_scissor(c->blitter, &c->wide.scissor);
    util_blitter_save_stencil_ref(c->blitter, &c->stencil_ref);
    util_blitter_save_sample_mask(c->blitter, c->sample_mask, c->min_samples);
    /* as st gave it, not the images that stand for it: the restore binds it again */
    util_blitter_save_framebuffer(c->blitter, &c->bound_fb);
    n = poulsback_sampler_fragment_bound(c->samplers, states, views);
    util_blitter_save_fragment_sampler_states(c->blitter, n, states);
    util_blitter_save_fragment_sampler_views(c->blitter, n, views);
}
static bool depth_copy_surface(struct pipe_resource *r, const struct pipe_screen *screen)
{
    struct poulsback_depth_capture_description depth;
    return r && r->screen == screen && r->target == PIPE_TEXTURE_2D &&
           !poulsback_resource_depth_capture_description(r, &depth);
}

/* The planes of Z16 and Z24X8 are the same and have no stencil: either is copied into
 * either. A Z24S8 one is copied into a Z24S8 one alone. */
static bool plain_depth(enum pipe_format format)
{
    return format == PIPE_FORMAT_Z16_UNORM || format == PIPE_FORMAT_Z24X8_UNORM;
}
static bool depth_copy_formats(enum pipe_format src, enum pipe_format dst)
{
    return (plain_depth(src) && plain_depth(dst)) ||
           (src == PIPE_FORMAT_Z24_UNORM_S8_UINT && dst == src);
}

static bool depth_copy_supported(const struct poulsback_context *c,
                                 const struct pipe_blit_info *info)
{
    return !c->depth_copy && !c->query_active && !c->mipmap_pass && info->mask == PIPE_MASK_Z &&
           copy_options(info) && info->filter == PIPE_TEX_FILTER_NEAREST && !info->sample0_only &&
           !info->render_condition_enable && !info->src.level && !info->dst.level &&
           depth_copy_formats(info->src.format, info->dst.format) &&
           depth_copy_surface(info->src.resource, c->base.screen) &&
           /* the copy samples the source's planes as rows: tiled ones (a failed untile) are not */
           !poulsback_resource_depth_tiled(info->src.resource) &&
           depth_copy_surface(info->dst.resource, c->base.screen) &&
           box_inside(&info->src.box, info->src.resource) &&
           box_inside(&info->dst.box, info->dst.resource);
}

/* util_blitter's rectangle is a fan of four vertices. */
bool poulsback_context_depth_copy_draw(const struct poulsback_context *c,
                                       const struct pipe_draw_info *info,
                                       const struct pipe_draw_start_count_bias *draws, unsigned n)
{
    return c->depth_copy && poulsback_context_depth_only(c) &&
           c->fb.zsbuf.texture == c->depth_copy->dst.resource &&
           info->mode == MESA_PRIM_TRIANGLE_FAN && !info->index_size && info->instance_count == 1 &&
           n == 1 && !draws[0].start && draws[0].count == 4;
}

/* Whether B writes every texel of its destination level opaquely. */
static bool blit_covers(const struct pipe_blit_info *b)
{
    const struct pipe_resource *d = b->dst.resource, *s = b->src.resource;
    const struct util_format_description *f = util_format_description(b->dst.format),
                                         *g = d ? util_format_description(d->format) : NULL;
    return d && s && d != s && f && g && !util_format_is_depth_or_stencil(d->format) &&
           !(b->mask & ~(0u | PIPE_MASK_RGBA)) && util_format_colormask_full(f, b->mask) &&
           util_format_colormask_full(g, b->mask) && unmodified(b) && !b->render_condition_enable &&
           (d->target == PIPE_TEXTURE_2D || d->target == PIPE_TEXTURE_RECT) && d->array_size == 1 &&
           d->depth0 == 1 && d->nr_samples <= 1 && d->nr_storage_samples <= 1 &&
           s->nr_samples <= 1 && b->dst.level <= d->last_level && !b->dst.box.x && !b->dst.box.y &&
           !b->dst.box.z && b->dst.box.depth == 1 &&
           b->dst.box.width == (int)MAX2(d->width0 >> b->dst.level, 1u) &&
           b->dst.box.height == (int)MAX2(d->height0 >> b->dst.level, 1u);
}
/* ALPHA_FREE: the target stores no alpha, so a forced 1.0 makes no difference. */
static bool plain_read(const struct sgx535_fs_sampler *form, bool alpha_free)
{
    static const uint8_t place[4] = {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_B,
                                     SGX535_FS_SWIZZLE_A};
    struct sgx535_fs_sampler rest = *form;
    for (unsigned i = 0; i < 4; i++)
        if (form->swizzle[i] != place[i] && form->swizzle[i] != SGX535_FS_SWIZZLE_SAME &&
            !(i == 3 && alpha_free && form->swizzle[i] == SGX535_FS_SWIZZLE_ONE))
            return false;
    memset(rest.swizzle, 0, sizeof(rest.swizzle));
    static const struct sgx535_fs_sampler none;
    return !memcmp(&rest, &none, sizeof(none));
}
/* NULL: the background object can sample unit 0 in place of util_blitter's rectangle; else why not.
 * util_blitter's coordinates are normalized: it reads through TXF only from GLSL 1.30 on. */
const char *poulsback_context_utility_sample(const struct poulsback_context *c,
                                             const struct poulsback_fragment *fragment,
                                             const struct poulsback_fragment_texture *unit0,
                                             uint8_t counter, struct poulsback_frame_sample *out)
{
    const bool level = poulsback_context_mipmap_target(c);
    if (!level && !poulsback_context_cover_target(c))
        return "not a level or a covering copy";
    if (level && c->mipmap_pass->tail_offset)
        return "a mipmap tail pass";
    const struct pipe_blit_info *b = level ? NULL : c->cover_copy;
    const struct pipe_resource *target = level ? c->mipmap_pass->resource : b->dst.resource;
    uint32_t readers;
    if (counter)
        return "a counted query";
    if (poulsback_fragment_samplers(fragment) != 1u)
        return "not unit 0 alone";
    if (poulsback_fragment_unit_varying(fragment, 0, &readers) < 0 || readers != 1u)
        return "not one varying read";
    if (poulsback_fragment_reads_color(fragment) || poulsback_fragment_fog(fragment))
        return "colour or fog";
    if (!plain_read(&unit0->form, !util_format_has_alpha(target->format)))
        return "not a plain read";
    /* The background object writes the texel as read; an R8G8 target needs R and B exchanged. */
    if (poulsback_scene_color_swap_rb(target->format) ||
        poulsback_scene_color_swap_rb(c->fb.cbufs[0].format))
        return "an R8G8 target";
    *out = (struct poulsback_frame_sample){unit0->words, {0.0f, 1.0f, 0.0f, 1.0f}};
    if (!b)
        return NULL;
    if (b->src.resource->target != PIPE_TEXTURE_2D || b->src.box.depth != 1 || b->src.box.z)
        return "not a 2D source";
    const struct pipe_box *box = &b->src.box;
    const int edge[4] = {box->x, box->x + box->width, box->y, box->y + box->height};
    for (unsigned i = 0; i < 4; i++)
        out->uv[i] = (float)edge[i] /
                     (float)u_minify(i < 2 ? b->src.resource->width0 : b->src.resource->height0,
                                     b->src.level);
    return NULL;
}
/* Whether B covers a quarter of its destination's level or more. */
static bool wide_blit(const struct pipe_blit_info *b)
{
    const struct pipe_resource *d = b->dst.resource;
    return 4u * (uint64_t)abs(b->dst.box.width) * (unsigned)abs(b->dst.box.height) >=
           (uint64_t)u_minify(d->width0, b->dst.level) * u_minify(d->height0, b->dst.level);
}
/* One util_blitter rectangle on this context's own state objects. */
static void blitter_pass(struct poulsback_context *c, const struct pipe_blit_info *info,
                         bool depth_copy)
{
    blitter_save(c);
    if (depth_copy) {
        c->depth_copy = info;
        POULSBACK_TRACE("depth copy: packed source %d,%d destination %d,%d extent %dx%d\n",
                        info->src.box.x, info->src.box.y, info->dst.box.x, info->dst.box.y,
                        info->dst.box.width, info->dst.box.height);
    }
    c->cover_copy = !depth_copy && blit_covers(info) ? info : NULL;
    c->small_blit = !wide_blit(info);
    poulsback_ws_render_utility(c->render, true);
    util_blitter_blit(c->blitter, info, NULL);
    poulsback_ws_render_utility(c->render, false);
    c->cover_copy = NULL;
    c->small_blit = false;
    if (depth_copy)
        c->depth_copy = NULL;
    /* a cleared frame the copy's draw did not join ends here, dropped, before other work
     * could join it */
    if (c->frame_cover && !poulsback_ws_render_draws(c->render))
        poulsback_context_outcome(c, poulsback_context_flush_frame(c), POULSBACK_METRICS_BLIT);
    c->frame_cover = false;
}

/* A frame cannot sample the depth it writes. A copy within one attachment
 * takes two packed copies through a private attachment of the same class. */
static bool depth_copy_within(struct poulsback_context *c, const struct pipe_blit_info *info)
{
    const struct pipe_resource *r = info->src.resource;
    const struct pipe_resource template = {.target = r->target,
                                           .format = r->format,
                                           .width0 = r->width0,
                                           .height0 = r->height0,
                                           .depth0 = 1,
                                           .array_size = 1,
                                           .usage = PIPE_USAGE_DEFAULT,
                                           .bind =
                                               PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *middle = c->base.screen->resource_create(c->base.screen, &template);
    if (!middle)
        return false;
    struct pipe_blit_info pass = *info;
    pass.dst.resource = middle;
    pass.dst.box = info->src.box;
    const unsigned dropped = c->capacity[CAPACITY_DROP];
    blitter_pass(c, &pass, true);
    if (!c->error && !*c->blitter_refusal && poulsback_ws_render_draws(c->render))
        poulsback_context_outcome(c, poulsback_context_flush_frame(c), POULSBACK_METRICS_BLIT);
    /* A first pass skipped or dropped leaves the temporary unwritten: the second is not made. */
    if (!*c->blitter_refusal && c->capacity[CAPACITY_DROP] != dropped)
        *c->blitter_refusal = "a copy within one attachment whose first pass was dropped";
    if (!c->error && !*c->blitter_refusal) {
        pass = *info;
        pass.src.resource = middle;
        pass.src.box = info->src.box;
        blitter_pass(c, &pass, true);
    }
    pipe_resource_reference(&middle, NULL);
    return true;
}

enum blitter_route { ROUTE_DRAW, ROUTE_PACKED, ROUTE_WITHIN, ROUTE_NONE };
static enum blitter_route blitter_route(struct poulsback_context *c,
                                        const struct pipe_blit_info *info)
{
    if (info->src.resource != info->dst.resource || !(info->mask & PIPE_MASK_Z))
        return depth_copy_supported(c, info) ? ROUTE_PACKED : ROUTE_DRAW;
    /* The source is detiled before the route is chosen. The ordinary draw would sample its own
     * bound depth: never that route. */
    untile(&c->base, info->src.resource);
    return depth_copy_supported(c, info) ? ROUTE_WITHIN : ROUTE_NONE;
}

/* A scaled, flipped or converting blit: Mesa's util_blitter, its draw on
 * this context's own state objects. False: no draw, or one refused for *WHY, and the CPU may
 * copy. */
static bool blitter_blit(struct poulsback_context *c, const struct pipe_blit_info *info,
                         const char **why)
{
    if (!c->blitter && !(c->blitter = util_blitter_create(&c->base)))
        return false;
    if (!util_blitter_is_blit_supported(c->blitter, info))
        return false;
    const enum blitter_route route = blitter_route(c, info);
    const char *refusal = NULL;
    bool drawn = true;
    if (route == ROUTE_NONE)
        return false;
    /* the frame open before a copy of two passes is submitted first, so that what is skipped or
     * dropped in them is their own; what it loses are draws, not the blit */
    if (route == ROUTE_WITHIN && !c->error && poulsback_ws_render_draws(c->render))
        poulsback_context_outcome(c, poulsback_context_flush_frame(c), POULSBACK_METRICS_DRAW);
    c->blitter_refusal = &refusal;
    if (route == ROUTE_WITHIN)
        drawn = depth_copy_within(c, info);
    else
        blitter_pass(c, info, route == ROUTE_PACKED);
    c->blitter_refusal = NULL;
    if (refusal)
        *why = refusal;
    return c->error || (drawn && !refusal);
}

/* Every level is checked before the first job. */
static bool mipmap_spans(const struct sgx535_texture_layout *layout, unsigned width,
                         unsigned height, unsigned last)
{
    uint64_t offset = 0;
    const bool stride = layout->type == SGX535_TEXTYPE_STRIDE;
    /* (the passes know the order of a chain that is twiddled as a whole, not in tiles) */
    if ((!stride && (layout->type != SGX535_TEXTYPE_2D || layout->tile || width != height)) ||
        layout->planes != 1 || layout->levels <= last || layout->width != width ||
        layout->height != height || layout->element_bytes != 4)
        return false;
    for (unsigned level = 0; level <= last; level++) {
        const uint32_t w = MAX2(width >> level, 1u), h = MAX2(height >> level, 1u);
        const uint32_t pitch = stride ? ((w + 31u) & ~31u) * 4u : w * 4u;
        const uint64_t bytes = (uint64_t)pitch * h;
        if (layout->level_offset[level] != offset || layout->level_bytes[level] != bytes ||
            (stride && layout->level_pitch[level] != pitch))
            return false;
        offset += bytes;
    }
    return offset <= layout->size;
}

static int mipmap_stride_forms(struct poulsback_context *c, struct pipe_resource *r,
                               const struct sgx535_texture_layout *layout, unsigned base,
                               unsigned last)
{
    const struct sgx535_texture_sampler sampler = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE},
        .min_filter = SGX535_FILTER_LINEAR,
        .mag_filter = SGX535_FILTER_LINEAR};
    struct poulsback_ws_image *image = NULL;
    uint32_t handle;
    uint64_t va = 0;
    int e = poulsback_resource_image_acquire(r, &image);
    if (!e)
        e = poulsback_ws_image_gpu(image, &handle, &va);
    if (!e && (va > UINT32_MAX || (uint64_t)layout->size > (uint64_t)UINT32_MAX + 1u - va))
        e = -EOPNOTSUPP;
    for (unsigned level = base; !e && level <= last; level++) {
        const struct sgx535_texture_view view = {level, level, 0};
        struct sgx_texture_words words;
        if (sgx_frame_core_of(c->core)->texture_words(layout, &sampler, &view, (uint32_t)va,
                                                      &words) != SGX535_TEXTURE_OK ||
            (level > base && poulsback_context_level_target(c, r, level, 0)))
            e = -EOPNOTSUPP;
    }
    if (image) {
        const int drop = poulsback_ws_image_unref(image);
        if (!e)
            e = drop;
    }
    return e;
}

static bool mipmap_storage_fits(struct pipe_resource *r, uint64_t end)
{
    uint64_t bytes;
    return !poulsback_resource_storage_size(r, &bytes) && end <= bytes;
}

static nir_def *mipmap_tail_sample(nir_builder *b, nir_def *coord)
{
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = 0;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}

/* Taps 2 texels apart on texel corners. The unit truncates the bilinear fraction to 1/64 texel: a
 * bias of 1/128 texel keeps it at 32/64 for any smaller interpolation error. */
static float mipmap_tail_tap(unsigned i, unsigned k)
{
    return (float)(2 * (int)i + 1 - (int)k) / 32.0f + 1.0f / (128.0f * 32.0f);
}

static nir_loop *mipmap_tail_axis_begin(nir_builder *b, nir_variable *idx, nir_variable *coord,
                                        nir_def *start, unsigned k)
{
    nir_store_var(b, idx, nir_imm_int(b, 0), 1);
    nir_store_var(b, coord, start, 1);
    nir_loop *loop = nir_push_loop(b);
    loop->control = nir_loop_control_dont_unroll;
    nir_push_if(b, nir_ige(b, nir_load_var(b, idx), nir_imm_int(b, (int)k)));
    nir_jump(b, nir_jump_break);
    nir_pop_if(b, NULL);
    return loop;
}

static void mipmap_tail_axis_end(nir_builder *b, nir_loop *loop, nir_variable *idx,
                                 nir_variable *coord)
{
    nir_store_var(b, coord, nir_fadd_imm(b, nir_load_var(b, coord), 1.0f / 16.0f), 1);
    nir_store_var(b, idx, nir_iadd_imm(b, nir_load_var(b, idx), 1), 1);
    nir_pop_loop(b, loop);
}

/* Level 16/K as the average of K x K bilinear taps of the 32 x 32 level. K = 16 loops to fit the
 * instruction limit: the tail job holds one capped loop draw, within SGX535_LOOP_JOB: mipmap
 * passes skip the loop split. */
static void *mipmap_tail_fs_create(struct poulsback_context *c, unsigned k)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "pb-mip-tail");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_def *u = nir_channel(&b, uv, 0);
    nir_def *v = nir_channel(&b, uv, 1);
    nir_def *result;

    if (k <= 8u) {
        /* straight-line taps: no capped loop, so they add nothing to the job's loop budget */
        nir_def *sum = NULL;
        for (unsigned y = 0; y < k; y++) {
            nir_def *ty = nir_fadd_imm(&b, v, mipmap_tail_tap(y, k));
            for (unsigned x = 0; x < k; x++) {
                nir_def *tx = nir_fadd_imm(&b, u, mipmap_tail_tap(x, k));
                nir_def *sample = mipmap_tail_sample(&b, nir_vec2(&b, tx, ty));
                sum = sum ? nir_fadd(&b, sum, sample) : sample;
            }
        }
        result = nir_fmul_imm(&b, sum, 1.0f / (float)(k * k));
    } else {
        nir_def *start_x = nir_fadd_imm(&b, u, mipmap_tail_tap(0, k));
        nir_def *start_y = nir_fadd_imm(&b, v, mipmap_tail_tap(0, k));
        nir_variable *acc = nir_local_variable_create(b.impl, glsl_vec4_type(), "acc");
        nir_variable *iy = nir_local_variable_create(b.impl, glsl_int_type(), "iy");
        nir_variable *ix = nir_local_variable_create(b.impl, glsl_int_type(), "ix");
        nir_variable *cy = nir_local_variable_create(b.impl, glsl_float_type(), "cy");
        nir_variable *cx = nir_local_variable_create(b.impl, glsl_float_type(), "cx");
        nir_store_var(&b, acc, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f), 15);
        nir_loop *outer = mipmap_tail_axis_begin(&b, iy, cy, start_y, k);
        nir_loop *inner = mipmap_tail_axis_begin(&b, ix, cx, start_x, k);
        nir_def *sample =
            mipmap_tail_sample(&b, nir_vec2(&b, nir_load_var(&b, cx), nir_load_var(&b, cy)));
        nir_store_var(&b, acc, nir_fadd(&b, nir_load_var(&b, acc), sample), 15);
        mipmap_tail_axis_end(&b, inner, ix, cx);
        mipmap_tail_axis_end(&b, outer, iy, cy);
        result = nir_fmul_imm(&b, nir_load_var(&b, acc), 1.0f / (float)(k * k));
    }
    nir_store_output(&b, result, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_lower_vars_to_ssa(b.shader);
    nir_shader_gather_info(b.shader, b.impl);
    const struct pipe_shader_state state = {.type = PIPE_SHADER_IR_NIR, .ir.nir = b.shader};
    struct state *s = create_fs(&c->base, &state);
    if (!s)
        return NULL;
    if (s->u.fs.refused) {
        delete_fs(&c->base, s);
        return NULL;
    }
    return s;
}

static bool mipmap_tail_shaders(struct poulsback_context *c)
{
    static const unsigned ks[4] = {2u, 4u, 8u, 16u};
    for (unsigned i = 0; i < ARRAY_SIZE(ks); i++) {
        if (!c->mipmap_tail_fs[i])
            c->mipmap_tail_fs[i] = mipmap_tail_fs_create(c, ks[i]);
        if (!c->mipmap_tail_fs[i])
            return false;
    }
    return true;
}

/* Levels 16 x 16 to 1 x 1 of a square twiddled chain in one 32 x 32 job: in Morton order the
 * squares at y 0, 16, 24, 28 and 30 land on the packed mip tail's own bytes. */
static unsigned mipmap_tail_pass(struct poulsback_context *c, struct pipe_resource *r,
                                 const struct sgx535_texture_layout *layout, unsigned tail_base,
                                 struct pipe_sampler_view *src_view)
{
    static const unsigned sizes[5] = {16u, 8u, 4u, 2u, 1u};
    static const unsigned y_offs[5] = {0u, 16u, 24u, 28u, 30u};
    const bool query_paused = c->query_paused, have_viewport = c->have_viewport;
    struct pipe_framebuffer_state caller_fb = {0};
    struct pipe_surface dst;
    util_blitter_default_dst_texture(&dst, r, tail_base - 1u, 0);
    struct pipe_framebuffer_state tail_fb = {.width = 32u, .height = 32u, .nr_cbufs = 1u};
    tail_fb.cbufs[0] = dst;
    struct poulsback_mipmap_pass pass = {.resource = r,
                                         .level = tail_base - 1u,
                                         .tail_offset = layout->level_offset[tail_base],
                                         .tail_span = 4096u,
                                         .expected_draws = 5u};
    const struct pipe_box from = {.width = 32, .height = 32, .depth = 1};

    util_copy_framebuffer_state(&caller_fb, &c->bound_fb);
    c->mipmap_pass = &pass;
    framebuffer(&c->base, &tail_fb);
    if (!c->error) {
        pass.tail_open = true;
        poulsback_ws_render_utility(c->render, true);
        for (unsigned i = 0; i < 5u && !c->error && !pass.draw_error; i++) {
            const struct pipe_box to = {.x = 0,
                                        .y = (int)y_offs[i],
                                        .width = (int)sizes[i],
                                        .height = (int)sizes[i],
                                        .depth = 1};
            void *fs = i ? c->mipmap_tail_fs[i - 1u] : NULL;
            blitter_save(c);
            util_blitter_blit_generic(c->blitter, &dst, &to, src_view, &from, r->width0, r->height0,
                                      PIPE_MASK_RGBA, PIPE_TEX_FILTER_LINEAR, NULL, false, false, 0,
                                      fs);
        }
        poulsback_ws_render_utility(c->render, false);
        pass.tail_open = false;
    }
    framebuffer(&c->base, &caller_fb);
    util_unreference_framebuffer_state(&caller_fb);
    c->mipmap_pass = NULL;
    c->query_paused = query_paused;
    c->have_viewport = have_viewport;
    if (pass.job_id) {
        POULSBACK_TRACE("mipmap: tail 32x32 at level %u (L%u..L%u) GPU submit %llu\n", tail_base,
                        tail_base, tail_base + 4u, (unsigned long long)pass.job_id);
        return 5u;
    }
    if (!c->error)
        POULSBACK_TRACE("mipmap: tail at level %u queued nothing: CPU route\n", tail_base);
    return 0;
}

/* A BGRX8 level is written in the PBE's B8G8R8A8 form: X takes the 1.0 its source returns, which X8
 * sampling ignores. */
static bool generate_mipmap(struct pipe_context *p, struct pipe_resource *r,
                            enum pipe_format format, unsigned base, unsigned last,
                            unsigned first_layer, unsigned last_layer)
{
    const unsigned binds = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
    struct poulsback_context *c = ctx(p);
    struct sgx535_texture_layout layout;
    struct pipe_sampler_view *views[SGX535_TEXTURE_MAX_LEVELS - 1] = {0};
    unsigned submitted = 0;
    const struct pipe_blit_info info = {
        .src = {.resource = r, .format = format},
        .dst = {.resource = r, .format = format},
        .mask = PIPE_MASK_RGBA,
        .filter = PIPE_TEX_FILTER_LINEAR,
    };

    if (c->error)
        return false;
    if (poulsback_context_framebuffer_ready(c))
        return false;
    if (!pending_used(c, r))
        return false;
    if (!r || r->screen != p->screen || base >= last || last > ARRAY_SIZE(views) || first_layer ||
        last_layer ||
        (format != PIPE_FORMAT_B8G8R8A8_UNORM && format != PIPE_FORMAT_B8G8R8X8_UNORM) ||
        r->format != format || r->target != PIPE_TEXTURE_2D || r->array_size != 1 ||
        r->depth0 != 1 || r->last_level < last || r->nr_samples > 1 || r->nr_storage_samples > 1 ||
        (r->bind & binds) != binds || poulsback_resource_texture(r, &layout) ||
        !mipmap_spans(&layout, r->width0, r->height0, last))
        goto cpu;
    if (layout.type == SGX535_TEXTYPE_STRIDE) {
        const int e = mipmap_stride_forms(c, r, &layout, base, last);
        if (e && e != -EOPNOTSUPP) {
            fail(c, e);
            return false;
        }
        if (e)
            goto cpu;
    }
    if (!mipmap_storage_fits(r, (uint64_t)layout.level_offset[last] + layout.level_bytes[last]))
        goto cpu;
    if (!c->blitter && !(c->blitter = util_blitter_create(p)))
        goto cpu;
    if (c->error)
        return false;
    if (!util_blitter_is_blit_supported(c->blitter, &info))
        goto cpu;
    const unsigned tail_base = last >= 5u ? last - 4u : 0u;
    /* a 2D layout that mipmap_spans admitted is square and power-of-two (NPOT 2D is strided) */
    const bool tail = layout.type == SGX535_TEXTYPE_2D && r->width0 >= 32u &&
                      last + 1u == layout.levels && base < tail_base &&
                      !(layout.level_offset[tail_base] & 4095u) &&
                      mipmap_storage_fits(r, (uint64_t)layout.level_offset[tail_base] + 4096u) &&
                      mipmap_tail_shaders(c);
    if (c->error)
        return false;
    const unsigned view_end = tail ? tail_base : last;
    for (unsigned level = base; level < view_end; level++) {
        struct pipe_sampler_view template;
        util_blitter_default_src_texture(c->blitter, &template, r, level);
        if (poulsback_sampler_view_create(c->samplers, r, &template, &views[level]))
            goto release;
    }

    p->flush(p, NULL, 0);
    if (c->colour_copy.written)
        goto release;
    const unsigned single_last = tail ? tail_base - 1u : last;
    for (unsigned level = base + 1; !c->error && level <= single_last; level++) {
        const unsigned width = MAX2(r->width0 >> level, 1u), height = MAX2(r->height0 >> level, 1u);
        const unsigned src_width = MAX2(r->width0 >> (level - 1u), 1u),
                       src_height = MAX2(r->height0 >> (level - 1u), 1u);
        const struct pipe_box to = {.width = (int)width, .height = (int)height, .depth = 1};
        const struct pipe_box from = {.width = (int)MIN2(2u * width, src_width),
                                      .height = (int)MIN2(2u * height, src_height),
                                      .depth = 1};
        const bool query_paused = c->query_paused, have_viewport = c->have_viewport;
        struct poulsback_mipmap_pass pass = {.resource = r, .level = level};
        struct pipe_surface dst;
        util_blitter_default_dst_texture(&dst, r, level, 0);
        c->mipmap_pass = &pass;
        blitter_save(c);
        poulsback_ws_render_utility(c->render, true);
        util_blitter_blit_generic(c->blitter, &dst, &to, views[level - 1], &from, r->width0,
                                  r->height0, info.mask, info.filter, NULL, false, false, 0, NULL);
        poulsback_ws_render_utility(c->render, false);
        c->mipmap_pass = NULL;
        c->query_paused = query_paused;
        c->have_viewport = have_viewport;
        if (pass.job_id) {
            submitted++;
            POULSBACK_TRACE("mipmap: %ux%u to %ux%u GPU submit %llu\n", (unsigned)from.width,
                            (unsigned)from.height, width, height, (unsigned long long)pass.job_id);
        } else if (!c->error) {
            /* Nothing was queued: the CPU makes the whole range. */
            POULSBACK_TRACE("mipmap: level %u queued nothing after %u GPU levels: CPU route\n",
                            level, submitted);
        }
        if (c->error || !pass.job_id)
            break;
    }
    if (!c->error && tail && submitted == single_last - base)
        submitted += mipmap_tail_pass(c, r, &layout, tail_base, views[tail_base - 1u]);
release:
    if (submitted)
        poulsback_resource_shadow_dirty(r, base + 1u, base + submitted);
    for (unsigned level = base; level < view_end; level++)
        pipe_sampler_view_reference(&views[level], NULL);
    if (c->error || (c->colour_copy.written && r == c->colour_copy.surface.texture))
        return false;
    if (submitted == last - base)
        return true;
cpu:
    /* after the levels already submitted: the resource layer waits for their jobs */
    return !scene_access(p, r) && !c->error &&
           poulsback_resource_generate_mipmap(p, r, format, base, last, first_layer, last_layer);
}
/* One line per reason in turn; the context goes on. */
static void blit_skip(struct poulsback_context *c, const char *why)
{
    poulsback_metrics_skipped(POULSBACK_METRICS_BLIT, why);
    poulsback_context_debug_skip(c, "blit", why);
    if (c->blit_refusal != why)
        fprintf(stderr, "poulsback: blit skipped: %s\n", why);
    c->blit_refusal = why;
}
/* Whether util_blitter's draw has a form for its destination: it writes no stencil, and a colour
 * target needs a render form, the render-target bind and target words in every layer. */
static bool blitter_reaches(const struct poulsback_context *c, const struct pipe_blit_info *b)
{
    struct pipe_resource *r = b->dst.resource;
    const int layers = abs(b->dst.box.depth) ? abs(b->dst.box.depth) : 1;
    const struct pipe_surface surface = {
        .texture = r, .format = b->dst.format, .level = b->dst.level};
    if (!r || (b->mask & PIPE_MASK_S))
        return false;
    /* a source over 2048 (a wide window copied into a texture) has no sampler form: the CPU copies
     * it */
    if (b->src.resource && (b->src.resource->width0 > 2048 || b->src.resource->height0 > 2048))
        return false;
    /* nor has a destination over 2048 a frame, without the 2D core that moves the wide stage */
    if ((r->width0 > 2048 || r->height0 > 2048) && !poulsback_ws_render_has_2d(c->render))
        return false;
    if (!(b->mask & PIPE_MASK_RGBA))
        return true;
    if (!(r->bind & PIPE_BIND_RENDER_TARGET) || !poulsback_surface_form(&surface))
        return false;
    for (int z = 0; z < layers; z++)
        if (poulsback_context_level_target(c, r, b->dst.level, (unsigned)(b->dst.box.z + z)))
            return false;
    return true;
}
/* WHY: the reason where util_blitter has no draw; the reason of a refused draw stands for it. */
static void blit_other(struct poulsback_context *c, const struct pipe_blit_info *info,
                       const char *why)
{
    if (!info ||
        !((blitter_reaches(c, info) && blitter_blit(c, info, &why)) || cpu_copy(&c->base, info)))
        blit_skip(c, why);
}
/* Whether R is a square that the 3D core draws into in place. */
static bool drawn_square(const struct poulsback_context *c, struct pipe_resource *r)
{
    struct sgx535_texture_layout layout;
    return poulsback_texture_drawn_square(c->core, r) && !poulsback_resource_texture(r, &layout) &&
           layout.type == SGX535_TEXTYPE_2D;
}
/* Whether the plain copy B, which involves a texture in EMGD's layouts, is the 3D core's: one from or
 * into a square that it draws into in place, where the CPU would wait for the job that drew it. But
 * a job loads and stores all of a destination in these layouts, so a small box is the CPU's, also
 * into a square that is still rows, as the draw would twiddle it. So is a volume, whose whole mip a
 * draw rewrites for each slice. */
static bool copy_drawn(const struct poulsback_context *c, const struct pipe_blit_info *b)
{
    struct pipe_resource *d = b->dst.resource, *s = b->src.resource;
    return d != s && d->target != PIPE_TEXTURE_3D && (drawn_square(c, d) || drawn_square(c, s)) &&
           (wide_blit(b) ||
            (poulsback_resource_texture(d, NULL) && !poulsback_texture_drawn_square(c->core, d)));
}
/* An unscaled whole-pixel copy is a 2D-core job in this context's order; the CPU does not wait. A
 * copy that involves a texture in EMGD's layouts goes through the CPU, but for copy_drawn()'s. Those
 * and any other blit are util_blitter's where its draw reaches the destination, else the CPU's
 * (flipped, converting, depth and stencil), or skipped. */
static void blit(struct pipe_context *p, const struct pipe_blit_info *info)
{
    struct poulsback_context *c = ctx(p);
    enum poulsback_publication publication;
    int e;
    if (c->error)
        return;
    if (info && info->dst.resource) {
        if (info->src.resource != info->dst.resource && wide_blit(info))
            poulsback_resource_target(info->dst.resource);
        poulsback_resource_shadow_disqualify(info->dst.resource);
    }
    if (info && (!pending_used(c, info->src.resource) || !pending_used(c, info->dst.resource)))
        return;
    if (info) {
        poulsback_context_swap_depth_accessed(c, info->src.resource);
        poulsback_context_swap_depth_accessed(c, info->dst.resource);
    }
    e = poulsback_context_framebuffer_ready(c);
    if (e) {
        poulsback_context_outcome(c, e, POULSBACK_METRICS_BLIT);
        return;
    }
    if (info && info->mask == PIPE_MASK_S) {
        blit_other(c, info, "a stencil blit neither util_blitter nor the CPU takes");
        return;
    }
    /* a texture in EMGD's layouts: a plain copy is the CPU's unless the 3D core does it better */
    if (info && info->dst.resource && info->src.resource &&
        (!poulsback_resource_texture(info->dst.resource, NULL) ||
         !poulsback_resource_texture(info->src.resource, NULL))) {
        if (!(plain_copy(info) && !copy_drawn(c, info) && cpu_copy(p, info)))
            blit_other(c, info, "a blit of a texture neither util_blitter nor the CPU takes");
        return;
    }
    if (!info || !image_copy(info)) {
        blit_other(c, info, "a blit neither util_blitter nor the CPU takes");
        return;
    }
    if (scene_access(p, info->src.resource) || scene_access(p, info->dst.resource) || c->error)
        return;
    e = image_copy_job(c, info->dst.resource, info->dst.box.x, info->dst.box.y, info->src.resource,
                       &info->src.box, &publication);
    /* a copy refused before submission (the 2D planner's refusal, capacity, or an operand this
     * thread has mapped) is util_blitter's; any other error stops the context */
    if (e && (publication != POULSBACK_PUBLICATION_NOT ||
              (e != -EOPNOTSUPP && e != -EBUSY && !poulsback_context_capacity(e))))
        fail(c, e);
    else if (e)
        blit_other(c, info,
                   "a blit the 2D core refused and neither util_blitter nor the CPU takes");
}
/* *F is output only: callers may pass it uninitialized. */
static void create_fence_fd(struct pipe_context *p, struct pipe_fence_handle **f, int fd,
                            enum pipe_fd_type type)
{
    (void)p;
    *f = type == PIPE_FD_TYPE_NATIVE_SYNC ? poulsback_fence_import(fd) : NULL;
}
/* There is no GPU-side wait. */
static void fence_server_sync(struct pipe_context *p, struct pipe_fence_handle *f, uint64_t value)
{
    /* held clears go first, as when the framebuffer change submitted them (pending clears) */
    pending_outcome(ctx(p), poulsback_context_pending_commit(ctx(p), NULL));
    (void)value;
    /* An unknown outcome is no completion: the context stops. */
    if (!p->screen->fence_finish(p->screen, NULL, f, OS_TIMEOUT_INFINITE))
        fail(ctx(p), poulsback_fence_failure(f));
}
/* Unchanged, it keeps the open calls; changed, it ends them (ctx) and moves the serial. */
static bool serial_state(struct poulsback_context *c, bool changed)
{
    if (!changed) {
        kept(c);
        return false;
    }
    ctx(&c->base)->state_serial++;
    return true;
}
static void stencil_ref(struct pipe_context *p, const struct pipe_stencil_ref ref)
{
    struct poulsback_context *c = (struct poulsback_context *)p;
    if (serial_state(c, memcmp(&c->stencil_ref, &ref, sizeof(ref)) != 0))
        c->stencil_ref = ref;
}
static void sample_mask(struct pipe_context *p, unsigned mask)
{
    struct poulsback_context *c = (struct poulsback_context *)p;
    if (serial_state(c, c->sample_mask != mask))
        c->sample_mask = mask;
}
/* 0 and 1 both shade each pixel once (Mesa's clear quad sets 1). */
static void min_samples(struct pipe_context *p, unsigned count)
{
    ctx(p)->min_samples = count > 1 ? count : 0;
    ctx(p)->state_serial++;
}
static bool packed_current(const struct poulsback_context *c, const struct poulsback_packed *k)
{
    return k->serial == c->state_serial - c->object_serial && k->raster == c->bound[RASTER] &&
           k->blend == c->bound[BLEND] && k->depth == c->bound[DEPTH];
}
/* The bound state's entry: a state that neither has takes the older. */
static struct poulsback_packed *packed_now(struct poulsback_context *c)
{
    struct poulsback_packed *k = &c->packed[c->packed_at];
    if (k->seen == c->state_serial)
        return k;
    if (!packed_current(c, k)) {
        c->packed_at ^= 1u;
        k = &c->packed[c->packed_at];
        if (!packed_current(c, k)) {
            k->serial = c->state_serial - c->object_serial;
            k->raster = c->bound[RASTER], k->blend = c->bound[BLEND], k->depth = c->bound[DEPTH];
            k->state.valid = k->shape.valid = false;
        }
    }
    k->seen = c->state_serial;
    return k;
}
/* Cached per state (packed). NULL: a blend factor without a form. */
const struct poulsback_fragment_state *poulsback_context_fragment_state(struct poulsback_context *c,
                                                                        bool flat)
{
    struct poulsback_packed_state *k = &packed_now(c)->state;
    if (!k->valid || k->flat != flat) {
        static const struct pipe_blend_state no_colour;
        const bool depth_only = poulsback_context_depth_only(c);
        const struct pipe_blend_state *blend = depth_only ? &no_colour : &c->bound[BLEND]->u.blend;
        k->valid = true, k->flat = flat;
        k->ok =
            poulsback_fragment_state(&c->bound[RASTER]->u.raster, &c->bound[DEPTH]->u.depth, blend,
                                     &c->blend_color, &c->stencil_ref, &c->fb, flat, &k->state);
        if (depth_only)
            k->state.key.target = SGX535_FS_TARGET_B8G8R8A8;
        poulsback_context_wide_fragment(c, &k->state);
    }
    return k->ok ? &k->state : NULL;
}
int poulsback_context_draw_shape(struct poulsback_context *c, bool solid, bool flat, bool faces,
                                 const struct poulsback_frame_shape **shape)
{
    struct poulsback_packed_shape *k = &packed_now(c)->shape;
    const bool depth = c->scene_depth_target != NULL;
    /* points and lines are not faces: the MTE culls none of them */
    const bool unculled = !faces && c->bound[RASTER]->u.raster.cull_face != PIPE_FACE_NONE;
    if (!k->valid || k->solid != solid || k->flat != flat || k->clear != c->frame_clear ||
        k->depth != depth || k->unculled != unculled) {
        k->valid = true, k->solid = solid, k->flat = flat;
        k->clear = c->frame_clear, k->depth = depth, k->unculled = unculled;
        k->status = poulsback_context_frame_shape(c,
                                                  solid  ? POULSBACK_FRAME_SOLID
                                                  : flat ? POULSBACK_FRAME_FLAT
                                                         : POULSBACK_FRAME_SMOOTH,
                                                  poulsback_template_uniforms, false, &k->shape);
        if (unculled)
            k->shape.cull = POULSBACK_FRAME_CULL_NONE;
        k->refusal = c->refusal;
    }
    if (k->status)
        c->refusal = k->refusal;
    *shape = &k->shape;
    return k->status;
}
static void clip(struct pipe_context *p, const struct pipe_clip_state *s)
{
    struct poulsback_context *c = ctx(p);
    if (!s) {
        fail(c, -EINVAL);
        return;
    }
    /* never called (caps.clip_planes is 0): st puts the planes in the vertex program */
}
static enum pipe_reset_status reset_status(struct pipe_context *p)
{
    const enum pipe_reset_status status = poulsback_lost_status(&ctx(p)->lost);
    /* the loss may come from a CPU map's wait, which stops no context */
    if (status != PIPE_NO_RESET)
        poulsback_context_loss_noted(ctx(p));
    return status;
}
static void reset_callback(struct pipe_context *p, const struct pipe_device_reset_callback *cb)
{
    poulsback_lost_set_callback(&ctx(p)->lost, cb);
}
void poulsback_context_state_init(struct poulsback_context *c)
{
    c->base.get_device_reset_status = reset_status;
    c->base.set_device_reset_callback = reset_callback;
    c->base.set_debug_callback = u_default_set_debug_callback;
    c->base.create_rasterizer_state = create_rasterizer;
    c->base.bind_rasterizer_state = bind_raster;
    c->base.delete_rasterizer_state = delete_raster;
    c->base.create_blend_state = create_blend;
    c->base.bind_blend_state = bind_blend;
    c->base.delete_blend_state = delete_blend;
    c->base.create_depth_stencil_alpha_state = create_depth;
    c->base.bind_depth_stencil_alpha_state = bind_depth;
    c->base.delete_depth_stencil_alpha_state = delete_depth;
    c->base.create_vertex_elements_state = create_elements;
    c->base.bind_vertex_elements_state = bind_elements;
    c->base.delete_vertex_elements_state = delete_elements;
    c->base.create_vs_state = create_vs;
    c->base.bind_vs_state = bind_vs;
    c->base.delete_vs_state = delete_vs;
    c->base.create_fs_state = create_fs;
    c->base.bind_fs_state = bind_fs;
    c->base.delete_fs_state = delete_fs;
    c->base.set_vertex_buffers = vertex_buffers;
    c->base.set_constant_buffer = constants;
    c->base.set_framebuffer_state = framebuffer;
    c->base.set_viewport_states = viewport;
    c->base.set_scissor_states = scissor;
    c->base.set_clip_state = clip;
    c->base.set_blend_color = blend_color;
    c->base.set_stencil_ref = stencil_ref;
    c->base.set_polygon_stipple = polygon_stipple;
    c->base.texture_barrier = barrier;
    c->base.memory_barrier = barrier;
    c->base.blit = blit;
    c->base.flush_resource = flush_resource;
    c->base.invalidate_resource = invalidate_resource;
    c->base.fence_server_sync = fence_server_sync;
    c->base.create_fence_fd = create_fence_fd;
    c->base.set_sample_mask = sample_mask;
    c->base.set_min_samples = min_samples;
    c->base.create_sampler_state = create_sampler;
    c->base.bind_sampler_states = bind_samplers;
    c->base.delete_sampler_state = delete_sampler;
    c->base.create_sampler_view = create_sampler_view;
    c->base.set_sampler_views = set_sampler_views;
    c->base.sampler_view_destroy = destroy_sampler_view;
    c->base.sampler_view_release = u_default_sampler_view_release;
    poulsback_resource_context_init(&c->base);
    c->resource_map = c->base.texture_map;
    c->base.texture_map = map_texture;
    c->buffer_map = c->base.buffer_map;
    c->base.buffer_map = map_buffer;
    c->base.generate_mipmap = generate_mipmap;
    c->resource_copy = c->base.resource_copy_region;
    c->base.resource_copy_region = copy_region;
    poulsback_context_query_init(c);
}
