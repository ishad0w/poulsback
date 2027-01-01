// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What a refusal of the frame writer does to a context, on contexts of the published screen over
 * the capability table's kernel (test_captable_kernel.c). A single draw that the writer refuses
 * after its preparation is skipped, whether the group reserved for it was taken or its pixel task
 * has no encoding, which the writer finds after it listed the draw's buffers: the frame keeps its
 * clear or load, its helper objects and its other draws, its job lists none of the draw's buffers
 * and textures, and an occlusion query takes no counter for it. So is a pair of faces whose first
 * one is refused. The same refusal of a load, a clear's object or a whole frame stops the context,
 * and so does any other error of the draw, or a pair's second face that fails. A draw in bands ends
 * at the band refused and keeps those before it, and a draw refused after it split the frame leaves
 * the next job its loads and the depth chain. After a refused mipmap pass the CPU makes the levels,
 * and a target drawn through a copy keeps its bytes.
 * More buffers than a frame lists end the frame, and every draw is made. A program whose new uniform
 * value waits is refused to its variant, which draws the call.
 * The kernel's refusal for want of memory, while the screen keeps empty slabs: one reclaim gives
 * them back, and what was refused is asked for once more: a resource, a context, a busy buffer's
 * new storage, a frame's planes and draw-mask scratch, a volume slice's raw job. A flush first
 * waits for the context's jobs, whose slabs then go back too; after a failed job, or a wait that
 * did not end, nothing is given back or asked again. With no room anywhere the frame is dropped,
 * and the first one after room is back is drawn.
 *
 * usage: poulsback-writer-refusal */
#include "poulsback_context_private.h"
#include "poulsback_public.h"
#include "poulsback_slab.h"
#include "sgx535_zls.h"
#include "test_captable.h"
#include "compiler/glsl_types.h"
#include "tgsi/tgsi_text.h"
#include "util/u_inlines.h"
#include "util/u_sampler.h"
#include <sys/wait.h>
#include <unistd.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

#define SIDE 64u
/* past a slab's chunk: a buffer has a BO of its own */
#define OWN_BO (POULSBACK_SLAB_BYTES + 4096u)

/* ---- the writer's calls ---- */
struct group;
struct group *poulsback_frame_resolved(struct poulsback_frame_writer *,
                                       const struct poulsback_frame_shape *);

/* The call with number AT from now on (0: none) fails: a GPU draw with ERROR, or by its reservation
 * (LATE: by its pixel task) where ERROR is 0, and AGAIN more GPU draws after it; a pair by the
 * pixel task of its first face, or of its SECOND; the others with -EOPNOTSUPP. */
static struct {
    unsigned draw, again, object, pair, prepare, end;
    int error;
    bool late, second;
} at;
static uint32_t refused_texture; /* the first texture BO of the last draw refused */
/* The GPU draws asked for, the jobs submitted before each, the rows its mask leaves, and the number
 * of those made. */
#define ASKED 64u
static struct {
    unsigned count, made, submits[ASKED];
    struct rows {
        int32_t from, to;
    } rows[ASKED];
} asked;
static bool hit(unsigned *n)
{
    return *n && !--*n;
}
/* What the frames that ended held. */
static struct {
    unsigned frames, draws;
    bool color_load;
    struct poulsback_frame_job job;
} ended;
static const struct poulsback_context *watched;

