// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The sample state over a target with one sample, on contexts of the published screen over the
 * capability table's kernel (test_captable_kernel.c). A mask that has the one sample draws as a
 * full one, whatever its other bits, and a target of one declared sample draws as one that declares
 * none, multisampling on or off; a draw under any other mask, with two samples wanted, with
 * multisampling on over a target that declares none or with alpha to coverage or to one is skipped.
 * The clear before it goes to the GPU in every case, and none stops the context.
 *
 * usage: poulsback-one-sample */
#include "poulsback_context_private.h"
#include "poulsback_public.h"
#include "test_captable.h"
#include "compiler/glsl_types.h"
#include "tgsi/tgsi_text.h"

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

static void *program(struct pipe_context *p, bool vertex, const char *text)
{
    struct tgsi_token tokens[256];
    CHECK(tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens)));
    const struct pipe_shader_state s = {.type = PIPE_SHADER_IR_TGSI, .tokens = tokens};
    void *made = vertex ? p->create_vs_state(p, &s) : p->create_fs_state(p, &s);
    CHECK(made);
    return made;
}
static struct pipe_resource *image(struct pipe_screen *screen, enum pipe_format format,
                                   unsigned bind, unsigned declared)
{
    struct pipe_resource *r =
        screen->resource_create(screen, &(struct pipe_resource){.target = PIPE_TEXTURE_2D,
                                                                .format = format,
                                                                .width0 = 64,
                                                                .height0 = 64,
                                                                .depth0 = 1,
                                                                .array_size = 1,
                                                                .nr_samples = declared,
                                                                .nr_storage_samples = declared,
                                                                .bind = bind});
    CHECK(r);
    return r;
}
struct samples {
    unsigned mask, min, declared; /* the target's own samples: 0 or 1, both are one sample */
    bool multisample, dither, to_coverage, to_one, skipped;
};
static void bind_state(struct pipe_screen *screen, struct pipe_context *p, const struct samples *s,
                       bool depth)
{
    const struct pipe_rasterizer_state r = {.multisample = s->multisample,
                                            .half_pixel_center = 1,
                                            .bottom_edge_rule = 1,
                                            .depth_clip_near = 1,
                                            .depth_clip_far = 1,
                                            .line_width = 1,
                                            .point_size = 1};
    const struct pipe_blend_state b = {.rt[0].colormask = PIPE_MASK_RGBA,
                                       .alpha_to_coverage_dither = s->dither,
                                       .alpha_to_coverage = s->to_coverage,
                                       .alpha_to_one = s->to_one};
    const struct pipe_depth_stencil_alpha_state z = {
        .depth_enabled = depth, .depth_writemask = depth, .depth_func = PIPE_FUNC_LEQUAL};
    const struct pipe_vertex_element e[2] = {
        {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32},
        {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32, .src_offset = 16}};
    struct pipe_framebuffer_state fb = {
        .width = 64, .height = 64, .nr_cbufs = 1, .samples = s->declared};
    fb.cbufs[0].texture = image(screen, PIPE_FORMAT_B8G8R8A8_UNORM,
                                PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW, s->declared);
    fb.cbufs[0].format = PIPE_FORMAT_B8G8R8A8_UNORM;
    fb.cbufs[0].nr_samples = s->declared;
    if (depth) {
        fb.zsbuf.texture = image(screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_BIND_DEPTH_STENCIL, 0);
        fb.zsbuf.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    }
    p->bind_rasterizer_state(p, p->create_rasterizer_state(p, &r));
    p->bind_blend_state(p, p->create_blend_state(p, &b));
    p->bind_depth_stencil_alpha_state(p, p->create_depth_stencil_alpha_state(p, &z));
    p->bind_vertex_elements_state(p, p->create_vertex_elements_state(p, 2, e));
    p->bind_vs_state(p, program(p, true,
                                "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\n"
                                "DCL OUT[1], GENERIC[0]\nMOV OUT[0], IN[0]\nMOV OUT[1], IN[1]\n"
                                "END\n"));
    p->bind_fs_state(p, program(p, false,
                                "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                                "MOV OUT[0], IN[0]\nEND\n"));
    p->set_framebuffer_state(p, &fb);
    /* the context holds them now */
    pipe_resource_reference(&fb.cbufs[0].texture, NULL);
    pipe_resource_reference(&fb.zsbuf.texture, NULL);
    p->set_viewport_states(
        p, 0, 1,
        &(struct pipe_viewport_state){.scale = {32, 32, 0.5f},
                                      .translate = {32, 32, 0.5f},
                                      .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                      .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                      .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W});
    p->set_sample_mask(p, s->mask);
    p->set_min_samples(p, s->min);
}
struct packed {
    poulsback_frame_shape shape;
    struct poulsback_fragment_state fragment;
};
/* A clear and a triangle over a colour and a depth buffer, or the triangle alone over a colour
 * buffer, on a context of its own; PACKED gets what the draw made of the state. */
static void drawn(struct samples s, bool clear, struct packed *packed)
{
    static const float v[3][8] = {
        {-1, -1, 0, 1, 1, 0, 0, 1}, {3, -1, 0, 1, 0, 1, 0, 1}, {-1, 3, 0, 1, 0, 0, 1, 1}};
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    struct pipe_context *p = screen ? screen->context_create(screen, NULL, 0) : NULL;
    const struct poulsback_context *c = (const struct poulsback_context *)p;
    CHECK(c);
    bind_state(screen, p, &s, clear);
    captable_kernel.submits = 0;
    if (clear)
        p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTHSTENCIL, PIPE_MASK_RGBA, 0xff, NULL,
                 &(union pipe_color_union){.f = {0.5f, 0, 1, 1}}, 1.0, 0);
    p->set_vertex_buffers(p, 1,
                          &(struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = v});
    p->draw_vbo(
        p,
        &(struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLES, .instance_count = 1, .max_index = 2},
        0, NULL, &(struct pipe_draw_start_count_bias){.count = 3}, 1);
    p->flush(p, NULL, 0);
    CHECK(!c->error && c->skipped == s.skipped);
    CHECK(captable_kernel.submits || (s.skipped && !clear));
    if (packed) {
        memcpy(&packed->shape, &c->packed[c->packed_at].shape.shape, sizeof(packed->shape));
        memcpy(&packed->fragment, &c->packed[c->packed_at].state.state, sizeof(packed->fragment));
    }
    p->destroy(p);
    screen->destroy(screen);
    CHECK(!captable_held());
}

int main(void)
{
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    glsl_type_singleton_init_or_ref();
    for (unsigned clear = 0; clear < 2; clear++) {
        static const struct samples alike[] = {
            {.mask = 1},
            {.mask = 3, .min = 1},
            {.mask = UINT_MAX, .declared = 1},
            {.mask = UINT_MAX, .declared = 1, .multisample = true, .dither = true}};
        static const struct samples skipped[] = {
            {.mask = 0, .skipped = true},
            {.mask = ~1u, .skipped = true},
            {.mask = UINT_MAX, .min = 2, .skipped = true},
            {.mask = UINT_MAX, .multisample = true, .skipped = true},
            {.mask = UINT_MAX, .declared = 1, .to_coverage = true, .skipped = true},
            {.mask = UINT_MAX, .declared = 1, .to_one = true, .skipped = true}};
        struct packed whole, one;
        drawn((struct samples){.mask = UINT_MAX}, clear, &whole);
        CHECK(whole.shape.scene.foreground.width == 64);
        for (unsigned i = 0; i < ARRAY_SIZE(alike); i++) {
            drawn(alike[i], clear, &one);
            CHECK(!memcmp(&whole.shape, &one.shape, sizeof(one.shape)) &&
                  !memcmp(&whole.fragment, &one.fragment, sizeof(one.fragment)));
        }
        for (unsigned i = 0; i < ARRAY_SIZE(skipped); i++)
            drawn(skipped[i], clear, NULL);
    }
    printf("poulsback-one-sample: %u checks\n", checks);
    return 0;
}