int __real_poulsback_frame_draw_gpu(struct poulsback_frame_writer *,
                                    const struct poulsback_frame_shape *,
                                    const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_frame_draw_gpu(struct poulsback_frame_writer *,
                                    const struct poulsback_frame_shape *,
                                    const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_frame_draw_gpu(struct poulsback_frame_writer *w,
                                    const struct poulsback_frame_shape *shape,
                                    const struct poulsback_frame_gpu_draw *draw)
{
    if (asked.count < ASKED) {
        asked.rows[asked.count] = watched->mask_cut
                                      ? (struct rows){watched->mask.y0, watched->mask.y1}
                                      : (struct rows){0, (int32_t)watched->fb.height};
        asked.submits[asked.count++] = captable_kernel.submits;
    }
    if (hit(&at.draw)) {
        if (at.again)
            at.again--, at.draw = 1;
        if (at.error)
            return at.error;
        struct poulsback_frame_fragment fragment = *draw->fragment;
        struct poulsback_frame_gpu_draw unencodable = *draw;
        refused_texture = fragment.texture_bo_count ? fragment.texture_bo[0] : 0;
        if (at.late)
            fragment.temps = UINT_MAX, unencodable.fragment = &fragment;
        else
            CHECK(poulsback_frame_resolved(w, shape));
        const unsigned before = poulsback_frame_draws(w);
        const int e = __real_poulsback_frame_draw_gpu(w, shape, &unencodable);
        CHECK(e == -EOPNOTSUPP && poulsback_frame_draws(w) == before);
        return e;
    }
    const int e = __real_poulsback_frame_draw_gpu(w, shape, draw);
    asked.made += !e;
    return e;
}
int __real_poulsback_frame_draw_gpu_pair(struct poulsback_frame_writer *,
                                         const struct poulsback_frame_shape *const[2],
                                         const struct poulsback_frame_gpu_draw[2]);
int __wrap_poulsback_frame_draw_gpu_pair(struct poulsback_frame_writer *,
                                         const struct poulsback_frame_shape *const[2],
                                         const struct poulsback_frame_gpu_draw[2]);
int __wrap_poulsback_frame_draw_gpu_pair(struct poulsback_frame_writer *w,
                                         const struct poulsback_frame_shape *const shape[2],
                                         const struct poulsback_frame_gpu_draw draw[2])
{
    if (!hit(&at.pair))
        return __real_poulsback_frame_draw_gpu_pair(w, shape, draw);
    struct poulsback_frame_fragment fragment = *draw[at.second].fragment;
    struct poulsback_frame_gpu_draw faces[2] = {draw[0], draw[1]};
    fragment.temps = UINT_MAX, faces[at.second].fragment = &fragment;
    const unsigned before = poulsback_frame_draws(w);
    const int e = __real_poulsback_frame_draw_gpu_pair(w, shape, faces);
    CHECK(e == (at.second ? -EPROTO : -EOPNOTSUPP));
    CHECK(poulsback_frame_draws(w) == before + at.second);
    return e;
}
int __real_poulsback_frame_draw(struct poulsback_frame_writer *,
                                const struct poulsback_frame_shape *,
                                const struct poulsback_frame_vertices *);
int __wrap_poulsback_frame_draw(struct poulsback_frame_writer *,
                                const struct poulsback_frame_shape *,
                                const struct poulsback_frame_vertices *);
int __wrap_poulsback_frame_draw(struct poulsback_frame_writer *w,
                                const struct poulsback_frame_shape *shape,
                                const struct poulsback_frame_vertices *vertices)
{
    return hit(&at.object) ? -EOPNOTSUPP : __real_poulsback_frame_draw(w, shape, vertices);
}
int __real_poulsback_frame_prepare(struct poulsback_frame_writer *,
                                   const struct poulsback_frame_space *,
                                   const struct poulsback_frame_prepare *, uint32_t);
int __wrap_poulsback_frame_prepare(struct poulsback_frame_writer *,
                                   const struct poulsback_frame_space *,
                                   const struct poulsback_frame_prepare *, uint32_t);
int __wrap_poulsback_frame_prepare(struct poulsback_frame_writer *w,
                                   const struct poulsback_frame_space *space,
                                   const struct poulsback_frame_prepare *in, uint32_t count)
{
    return hit(&at.prepare) ? -EOPNOTSUPP : __real_poulsback_frame_prepare(w, space, in, count);
}
int __real_poulsback_frame_end(struct poulsback_frame_writer *,
                               const struct poulsback_frame_buffer *,
                               const struct poulsback_frame_buffer *, struct poulsback_frame_job *);
int __wrap_poulsback_frame_end(struct poulsback_frame_writer *,
                               const struct poulsback_frame_buffer *,
                               const struct poulsback_frame_buffer *, struct poulsback_frame_job *);
int __wrap_poulsback_frame_end(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_buffer *target,
                               const struct poulsback_frame_buffer *depth,
                               struct poulsback_frame_job *job)
{
    if (hit(&at.end))
        return -EOPNOTSUPP;
    ended.frames++;
    ended.draws += poulsback_frame_draws(w);
    ended.color_load = watched->color_load;
    const int e = __real_poulsback_frame_end(w, target, depth, job);
    ended.job = *job;
    return e;
}

/* ---- a context and its draws ---- */
struct scene {
    struct pipe_screen *screen;
    struct pipe_context *p;
    const struct poulsback_context *c;
    struct pipe_resource *color, *zs;
    void *plain, *textured;
};
static void *program(struct pipe_context *p, bool vertex, const char *text)
{
    struct tgsi_token tokens[4096];
    CHECK(tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens)));
    const struct pipe_shader_state s = {.type = PIPE_SHADER_IR_TGSI, .tokens = tokens};
    void *made = vertex ? p->create_vs_state(p, &s) : p->create_fs_state(p, &s);
    CHECK(made);
    return made;
}
static struct pipe_resource *image_of(struct pipe_screen *screen, enum pipe_format format,
                                      unsigned side)
{
    struct pipe_resource *r = screen->resource_create(
        screen,
        &(struct pipe_resource){.target = PIPE_TEXTURE_2D,
                                .format = format,
                                .width0 = side,
                                .height0 = side,
                                .depth0 = 1,
                                .array_size = 1,
                                .bind = format == PIPE_FORMAT_Z24_UNORM_S8_UINT
                                            ? PIPE_BIND_DEPTH_STENCIL
                                            : PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW});
    CHECK(r);
    return r;
}
static struct pipe_resource *image(struct pipe_screen *screen, enum pipe_format format)
{
    return image_of(screen, format, SIDE);
}
static void rasterizer_with(struct pipe_context *p, bool pair, bool scissor)
{
    const struct pipe_rasterizer_state r = {.half_pixel_center = 1,
                                            .bottom_edge_rule = 1,
                                            .depth_clip_near = 1,
                                            .depth_clip_far = 1,
                                            .line_width = 1,
                                            .point_size = 1,
                                            .front_ccw = 1,
                                            .scissor = scissor,
                                            .offset_tri = pair,
                                            .offset_units = pair ? 1.0f : 0.0f,
                                            .fill_back = pair ? PIPE_POLYGON_MODE_LINE
                                                              : PIPE_POLYGON_MODE_FILL};
    p->bind_rasterizer_state(p, p->create_rasterizer_state(p, &r));
}
static void rasterizer(struct pipe_context *p, bool pair)
{
    rasterizer_with(p, pair, false);
}
#define FULL_LIST_DRAWS (2 * POULSBACK_SUBMIT_MAX_BOS + 8) /* full_list, the scene with the most */
/* The draws' buffers live until the scene is closed, so that no later BO takes a handle. */
static struct pipe_resource *kept[FULL_LIST_DRAWS];
static unsigned kept_count;
static struct pipe_resource *keep(struct pipe_resource *b)
{
    CHECK(kept_count < ARRAY_SIZE(kept));
    return kept[kept_count++] = b;
}
static void let_go(void)
{
    while (kept_count)
        pipe_resource_reference(&kept[--kept_count], NULL);
}
static unsigned held; /* the kernel's BOs before the scene */
static struct scene scene_of(enum pipe_format format, bool depth, unsigned side)
{
    CHECK(!kept_count);
    held = captable_held();
    struct scene s = {.screen = poulsback_drm_screen_create(captable_device(), NULL)};
    struct pipe_context *p = s.p = s.screen ? s.screen->context_create(s.screen, NULL, 0) : NULL;
    s.c = watched = (const struct poulsback_context *)p;
    CHECK(p);
    memset(&at, 0, sizeof(at));
    memset(&ended, 0, sizeof(ended));
    memset(&asked, 0, sizeof(asked));
    captable_kernel.submits = 0;
    const struct pipe_blend_state b = {.rt[0].colormask = PIPE_MASK_RGBA};
    const struct pipe_depth_stencil_alpha_state z = {0};
    const struct pipe_vertex_element e[2] = {
        {.src_format = PIPE_FORMAT_R32G32_FLOAT, .src_stride = 24},
        {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 24, .src_offset = 8}};
    struct pipe_framebuffer_state fb = {.width = side, .height = side, .nr_cbufs = 1};
    fb.cbufs[0].texture = s.color = image_of(s.screen, format, side);
    fb.cbufs[0].format = format;
    if (depth) {
        fb.zsbuf.texture = s.zs = image_of(s.screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, side);
        fb.zsbuf.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    }
    rasterizer(p, false);
    p->bind_blend_state(p, p->create_blend_state(p, &b));
    p->bind_depth_stencil_alpha_state(p, p->create_depth_stencil_alpha_state(p, &z));
    p->bind_vertex_elements_state(p, p->create_vertex_elements_state(p, 2, e));
    p->bind_vs_state(p, program(p, true,
                                "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\n"
                                "DCL OUT[1], GENERIC[0]\nIMM[0] FLT32 {0.0, 1.0, 0.0, 0.0}\n"
                                "MOV OUT[0].xy, IN[0].xyyy\nMOV OUT[0].zw, IMM[0].xxxy\n"
                                "MOV OUT[1], IN[1]\nEND\n"));
    s.plain = program(p, false,
                      "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                      "MOV OUT[0], IN[0]\nEND\n");
    s.textured = program(p, false,
                         "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                         "DCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\nDCL TEMP[0]\n"
                         "TEX TEMP[0], IN[0], SAMP[0], 2D\nMOV OUT[0], TEMP[0]\nEND\n");
    p->bind_fs_state(p, s.plain);
    p->set_framebuffer_state(p, &fb);
    p->set_viewport_states(
        p, 0, 1,
        &(struct pipe_viewport_state){.scale = {(float)side / 2, -(float)side / 2, 0.5f},
                                      .translate = {(float)side / 2, (float)side / 2, 0.5f},
                                      .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                      .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                      .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W});
    p->set_sample_mask(p, UINT_MAX);
    p->set_min_samples(p, 1);
    return s;
}
static struct scene scene_with(enum pipe_format format, bool depth)
{
    return scene_of(format, depth, SIDE);
}
static struct scene scene(enum pipe_format format)
{
    return scene_with(format, false);
}
static void clear(const struct scene *s, const struct pipe_scissor_state *part)
{
    s->p->clear(s->p, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, part,
                &(union pipe_color_union){.f = {0.5f, 0, 1, 1}}, 1.0, 0);
}
/* The corners of a rectangle of half-extent H; the first three are a triangle. */
static const float (*vertices(float h))[6]
{
    static float v[4][6];
    for (unsigned i = 0; i < 4; i++) {
        v[i][0] = i & 1u ? h : -h;
        v[i][1] = i & 2u ? h : -h;
        v[i][2] = v[i][5] = 1.0f;
    }
    return (const float (*)[6])v;
}
static struct pipe_resource *buffer_of(const struct scene *s, float h, uint32_t bytes)
{
    struct pipe_resource *b = s->screen->resource_create(
        s->screen, &(struct pipe_resource){.target = PIPE_BUFFER,
                                           .format = PIPE_FORMAT_R8_UNORM,
                                           .width0 = bytes,
                                           .height0 = 1,
                                           .depth0 = 1,
                                           .array_size = 1,
                                           .bind = PIPE_BIND_VERTEX_BUFFER});
    CHECK(b);
    s->p->buffer_subdata(s->p, b, PIPE_MAP_WRITE, 0, 4u * 24u, vertices(h));
    return b;
}
static struct pipe_resource *buffer(const struct scene *s, float h)
{
    return buffer_of(s, h, OWN_BO);
}
static void draw_from(const struct scene *s, struct pipe_resource *b, unsigned count)
{
    s->p->set_vertex_buffers(s->p, 1, &(struct pipe_vertex_buffer){.buffer.resource = b});
    s->p->draw_vbo(s->p,
                   &(struct pipe_draw_info){.mode = count == 3u ? MESA_PRIM_TRIANGLES
                                                                : MESA_PRIM_TRIANGLE_STRIP,
                                            .instance_count = 1,
                                            .max_index = count - 1u},
                   0, NULL, &(struct pipe_draw_start_count_bias){.count = count}, 1);
}
/* Draws the open calls. */
static void draw_now(const struct scene *s)
{
    poulsback_context_draw_close((struct poulsback_context *)s->p);
}
/* A small triangle from a buffer of its own, whose BO's handle it returns. */
static uint32_t draw(const struct scene *s)
{
    struct pipe_resource *b = keep(buffer(s, 0.5f));
    struct poulsback_resource_gpu gpu;
    draw_from(s, b, 3);
    draw_now(s);
    CHECK(!poulsback_resource_buffer_peek(b, &gpu) && gpu.handle);
    return gpu.handle;
}
static uint32_t refused_draw(const struct scene *s)
{
    at.draw = 1;
    const uint32_t handle = draw(s);
    CHECK(!at.draw);
    return handle;
}
static void flush(const struct scene *s)
{
    s->p->flush(s->p, NULL, 0);
}
static bool listed(uint32_t handle)
{
    for (uint32_t i = 0; i < ended.job.bo_count; i++)
        if (ended.job.bos[i].handle == handle)
            return true;
    return false;
}

/* The context, its targets, what its draws read and its screen go: none of their BOs is left in the
 * kernel. */
static void closed(struct scene *s)
{
    s->p->destroy(s->p);
    watched = NULL;
    pipe_resource_reference(&s->color, NULL);
    pipe_resource_reference(&s->zs, NULL);
    let_go();
    s->screen->destroy(s->screen);
    CHECK(captable_held() == held);
}

/* ---- skipped draws ---- */
static void between_draws(bool late)
{
    struct scene s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    struct pipe_resource *t = image(s.screen, PIPE_FORMAT_B8G8R8A8_UNORM);
    struct pipe_sampler_view template;
    u_sampler_view_default_template(&template, t, t->format);
    struct pipe_sampler_view *view = s.p->create_sampler_view(s.p, t, &template);
    void *sampler = s.p->create_sampler_state(s.p, &(struct pipe_sampler_state){0});
    CHECK(view && sampler);
    s.p->bind_sampler_states(s.p, MESA_SHADER_FRAGMENT, 0, 1, &sampler);
    s.p->set_sampler_views(s.p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
    at.late = late;
    clear(&s, NULL);
    const uint32_t first = draw(&s);
    s.p->bind_fs_state(s.p, s.textured);
    const uint32_t skipped = refused_draw(&s);
    CHECK(!s.c->error && s.c->skipped == 1 && !s.c->frame_texture_count);
    const uint32_t texture = refused_texture;
    CHECK(texture);
    s.p->bind_fs_state(s.p, s.plain);
    const uint32_t last = draw(&s);
    flush(&s);
    CHECK(!s.c->error && s.c->skipped == 1 && captable_kernel.submits == 1);
    CHECK(ended.frames == 1 && ended.draws == 2 && !ended.color_load);
    CHECK(listed(first) && listed(last) && !listed(skipped) && !listed(texture));
    /* the same draw again is made and holds its texture */
    clear(&s, NULL);
    s.p->bind_fs_state(s.p, s.textured);
    const uint32_t made = draw(&s);
    CHECK(s.c->frame_texture_count == 1);
    flush(&s);
    CHECK(!s.c->error && s.c->skipped == 1 && ended.frames == 2 && listed(made) && listed(texture));
    s.p->sampler_view_release(s.p, view);
    pipe_resource_reference(&t, NULL);
    closed(&s);
}
/* A pair of faces refused with its first one: the frame keeps its clear and the draws beside it, and
 * the same pair after it is made. */
static void face_pair(void)
{
    struct scene s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    clear(&s, NULL);
    const uint32_t first = draw(&s);
    rasterizer(s.p, true);
    at.pair = 1;
    const uint32_t skipped = draw(&s);
    CHECK(!at.pair && !s.c->error && s.c->skipped == 1);
    const uint32_t last = draw(&s);
    flush(&s);
    CHECK(!s.c->error && s.c->skipped == 1 && captable_kernel.submits == 1);
    CHECK(ended.frames == 1 && ended.draws == 3 && !ended.color_load);
    CHECK(listed(first) && listed(last) && !listed(skipped));
    closed(&s);
}
/* A draw that tests and writes depth and stencil in a scissor makes helper objects. Skipped, it
 * leaves them, and the same draw after it makes none again: the frame has what it has without the
 * refusal. */
static void helpers(void)
{
    for (unsigned cleared = 0; cleared < 2; cleared++) {
        unsigned draws[3];
        for (unsigned refusal = 0; refusal < 3; refusal++) {
            struct scene s = scene_with(PIPE_FORMAT_B8G8R8A8_UNORM, true);
            const struct pipe_stencil_state stencil = {.enabled = 1,
                                                       .func = PIPE_FUNC_ALWAYS,
                                                       .zpass_op = PIPE_STENCIL_OP_INCR,
                                                       .valuemask = 0xff,
                                                       .writemask = 0xff};
            const struct pipe_depth_stencil_alpha_state z = {.depth_enabled = 1,
                                                             .depth_writemask = 1,
                                                             .depth_func = PIPE_FUNC_LEQUAL,
                                                             .stencil[0] = stencil};
            s.p->clear(s.p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTHSTENCIL, PIPE_MASK_RGBA, 0xff, NULL,
                       &(union pipe_color_union){.f = {0}}, 1.0, 0);
            if (!cleared) {
                flush(&s);
                ended.draws = 0;
            }
            s.p->bind_depth_stencil_alpha_state(s.p,
                                                s.p->create_depth_stencil_alpha_state(s.p, &z));
            rasterizer_with(s.p, false, true);
            s.p->set_scissor_states(
                s.p, 0, 1,
                &(struct pipe_scissor_state){.minx = 8, .miny = 8, .maxx = 40, .maxy = 40});
            if (refusal) {
                at.late = refusal == 2;
                refused_draw(&s);
                CHECK(!s.c->stencil_dirty || !cleared);
            }
            draw(&s);
            flush(&s);
            CHECK(!s.c->error && s.c->skipped == (refusal != 0));
            CHECK(captable_kernel.submits == 2u - cleared);
            draws[refusal] = ended.draws;
            closed(&s);
        }
        CHECK(draws[0] > 1 && draws[1] == draws[0] && draws[2] == draws[0]);
    }
}
/* A frame whose only draw was skipped has its clear, or loads the target: by the background object
 * or, for a format that has none, by a draw. */
static void alone(void)
{
    struct scene s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    clear(&s, NULL);
    refused_draw(&s);
    flush(&s);
    CHECK(!s.c->error && s.c->skipped == 1 && captable_kernel.submits == 1 && !ended.color_load);
    closed(&s);
    static const enum pipe_format formats[] = {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_R8G8_UNORM};
    for (unsigned i = 0; i < ARRAY_SIZE(formats); i++) {
        s = scene(formats[i]);
        clear(&s, NULL);
        flush(&s);
        at.draw = 1u + i; /* past the load's own draw */
        const uint32_t skipped = draw(&s);
        CHECK(!at.draw && !s.c->error && s.c->skipped == 1);
        flush(&s);
        CHECK(!s.c->error && captable_kernel.submits == 2 && ended.color_load && !listed(skipped));
        closed(&s);
    }
}
/* A first draw over the whole target spares its load. Skipped, it leaves no frame, and the next
 * draw's loads. */
static void covering(bool depth)
{
    struct scene s = scene_with(PIPE_FORMAT_B8G8R8A8_UNORM, depth);
    const struct pipe_resource *planes = s.c->fb.zsbuf.texture;
    if (depth) {
        s.p->clear(s.p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTHSTENCIL, PIPE_MASK_RGBA, 0xff, NULL,
                   &(union pipe_color_union){.f = {0}}, 1.0, 0);
        flush(&s);
        captable_kernel.submits = 0;
    }
    draw_from(&s, keep(buffer(&s, 1.0f)), 4);
    draw_now(&s);
    flush(&s);
    CHECK(!s.c->error && captable_kernel.submits == 1 && !ended.color_load);
    const uint8_t valid = planes ? poulsback_resource_zs_valid_mask(planes) : 0;
    CHECK(!depth || valid);
    at.draw = 1;
    draw_from(&s, keep(buffer(&s, 1.0f)), 4);
    draw_now(&s);
    CHECK(!at.draw && !s.c->error && s.c->skipped == 1 && !s.c->frame && !s.c->frame_texture_count);
    flush(&s);
    CHECK(captable_kernel.submits == 1);
    CHECK(!planes || poulsback_resource_zs_valid_mask(planes) == valid);
    draw(&s);
    flush(&s);
    CHECK(!s.c->error && s.c->skipped == 1 && captable_kernel.submits == 2 && ended.color_load);
    closed(&s);
}
/* The same draw by a program whose uniform value is new, not its first (9), and waits: the writer
 * refuses the program, and the value's variant draws the call at once. It comes in a frame of its
 * own, as the first one was dropped, and that frame loads the target, by a draw where FORMAT has no
 * background object. Refused as well, the call is skipped after two attempts, and the frame keeps
 * its load. */
static void covering_waits(enum pipe_format format, bool late)
{
    const bool load_draw = format != PIPE_FORMAT_B8G8R8A8_UNORM;
    struct scene s = scene(format);
    s.p->bind_fs_state(s.p, program(s.p, false,
                                    "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                                    "DCL CONST[0][0]\nDCL TEMP[0]\nIMM[0] INT32 {3, 0, 0, 0}\n"
                                    "USEQ TEMP[0].x, CONST[0][0].xxxx, IMM[0].xxxx\n"
                                    "UCMP OUT[0], TEMP[0].xxxx, IN[0], IN[0].wzyx\nEND\n"));
    const struct state *fs = s.c->bound[FS];
    CHECK(fs->u.fs.folds == 1);
    for (int value = 9; value < 15 - load_draw; value++) {
        const bool refused = value > 10, always = value == 14;
        const unsigned loads = refused && load_draw, skipped = s.c->skipped,
                       submits = captable_kernel.submits;
        const uint64_t compiled = fs->u.fs.fold_frame;
        const int constants[4] = {value};
        s.p->set_constant_buffer(s.p, MESA_SHADER_FRAGMENT, 0,
                                 &(struct pipe_constant_buffer){.buffer_size = sizeof(constants),
                                                                .user_buffer = constants});
        asked.count = asked.made = ended.draws = 0;
        at.draw = refused, at.again = always ? 8 : 0, at.late = late;
        draw_from(&s, keep(buffer(&s, 1.0f)), 4);
        draw_now(&s);
        CHECK(!s.c->error && asked.count == 1u + refused + loads);
        CHECK(asked.made == (always ? 0u : 1u + loads));
        CHECK(s.c->skipped == skipped + always && s.c->frame);
        CHECK((fs->u.fs.fold_frame != compiled) == (refused || value == 9));
        CHECK(at.again == (always ? 6u : 0u));
        memset(&at, 0, sizeof(at));
        flush(&s);
        CHECK(!s.c->error && captable_kernel.submits == submits + 1u);
        /* a job without a draw has an empty object */
        CHECK(ended.draws == 1u + loads && ended.color_load == refused);
    }
    s.p->bind_fs_state(s.p, s.plain);
    draw(&s);
    flush(&s);
    CHECK(!s.c->error && s.c->skipped == !load_draw && ended.color_load);
    closed(&s);
}
static void queries(void)
{
    for (unsigned beside = 0; beside < 2; beside++) {
        struct scene s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
        struct pipe_query *q = s.p->create_query(s.p, PIPE_QUERY_OCCLUSION_COUNTER, 0);
        union pipe_query_result result = {.u64 = 7};
        clear(&s, NULL);
        CHECK(q && s.p->begin_query(s.p, q));
        refused_draw(&s);
        CHECK(!s.c->frame_query_mask && !s.c->query_vistest);
        if (beside)
            draw(&s);
        CHECK(s.c->frame_query_mask == beside);
        CHECK(s.p->end_query(s.p, q));
        CHECK(s.p->get_query_result(s.p, q, true, &result) && !result.u64);
        flush(&s);
        CHECK(!s.c->error && s.c->skipped == 1 && captable_kernel.submits == 1);
        s.p->destroy_query(s.p, q);
        closed(&s);
    }
}
/* Calls drawn as one: refused as one they are drawn apart, and one refused again is skipped alone.
 */
static void joined_calls(void)
{
    for (unsigned again = 0; again < 2; again++) {
        struct scene s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
        struct pipe_resource *b = keep(buffer(&s, 0.5f));
        clear(&s, NULL);
        draw_from(&s, b, 3);
        draw_from(&s, b, 3);
        CHECK(!s.c->t_draws && s.c->open.count == 2);
        at.draw = 1, at.again = again;
        flush(&s);
        CHECK(!at.draw && !s.c->error && s.c->skipped == again);
        CHECK(captable_kernel.submits == 1 && ended.draws == 2u - again);
        closed(&s);
    }
}

/* ---- draws of much code: bands and split frames ---- */
#define WIDE 1024u
/* A fragment program of STEPS multiply-adds of four components, each needing the one before. */
static void *heavy(const struct scene *s, unsigned steps)
{
    static char text[16384];
    int n = snprintf(text, sizeof(text),
                     "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                     "DCL TEMP[0]\nMOV TEMP[0], IN[0]\n");
    for (unsigned i = 0; i < steps; i++) {
        CHECK(n > 0 && n < (int)sizeof(text));
        n += snprintf(text + n, sizeof(text) - (size_t)n,
                      "MAD TEMP[0], TEMP[0], TEMP[0].yzwx, IN[0].wzyx\n");
    }
    CHECK(n > 0 && n < (int)sizeof(text));
    n += snprintf(text + n, sizeof(text) - (size_t)n, "MOV OUT[0], TEMP[0]\nEND\n");
    CHECK(n > 0 && n < (int)sizeof(text));
    return program(s->p, false, text);
}
/* A context whose draws test and write DEPTH, its planes and its colour cleared. */
static struct scene wide(bool depth)
{
    const struct scene s = scene_of(PIPE_FORMAT_B8G8R8A8_UNORM, depth, WIDE);
    const struct pipe_depth_stencil_alpha_state z = {
        .depth_enabled = depth, .depth_writemask = depth, .depth_func = PIPE_FUNC_LEQUAL};
    s.p->bind_depth_stencil_alpha_state(s.p, s.p->create_depth_stencil_alpha_state(s.p, &z));
    s.p->clear(s.p, PIPE_CLEAR_COLOR0 | (depth ? PIPE_CLEAR_DEPTHSTENCIL : 0u), PIPE_MASK_RGBA,
               0xff, NULL, &(union pipe_color_union){.f = {0}}, 1.0, 0);
    return s;
}
static uint8_t planes(const struct scene *s)
{
    const struct pipe_resource *zs = s->c->fb.zsbuf.texture;
    return zs ? poulsback_resource_zs_valid_mask(zs) : 0;
}
static struct poulsback_submit_reg raster(uint32_t offset)
{
    for (uint32_t i = 0; i < ended.job.raster_count; i++)
        if (ended.job.raster[i].offset == offset)
            return ended.job.raster[i];
    CHECK(!"a raster register");
    return (struct poulsback_submit_reg){0};
}
static uint32_t zls(void)
{
    return raster(0x480).value;
}
/* The last job loads the depth from the scratch, 32-bit floats, and stores the attachment's
 * 24 bits. */
static void chain_ended(void)
{
    const uint32_t word = zls();
    CHECK((word & SGX535_ZLS_FORMATS) == sgx535_zls_formats(SGX535_ZLS_F32Z, SGX535_ZLS_I24ZI8S));
    CHECK((word & SGX535_ZLS_DEPTH_LOAD) == SGX535_ZLS_DEPTH_LOAD);
    CHECK((word & SGX535_ZLS_DEPTH_STORE & ~SGX535_ZLS_FORCE_STORE) ==
          (SGX535_ZLS_DEPTH_STORE & ~SGX535_ZLS_FORCE_STORE));
    /* the load base; the store base and the attachment's top address bits */
    const uint32_t from = raster(0x484).bo, to = raster(0x488).bo;
    CHECK(from && to && from != to && raster(0xcb0).bo == to);
    CHECK(!(ended.job.bos[from - 1u].flags & POULSBACK_SUBMIT_BO_WRITE));
    CHECK(ended.job.bos[to - 1u].flags & POULSBACK_SUBMIT_BO_WRITE);
}
/* The asked draws from FIRST are the bands of the whole target, one below the other. */
static void whole(unsigned first, unsigned count)
{
    CHECK(!asked.rows[first].from && asked.rows[first + count - 1u].to == (int32_t)WIDE);
    for (unsigned i = first; i < first + count; i++) {
        CHECK(asked.rows[i].from < asked.rows[i].to);
        CHECK(i == first || asked.rows[i].from == asked.rows[i - 1u].to);
    }
}
/* The draw ends at the band refused: the bands before it stay, and nothing of the banding is left
 * for the next draw, which has its own bands or none. The draw is long enough to split the frame
 * between two of its bands, so that a refused band can also be a new job's first. */
static void bands(bool depth, bool late)
{
    enum { STEPS = 160 };
    struct scene s = wide(depth);
    s.p->bind_fs_state(s.p, heavy(&s, STEPS));
    draw(&s);
    const unsigned count = asked.count;
    CHECK(count >= 6 && count < ASKED / 2u && !s.c->error && !s.c->skipped);
    unsigned before[ASKED];
    memcpy(before, asked.submits, sizeof(before));
    CHECK(!before[0] && before[count - 1u] == 1);
    whole(0, count);
    s.p->bind_fs_state(s.p, s.plain);
    draw(&s);
    flush(&s);
    CHECK(captable_kernel.submits == 2 && asked.made == count + 1u && !s.c->chain_depth);
    const uint8_t valid = planes(&s);
    const uint32_t control = zls();
    CHECK(!depth || valid);
    if (depth)
        chain_ended();
    closed(&s);
    for (unsigned k = 0; k < count; k++) {
        s = wide(depth);
        void *long_program = heavy(&s, STEPS);
        s.p->bind_fs_state(s.p, long_program);
        at.draw = k + 1u, at.late = late;
        const uint32_t refused = draw(&s);
        CHECK(!at.draw && !s.c->error && s.c->skipped == 1 && s.c->frame && asked.count == k + 1u);
        CHECK(!s.c->banded && !s.c->band_rows && captable_kernel.submits == before[k]);
        CHECK((s.c->chain_depth != NULL) == (depth && before[k]));
        /* a draw of one operation: over the whole target, in no band */
        s.p->bind_fs_state(s.p, s.plain);
        draw(&s);
        CHECK(asked.count == k + 2u);
        whole(k + 1u, 1);
        flush(&s);
        CHECK(!s.c->error && s.c->skipped == 1 && !s.c->chain_depth);
        CHECK(captable_kernel.submits == before[k] + 1u && asked.made == k + 1u);
        CHECK(ended.color_load == (before[k] != 0) && planes(&s) == valid);
        CHECK(!before[k] || zls() == control);
        if (depth && before[k])
            chain_ended();
        /* the bands made in this job keep the draw's buffer in its list */
        CHECK(listed(refused) == (k && before[k] == before[k - 1u]));
        /* the same draw again has every band */
        s.p->bind_fs_state(s.p, long_program);
        draw(&s);
        whole(k + 2u, count);
        flush(&s);
        CHECK(!s.c->error && s.c->skipped == 1 && asked.made == k + 1u + count);
        CHECK(!s.c->chain_depth && planes(&s) == valid);
        closed(&s);
    }
}
/* The first and the second band refused under an occlusion query, whose counter the first band made
 * takes, and of the first of two joined calls: the second has all its bands. */
static void bands_of_others(void)
{
    enum { STEPS = 60 };
    unsigned count = 0;
    for (unsigned k = 0; k < 3; k++) { /* no refusal, the first band, the second */
        struct scene s = wide(false);
        struct pipe_query *q = s.p->create_query(s.p, PIPE_QUERY_OCCLUSION_COUNTER, 0);
        CHECK(q && s.p->begin_query(s.p, q));
        s.p->bind_fs_state(s.p, heavy(&s, STEPS));
        at.draw = k;
        draw(&s);
        CHECK(!at.draw && !s.c->error && s.c->skipped == (k != 0));
        CHECK(!s.c->frame_query_mask == (k == 1));
        if (!k)
            count = asked.count;
        CHECK(count > 2);
        CHECK(s.p->end_query(s.p, q));
        flush(&s);
        CHECK(!s.c->error && captable_kernel.submits == 1 && asked.made == (k ? k - 1u : count));
        s.p->destroy_query(s.p, q);
        closed(&s);

        s = wide(false);
        struct pipe_resource *b = buffer(&s, 0.5f);
        s.p->bind_fs_state(s.p, heavy(&s, STEPS));
        draw_from(&s, b, 3);
        draw_from(&s, b, 3);
        CHECK(!s.c->t_draws && s.c->open.count == 2);
        at.draw = k;
        flush(&s);
        CHECK(!at.draw && !s.c->error && s.c->skipped == (k != 0));
        CHECK(asked.made == count + (k ? k - 1u : count));
        pipe_resource_reference(&b, NULL);
        closed(&s);
    }
}
/* A draw that passes the job's budget splits the frame before it is made. Refused then, it leaves
 * the next job its loads and, over an attachment, the depth chain, which that job stores into the
 * attachment whether or not it gets a draw. SPLITS: at the chain's first split or its second. */
static void split_frames(bool depth, bool late, unsigned splits)
{
    enum { STEPS = 16 };
    struct scene s = wide(depth);
    s.p->bind_fs_state(s.p, heavy(&s, STEPS));
    unsigned count = 0;
    while (captable_kernel.submits < splits) {
        draw(&s);
        count++;
        CHECK(!s.c->error && asked.count == count && count < ASKED);
    }
    CHECK(count > 2u * splits && (s.c->chain_depth != NULL) == depth);
    flush(&s);
    CHECK(captable_kernel.submits == splits + 1u && asked.made == count && !s.c->chain_depth);
    const uint8_t valid = planes(&s);
    const uint32_t control = zls();
    CHECK(!depth || valid);
    if (depth)
        chain_ended();
    closed(&s);
    for (unsigned after = 0; after < 2; after++) {
        s = wide(depth);
        s.p->bind_fs_state(s.p, heavy(&s, STEPS));
        for (unsigned i = 1; i < count; i++)
            draw(&s);
        CHECK(captable_kernel.submits == splits - 1u);
        at.late = late;
        const uint32_t skipped = refused_draw(&s);
        CHECK(!s.c->error && s.c->skipped == 1 && s.c->frame && !s.c->loop_job);
        CHECK(captable_kernel.submits == splits && (s.c->chain_depth != NULL) == depth);
        if (after)
            draw(&s);
        CHECK(captable_kernel.submits == splits);
        flush(&s);
        CHECK(!s.c->error && s.c->skipped == 1 && !s.c->chain_depth && ended.color_load);
        CHECK(captable_kernel.submits == splits + 1u && asked.made == count - 1u + after);
        CHECK(planes(&s) == valid && zls() == control && !listed(skipped));
        if (depth)
            chain_ended();
        closed(&s);
    }
}

/* ---- mipmap passes and copied targets ---- */
#define TEXEL 0xff4080c0u
/* An image with LEVELS levels, the first full of TEXEL; the others too when ALL. */
static struct pipe_resource *chain(const struct scene *s, unsigned height, unsigned levels,
                                   bool all)
{
    static uint32_t texels[SIDE * SIDE];
    for (unsigned i = 0; i < ARRAY_SIZE(texels); i++)
        texels[i] = TEXEL;
    struct pipe_resource *r = s->screen->resource_create(
        s->screen,
        &(struct pipe_resource){.target = PIPE_TEXTURE_2D,
                                .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                .width0 = SIDE,
                                .height0 = height,
                                .depth0 = 1,
                                .array_size = 1,
                                .last_level = levels - 1u,
                                .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW});
    CHECK(r);
    for (unsigned level = 0; level < (all ? levels : 1u); level++) {
        const struct pipe_box box = {
            .width = (int)(SIDE >> level), .height = (int)(height >> level), .depth = 1};
        s->p->texture_subdata(s->p, r, level, PIPE_MAP_WRITE, &box, texels, SIDE * 4u, 0);
    }
    return r;
}
/* Every texel of LEVEL of R, through the CPU, is TEXEL. */
static void untouched(const struct scene *s, struct pipe_resource *r, unsigned level)
{
    const struct pipe_box box = {
        .width = (int)(r->width0 >> level), .height = (int)(r->height0 >> level), .depth = 1};
    struct pipe_transfer *t;
    const uint8_t *map = s->p->texture_map(s->p, r, level, PIPE_MAP_READ, &box, &t);
    CHECK(map);
    unsigned other = 0;
    for (int y = 0; y < box.height; y++)
        for (int x = 0; x < box.width; x++)
            other += ((const uint32_t *)(map + (size_t)y * t->stride))[x] != TEXEL;
    s->p->texture_unmap(s->p, t);
    CHECK(!other);
}
/* A mipmap pass whose draw is refused queues nothing, and the CPU makes all levels; the next chain
 * has every pass. */
static void mipmaps(bool late)
{
    enum { LEVELS = 7 };
    unsigned count = 0;
    for (unsigned k = 0; k <= count; k++) { /* no refusal, then each draw */
        struct scene s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
        struct pipe_resource *r = chain(&s, SIDE, LEVELS, false);
        at.draw = k, at.late = late;
        CHECK(s.p->generate_mipmap(s.p, r, r->format, 0, LEVELS - 1, 0, 0));
        CHECK(!at.draw && !s.c->error && s.c->skipped == (k != 0));
        CHECK(!s.c->mipmap_pass && !s.c->frame);
        /* the first level's job, and the tail's with the other draws */
        CHECK(captable_kernel.submits == (k ? k > 1 : 2u));
        if (!k)
            count = asked.count;
        CHECK(count > 1 && asked.count == (k ? k : count) && asked.made == (k ? k - 1u : count));
        for (unsigned level = 1; k && level < LEVELS; level++)
            untouched(&s, r, level);
        const unsigned made = asked.made;
        CHECK(s.p->generate_mipmap(s.p, r, r->format, 0, LEVELS - 1, 0, 0));
        CHECK(!s.c->error && asked.made == made + count);
        /* the context's own target is bound again */
        CHECK(s.c->fb.cbufs[0].texture == s.color);
        const unsigned submits = captable_kernel.submits;
        clear(&s, NULL);
        draw(&s);
        flush(&s);
        CHECK(!s.c->error && captable_kernel.submits == submits + 1u && !ended.color_load);
        pipe_resource_reference(&r, NULL);
        closed(&s);
    }
}
/* A level without target words is drawn through a copy. A refused draw that was to cover it leaves
 * the level's bytes; the next draw has them loaded and is stored. */
static void copied_target(bool late)
{
    struct scene s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    struct pipe_resource *r = chain(&s, SIDE / 2u, 3, true);
    struct pipe_framebuffer_state fb = {.width = SIDE / 2u, .height = SIDE / 4u, .nr_cbufs = 1};
    fb.cbufs[0] = (struct pipe_surface){.texture = r, .format = r->format, .level = 1};
    s.p->set_framebuffer_state(s.p, &fb);
    CHECK(!s.c->error && s.c->colour_copy.image);
    CHECK(s.c->fb.cbufs[0].texture == s.c->colour_copy.image);
    struct pipe_resource *b = buffer(&s, 4.0f);
    at.draw = 1, at.late = late;
    draw_from(&s, b, 4);
    draw_now(&s);
    CHECK(!at.draw && !s.c->error && s.c->skipped == 1 && !s.c->frame);
    CHECK(!s.c->colour_copy.written && !s.c->colour_copy.error && !s.c->colour_copy.held);
    flush(&s);
    CHECK(!captable_kernel.submits);
    untouched(&s, r, 1);
    draw(&s);
    flush(&s);
    CHECK(!s.c->error && s.c->skipped == 1 && captable_kernel.submits == 1 && ended.color_load);
    CHECK(!s.c->colour_copy.written && !s.c->colour_copy.error && !s.c->colour_copy.held);
    for (unsigned level = 0; level < 3; level++)
        untouched(&s, r, level);
    pipe_resource_reference(&b, NULL);
    pipe_resource_reference(&r, NULL);
    closed(&s);
}

/* ---- the line ---- */
static unsigned lines(FILE *f, const char *what)
{
    char line[512];
    unsigned n = 0;
    rewind(f);
    while (fgets(line, sizeof(line), f))
        n += strstr(line, what) != NULL;
    return n;
}
static void one_line(void)
{
    FILE *f = tmpfile();
    const int stderr_was = dup(STDERR_FILENO);
    CHECK(f && stderr_was >= 0 && dup2(fileno(f), STDERR_FILENO) >= 0);
    unsigned skipped = 0;
    for (unsigned k = 0; k < 2; k++) {
        struct scene s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
        void *other = program(s.p, false,
                              "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                              "MOV OUT[0], IN[0].yxzw\nEND\n");
        clear(&s, NULL);
        for (unsigned i = 0; i < 4; i++) {
            s.p->bind_fs_state(s.p, i & 1u ? other : s.plain);
            refused_draw(&s);
        }
        flush(&s);
        skipped += s.c->skipped;
        closed(&s);
    }
    fflush(stderr);
    CHECK(dup2(stderr_was, STDERR_FILENO) >= 0);
    CHECK(skipped == 8 && lines(f, "draw skipped: ") == 2);
    close(stderr_was);
    fclose(f);
}

/* ---- what still stops ---- */
static void stopped(struct scene *s, int error)
{
    const unsigned submits = captable_kernel.submits;
    CHECK(s->c->error == error && !s->c->skipped);
    draw(s);
    flush(s);
    CHECK(captable_kernel.submits == submits && s->c->error == error);
    closed(s);
}
static void stops(void)
{
    static const int errors[] = {-EIO, -EINVAL, -ENOMEM, -EPROTO, -EBUSY};
    struct scene s;
    for (unsigned i = 0; i < ARRAY_SIZE(errors); i++) {
        s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
        clear(&s, NULL);
        at.draw = 1, at.error = errors[i];
        draw(&s);
        CHECK(!at.draw);
        stopped(&s, errors[i]);
    }
    /* the load's draw */
    s = scene(PIPE_FORMAT_R8G8_UNORM);
    at.draw = 1;
    draw(&s);
    CHECK(!at.draw);
    stopped(&s, -EOPNOTSUPP);
    /* the object of a clear of a part */
    s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    clear(&s, NULL);
    at.object = 1;
    clear(&s, &(struct pipe_scissor_state){.minx = 8, .miny = 8, .maxx = 24, .maxy = 24});
    CHECK(!at.object);
    stopped(&s, -EOPNOTSUPP);
    /* a pair's second face, the first one being in the frame */
    s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    clear(&s, NULL);
    rasterizer(s.p, true);
    at.pair = 1, at.second = true;
    draw(&s);
    CHECK(!at.pair);
    stopped(&s, -EPROTO);
    /* a preparation, and the whole frame */
    s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    clear(&s, NULL);
    at.prepare = 1;
    draw(&s);
    CHECK(!at.prepare);
    stopped(&s, -EOPNOTSUPP);
    s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    clear(&s, NULL);
    draw(&s);
    at.end = 1;
    flush(&s);
    CHECK(!at.end && !captable_kernel.submits);
    stopped(&s, -EOPNOTSUPP);
    /* the last frame, whose job the destroy asks for */
    s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    clear(&s, NULL);
    draw(&s);
    CHECK(!s.c->error && s.c->frame);
    captable_refuse_jobs(1, EIO);
    closed(&s);
    CHECK(!captable_kernel.submits);
}

/* ---- more buffers than a frame lists ---- */
static void full_list(void)
{
    struct scene s = scene(PIPE_FORMAT_B8G8R8A8_UNORM);
    clear(&s, NULL);
    for (unsigned i = 0; i < FULL_LIST_DRAWS; i++) {
        draw(&s);
        CHECK(!s.c->error && !s.c->skipped);
    }
    flush(&s);
    CHECK(!s.c->error && !s.c->skipped && captable_kernel.submits == ended.frames);
    /* the plan ended the frames, no failed draw */
    CHECK(!s.c->capacity[CAPACITY_RECLAIM] && !s.c->capacity[CAPACITY_SPLIT]);
    CHECK(ended.frames >= 3 && ended.color_load && ended.draws >= FULL_LIST_DRAWS);
    CHECK(s.c->t_draws == 0);
    closed(&s);
}

/* ---- no room in the kernel ---- */

/* A frame with depth: a draw from B over the whole target, then one in a scissor (CUT), which cuts
 * the draw mask. */
static void frame_from(const struct scene *s, struct pipe_resource *b, bool cut)
{
    s->p->clear(s->p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTHSTENCIL, PIPE_MASK_RGBA, 0xff, NULL,
                &(union pipe_color_union){.f = {0}}, 1.0, 0);
    draw_from(s, b, 3);
    draw_now(s);
    if (cut) {
        rasterizer_with(s->p, false, true);
        draw_from(s, b, 3);
        draw_now(s);
        rasterizer(s->p, false);
    }
}
/* A scene of SIDE pixels whose context has every BO that a frame without a cut needs, and *B to
 * draw from. */
static struct scene warm_scene(unsigned side, struct pipe_resource **b)
{
    const struct scene s = scene_of(PIPE_FORMAT_B8G8R8A8_UNORM, true, side);
    s.p->set_scissor_states(
        s.p, 0, 1, &(struct pipe_scissor_state){.minx = 8, .miny = 8, .maxx = 40, .maxy = 40});
    *b = buffer(&s, 0.5f);
    for (unsigned i = 0; i < 6; i++) {
        frame_from(&s, *b, false);
        flush(&s);
    }
    CHECK(!s.c->error && !s.c->skipped && captable_kernel.submits == 6);
    return s;
}
/* The kernel has room for what is held now and no more. */
static void no_room(void)
{
    captable_budget(captable_bytes());
    captable_kernel = (struct captable_kernel){0};
}
/* Buffers that fill COUNT slabs. */
static void slabs_filled(const struct scene *s, struct pipe_resource **b, unsigned count)
{
    const uint64_t before = captable_bytes();
    for (unsigned i = 0; i < count; i++)
        b[i] = buffer_of(s, 0.5f, POULSBACK_SLAB_BYTES);
    CHECK(captable_bytes() == before + (uint64_t)count * POULSBACK_SLAB_BYTES);
}
static void slabs_emptied(struct pipe_resource **b, unsigned count)
{
    const uint64_t before = captable_bytes();
    for (unsigned i = 0; i < count; i++)
        pipe_resource_reference(&b[i], NULL);
    CHECK(captable_bytes() == before); /* the screen keeps them */
}
/* A frame that reads the COUNT buffers, whose job runs on. */
static void slabs_read(const struct scene *s, struct pipe_resource **b, unsigned count)
{
    frame_from(s, b[0], false);
    for (unsigned i = 1; i < count; i++) {
        draw_from(s, b[i], 3);
        draw_now(s);
    }
    flush(s);
}
static void room_closed(struct scene *s, struct pipe_resource *b)
{
    captable_budget(0);
    pipe_resource_reference(&b, NULL);
    closed(s);
}
/* A cut frame whose mask scratch finds room only in the empty slabs. RUNNING: they were read by the
 * job before, which the engine itself waits for before it asks for a scratch, so the refusal comes
 * after its end. The frame is drawn, and the next one has its scratch. */
static void scratch_from_slabs(bool running)
{
    enum { SLABS = 2 };
    struct pipe_resource *b, *full[SLABS];
    captable_jobs_run(running);
    struct scene s = warm_scene(256, &b);
    slabs_filled(&s, full, SLABS);
    if (running)
        slabs_read(&s, full, SLABS);
    slabs_emptied(full, SLABS);
    no_room();
    ended.draws = 0;
    frame_from(&s, b, true);
    flush(&s);
    CHECK(!s.c->error && !s.c->skipped && !s.c->capacity[CAPACITY_DROP]);
    CHECK(captable_kernel.refused_bos && captable_kernel.refused_submits == 1);
    CHECK(s.c->capacity[CAPACITY_RECLAIM] == 1 && ended.draws >= 2);
    no_room();
    frame_from(&s, b, true);
    flush(&s);
    CHECK(!s.c->error && !s.c->skipped && captable_kernel.submits == 1 &&
          !captable_kernel.refused_submits && s.c->capacity[CAPACITY_RECLAIM] == 1);
    captable_jobs_run(false);
    room_closed(&s, b);
}
/* No room and nothing to give back: a frame whose new attachment has no planes is dropped after two
 * refusals, and so is a cut frame, while its draws before the cut are not. A texture deleted by the
 * program then makes the room, and nothing is refused any more. */
static void room_later(void)
{
    enum { SIDES = 256 };
    struct pipe_resource *b;
    struct scene s = warm_scene(SIDES, &b);
    struct pipe_resource *texture = image_of(s.screen, PIPE_FORMAT_B8G8R8A8_UNORM, 512);
    struct pipe_framebuffer_state fb = {.width = SIDES, .height = SIDES, .nr_cbufs = 1};
    fb.cbufs[0].texture = s.color;
    fb.cbufs[0].format = PIPE_FORMAT_B8G8R8A8_UNORM;
    fb.zsbuf.texture = image_of(s.screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, SIDES);
    fb.zsbuf.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    s.p->set_framebuffer_state(s.p, &fb);
    frame_from(&s, b, false);
    no_room();
    flush(&s);
    CHECK(!s.c->error && s.c->capacity[CAPACITY_DROP] == 1 && !captable_kernel.submits &&
          captable_kernel.refused_bos == 2);
    pipe_resource_reference(&fb.zsbuf.texture, NULL);
    fb.zsbuf.texture = s.zs;
    s.p->set_framebuffer_state(s.p, &fb);
    no_room();
    for (unsigned frame = 1; frame <= 2; frame++) {
        frame_from(&s, b, true);
        flush(&s);
        CHECK(!s.c->error && s.c->capacity[CAPACITY_DROP] == 1u + frame &&
              captable_kernel.submits == frame);
    }
    pipe_resource_reference(&texture, NULL);
    captable_kernel = (struct captable_kernel){0};
    frame_from(&s, b, true);
    flush(&s);
    CHECK(!s.c->error && s.c->capacity[CAPACITY_DROP] == 3 && captable_kernel.submits == 1 &&
          !captable_kernel.refused_bos && !captable_kernel.refused_submits);
    room_closed(&s, b);
}
/* What takes the room that the empty slabs had: a texture, a buffer with a BO of its own, and in
 * larger frames of a clear alone the depth scratch of one without depth and the planes of an
 * attachment, which the frame's end makes. */
static void storage_from_slabs(void)
{
    enum { SLABS = POULSBACK_SLAB_KEEP, SIDES = 1024 };
    struct pipe_resource *b, *full[SLABS], *made;
    struct scene s = warm_scene(256, &b);
    struct pipe_framebuffer_state fb = {.width = SIDES, .height = SIDES, .nr_cbufs = 1};
    fb.cbufs[0].texture = image_of(s.screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDES);
    fb.cbufs[0].format = PIPE_FORMAT_B8G8R8A8_UNORM;
    for (unsigned k = 0; k < 4; k++) {
        captable_budget(0);
        slabs_filled(&s, full, SLABS);
        slabs_emptied(full, SLABS);
        no_room();
        if (k < 2) {
            made = k ? buffer_of(&s, 0.5f, 5u * POULSBACK_SLAB_BYTES)
                     : image_of(s.screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDES);
            CHECK(captable_kernel.refused_bos == 1);
            pipe_resource_reference(&made, NULL);
            continue;
        }
        if (k == 3) {
            fb.zsbuf.texture = image_of(s.screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, SIDES);
            fb.zsbuf.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
        }
        s.p->set_framebuffer_state(s.p, &fb);
        clear(&s, NULL);
        flush(&s);
        CHECK(!s.c->error && captable_kernel.submits == 1 && captable_kernel.refused_bos == 1 &&
              s.c->capacity[CAPACITY_RECLAIM] == k - 1u && !s.c->capacity[CAPACITY_DROP]);
    }
    pipe_resource_reference(&fb.cbufs[0].texture, NULL);
    pipe_resource_reference(&fb.zsbuf.texture, NULL);
    room_closed(&s, b);
}
/* The slabs' last job has ended, which nothing has asked for yet: a texture finds their room. */
static void texture_from_ended_job(void)
{
    enum { SLABS = POULSBACK_SLAB_KEEP };
    struct pipe_resource *b, *full[SLABS], *made;
    captable_jobs_run(true);
    struct scene s = warm_scene(256, &b);
    slabs_filled(&s, full, SLABS);
    slabs_read(&s, full, SLABS);
    slabs_emptied(full, SLABS);
    captable_jobs_run(false);
    no_room();
    made = image_of(s.screen, PIPE_FORMAT_B8G8R8A8_UNORM, 1024);
    CHECK(captable_kernel.refused_bos == 1 && !captable_kernel.refused_waits);
    pipe_resource_reference(&made, NULL);
    room_closed(&s, b);
}
/* A second context: made from the empty slabs' room after one refusal. Without room anywhere it is
 * refused, asked twice, the second time with the kernel's wait, and leaves nothing behind. */
static void context_from_slabs(void)
{
    enum { SLABS = POULSBACK_SLAB_KEEP };
    struct pipe_resource *b, *full[SLABS];
    struct scene s = warm_scene(256, &b);
    slabs_filled(&s, full, SLABS);
    slabs_emptied(full, SLABS);
    no_room();
    struct pipe_context *p = s.screen->context_create(s.screen, NULL, 0);
    CHECK(p && captable_kernel.refused_bos == 1 && !captable_kernel.refused_waits);
    p->destroy(p);
    captable_budget(0);
    captable_refuse(1, 1); /* short of memory, not over the budget */
    p = s.screen->context_create(s.screen, NULL, 0);
    CHECK(p);
    p->destroy(p);
    poulsback_resource_reclaim(s.screen);
    no_room();
    const uint64_t before = captable_bytes();
    CHECK(!s.screen->context_create(s.screen, NULL, 0) && captable_bytes() == before);
    CHECK(captable_kernel.refused_bos == 2 && captable_kernel.refused_waits == 1);
    room_closed(&s, b);
}
/* Where the CPU writes B's bytes. */
static const void *storage_of(const struct scene *s, struct pipe_resource *b)
{
    struct pipe_transfer *t = NULL;
    const void *at_cpu =
        s->p->buffer_map(s->p, b, 0, PIPE_MAP_READ | PIPE_MAP_UNSYNCHRONIZED,
                         &(struct pipe_box){.width = 96, .height = 1, .depth = 1}, &t);
    CHECK(at_cpu);
    s->p->buffer_unmap(s->p, t);
    return at_cpu;
}
/* A buffer that a running job reads, past a slab: a map that discards it or a range of it, and its
 * invalidation, give it new storage in the empty slabs' room after one refusal. Without room
 * anywhere the kernel is asked twice and the buffer keeps its bytes. */
static void rename_from_slabs(void)
{
    enum { SLABS = 2 };
    static const unsigned usage[3] = {PIPE_MAP_WRITE | PIPE_MAP_DISCARD_WHOLE_RESOURCE,
                                      PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE};
    const struct pipe_box box = {.width = 96, .height = 1, .depth = 1};
    for (unsigned k = 0; k < 3; k++)
        for (unsigned room = 0; room < 2; room++) {
            struct pipe_resource *b, *full[SLABS];
            struct pipe_transfer *t = NULL;
            captable_jobs_run(true);
            struct scene s = warm_scene(256, &b);
            slabs_filled(&s, full, SLABS);
            slabs_emptied(full, SLABS);
            if (!room)
                poulsback_resource_reclaim(s.screen);
            const void *before = storage_of(&s, b);
            no_room();
            if (usage[k]) {
                void *map = s.p->buffer_map(s.p, b, 0, usage[k], &box, &t);
                CHECK(!map == !room);
                if (map)
                    s.p->buffer_unmap(s.p, t);
            } else {
                s.p->invalidate_resource(s.p, b);
            }
            CHECK(captable_kernel.refused_bos == 2u - room &&
                  captable_kernel.refused_waits == 1u - room);
            CHECK((storage_of(&s, b) == before) == !room && !s.c->error);
            CHECK(room || !memcmp(before, vertices(0.5f), 96));
            captable_jobs_run(false);
            room_closed(&s, b);
        }
}

/* ---- a refusal while the context's last job runs ---- */
enum wait_end { ENDS, FAILS, UNFINISHED, WAIT_ENDS };
static bool unfinished(struct pipe_screen *screen, struct pipe_context *p,
                       struct pipe_fence_handle *fence, uint64_t timeout)
{
    (void)screen, (void)p, (void)fence, (void)timeout;
    return false;
}
/* How the wait for the jobs that run now will end. */
static void jobs_end(const struct scene *s, enum wait_end end)
{
    if (end == FAILS)
        captable_jobs_lost();
    if (end == UNFINISHED)
        s->screen->fence_finish = unfinished;
}
/* An attachment's planes, which the frame's end makes, asked for while the job before still runs.
 * ENDS: it read the slabs, which are empty only after it, so the frame is drawn only if the context
 * waits first and reclaims then. Otherwise the slabs are empty all the time, and yet they stay and
 * the planes are not asked for again. */
static void planes_from_slabs(enum wait_end end)
{
    enum { SLABS = POULSBACK_SLAB_KEEP, SIDES = 1024 };
    struct pipe_resource *b, *full[SLABS];
    captable_jobs_run(true);
    struct scene s = warm_scene(SIDES, &b);
    struct pipe_framebuffer_state fb = {.width = SIDES, .height = SIDES, .nr_cbufs = 1};
    fb.cbufs[0].texture = s.color;
    fb.cbufs[0].format = PIPE_FORMAT_B8G8R8A8_UNORM;
    fb.zsbuf.texture = image_of(s.screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, SIDES);
    fb.zsbuf.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    slabs_filled(&s, full, SLABS);
    if (end == ENDS)
        slabs_read(&s, full, SLABS);
    slabs_emptied(full, SLABS);
    s.p->set_framebuffer_state(s.p, &fb);
    frame_from(&s, b, false);
    no_room();
    const uint64_t before = captable_bytes();
    jobs_end(&s, end);
    flush(&s);
    CHECK(captable_kernel.refused_bos == 1 && captable_kernel.refused_bytes >= 4u * SIDES * SIDES);
    CHECK(captable_kernel.submits == (end == ENDS) &&
          s.c->capacity[CAPACITY_DROP] == (end != ENDS));
    CHECK(end == ENDS ? !s.c->error : captable_bytes() == before);
    if (end != ENDS)
        return; /* the child exits with the failed job's storage held */
    captable_jobs_run(false);
    pipe_resource_reference(&fb.zsbuf.texture, NULL);
    room_closed(&s, b);
}
/* Binds a slice of a new volume, and has the context make what frames into it need. */
static struct pipe_resource *slice_bound(const struct scene *s, struct pipe_resource *b)
{
    enum { SIDES = 64 };
    struct pipe_resource *volume = s->screen->resource_create(
        s->screen,
        &(struct pipe_resource){.target = PIPE_TEXTURE_3D,
                                .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                .width0 = SIDES,
                                .height0 = SIDES,
                                .depth0 = 4,
                                .array_size = 1,
                                .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW});
    CHECK(volume);
    struct pipe_framebuffer_state fb = {.width = SIDES, .height = SIDES, .nr_cbufs = 1};
    fb.cbufs[0].texture = volume;
    fb.cbufs[0].format = volume->format;
    fb.cbufs[0].first_layer = fb.cbufs[0].last_layer = 1;
    s->p->set_framebuffer_state(s->p, &fb);
    s->p->set_viewport_states(
        s->p, 0, 1,
        &(struct pipe_viewport_state){.scale = {SIDES / 2, -(float)(SIDES / 2), 0.5f},
                                      .translate = {SIDES / 2, SIDES / 2, 0.5f},
                                      .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                      .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                      .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W});
    for (unsigned i = 0; i < 6; i++) {
        clear(s, NULL);
        draw_from(s, b, 3);
        flush(s);
    }
    CHECK(!s->c->error && !s->c->slice);
    return volume;
}
/* A slice's cut frame without room for its mask scratch, whose job is kept after its one retry. The
 * buffers freed since leave empty slabs: the next flush gives them back before the job goes again,
 * with its scratch. Without ROOM they stay in use, and the job, which had its retry, is dropped, but
 * the kernel may wait for the room first. */
static void slice_kept_job(bool room)
{
    enum { SLABS = 2 };
    struct pipe_resource *b, *full[SLABS];
    struct scene s = warm_scene(256, &b);
    struct pipe_resource *volume = slice_bound(&s, b);
    slabs_filled(&s, full, SLABS);
    clear(&s, NULL);
    no_room();
    rasterizer_with(s.p, false, true);
    draw_from(&s, b, 3);
    flush(&s);
    CHECK(!s.c->error && s.c->slice && !s.c->capacity[CAPACITY_DROP] &&
          captable_kernel.refused_submits == 2);
    if (room)
        slabs_emptied(full, SLABS);
    captable_kernel = (struct captable_kernel){0};
    flush(&s);
    CHECK(!s.c->error && (s.c->slice == NULL) == room && s.c->capacity[CAPACITY_DROP] == !room);
    if (room) {
        CHECK(!captable_kernel.refused_submits && !captable_kernel.refused_bos);
        CHECK(captable_kernel.submits == 2 && captable_kernel.submits_2d == 1);
    } else {
        CHECK(captable_kernel.refused_submits == 1 && captable_kernel.refused_bos == 1 &&
              captable_kernel.refused_waits == 1);
        slabs_emptied(full, SLABS);
        flush(&s); /* the slice goes on without the job */
        CHECK(!s.c->error && !s.c->slice && s.c->capacity[CAPACITY_DROP] == 1);
    }
    pipe_resource_reference(&volume, NULL);
    room_closed(&s, b);
}
/* A frame into a slice of a volume, whose raw job is the first of a context of its own: the kernel
 * has no room for that context's scene but in the empty slabs. ENDS: one reclaim, and the slice is
 * written back. Otherwise the slice is held, the slabs stay and the raw job does not go again. */
static void slice_from_slabs(enum wait_end end)
{
    enum { SLABS = 2 };
    struct pipe_resource *b, *full[SLABS];
    captable_jobs_run(true);
    struct scene s = warm_scene(256, &b);
    struct pipe_resource *volume = slice_bound(&s, b);
    clear(&s, NULL);
    CHECK(s.c->slice && !s.c->error);
    slabs_filled(&s, full, SLABS);
    slabs_emptied(full, SLABS);
    captable_scene(POULSBACK_SLAB_BYTES);
    no_room();
    const uint64_t before = captable_bytes();
    jobs_end(&s, end);
    flush(&s);
    CHECK(captable_kernel.refused_submits == 1 && !captable_kernel.refused_bos &&
          captable_kernel.submits == (end == ENDS ? 2u : 1u) &&
          captable_kernel.submits_2d == (end == ENDS));
    CHECK(end == ENDS ? !s.c->error && !s.c->slice : s.c->slice && captable_bytes() == before);
    if (end != ENDS)
        return;
    captable_scene(0);
    captable_jobs_run(false);
    pipe_resource_reference(&volume, NULL);
    room_closed(&s, b);
}
/* A lost job is the process's, so each such case has one of its own. */
static void in_child(void (*test)(enum wait_end), enum wait_end end)
{
    int status;
    fflush(NULL);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        test(end);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

int main(void)
{
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    glsl_type_singleton_init_or_ref();
    between_draws(false);
    between_draws(true);
    face_pair();
    helpers();
    alone();
    covering(false);
    covering(true); /* with an attachment the draw does not use */
    for (unsigned late = 0; late < 2; late++) {
        covering_waits(PIPE_FORMAT_B8G8R8A8_UNORM, late);
        covering_waits(PIPE_FORMAT_R8G8_UNORM, late);
    }
    queries();
    joined_calls();
    for (unsigned k = 0; k < 4; k++) {
        bands(k & 1u, k & 2u);
        split_frames(k & 1u, k & 2u, 1);
        split_frames(k & 1u, k & 2u, 2);
    }
    bands_of_others();
    mipmaps(false);
    mipmaps(true);
    copied_target(false);
    copied_target(true);
    one_line();
    stops();
    full_list();
    storage_from_slabs();
    scratch_from_slabs(false);
    scratch_from_slabs(true);
    room_later();
    texture_from_ended_job();
    context_from_slabs();
    rename_from_slabs();
    slice_kept_job(true);
    slice_kept_job(false);
    for (enum wait_end end = ENDS; end < WAIT_ENDS; end++) {
        in_child(planes_from_slabs, end);
        in_child(slice_from_slabs, end);
    }
    printf("poulsback-writer-refusal: %u checks\n", checks);
    return 0;
}
