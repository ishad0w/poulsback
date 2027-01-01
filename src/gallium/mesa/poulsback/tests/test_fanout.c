// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Real framebuffer admission and context destruction. The resource metadata and
 * render teardown are host boundaries; no GPU operation or device is used. */
#include "poulsback_context_private.h"
#include <stdlib.h>
/* The included sources' host allocations: with FAILING_ALLOCATION n, the nth from now fails. */
static unsigned failing_allocation;
static bool allocation_fails(void)
{
    return failing_allocation && !--failing_allocation;
}
static void *fixture_calloc(size_t count, size_t size)
{
    return allocation_fails() ? NULL : calloc(count, size);
}
static void *fixture_malloc(size_t size)
{
    return allocation_fails() ? NULL : malloc(size);
}
#define calloc(count, size) fixture_calloc(count, size)
#define malloc(size) fixture_malloc(size)
#include "poulsback_context.c"
#include "poulsback_context_state.c"
#undef malloc
#undef calloc
/* The release build sets NDEBUG (b_ndebug=true): the included driver sources keep it, as libnir's
 * release build does (its pass macros name debug-only symbols without it); this test's own
 * checks use assert() and keep it. */
#undef NDEBUG
#include <assert.h>

static unsigned flushes, released;
/* the draws skipped (each target's draw reaches no bound program here): the target it was for
 * and whether the occlusion query was paused for it */
static struct poulsback_context *drawing;
static struct {
    struct pipe_resource *target;
    bool paused;
    const char *why;
    /* on a wide drawable: the replayed tile (zero outside a replay), the stage's origin and the
     * vertex rows read */
    struct sgx535_rect tile;
    uint32_t x;
    const void *rows;
} skipped[4];
static unsigned skips;
static unsigned counted[POULSBACK_METRICS_SKIPS]; /* every skip, by its kind */

void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    counted[what]++;
    if (!drawing)
        return; /* not a draw of fanout_draw */
    assert(what == POULSBACK_METRICS_DRAW && skips < 4);
    skipped[skips].target = drawing->fb.cbufs[0].texture;
    skipped[skips].paused = drawing->query_paused;
    skipped[skips].tile = drawing->wide.replay ? drawing->wide.tile : (struct sgx535_rect){0};
    skipped[skips].x = drawing->wide.view.x;
    skipped[skips].rows = drawing->vb[0].buffer.user;
    skipped[skips++].why = why;
}
/* The bound vertex program passes its whole vec4 input 0 through (Mesa's st and util_blitter
 * programs): no literal w, the input's own; with LITERAL_W, z 0 and w 1 literals. */
static bool literal_w;
int __wrap_poulsback_vertex_shader_position_input(const struct poulsback_vertex_shader *vs,
                                                  float zw[2]);
int __wrap_poulsback_vertex_shader_position_input(const struct poulsback_vertex_shader *vs,
                                                  float zw[2])
{
    (void)vs;
    zw[0] = 0.0f, zw[1] = 1.0f;
    return literal_w ? 0 : -1;
}
static uint32_t wrap_colour; /* the inputs the wrapped program's vertex colours read */
/* the mock depths' write count: the bare pipe_resource mocks have no driver fields */
static uint32_t wrap_depth_writes;
uint32_t *__wrap_poulsback_resource_depth_writes(struct pipe_resource *r);
uint32_t *__wrap_poulsback_resource_depth_writes(struct pipe_resource *r)
{
    (void)r;
    return &wrap_depth_writes;
}
/* nor a storage that could still move */
bool __wrap_poulsback_resource_texture_move(struct pipe_resource *r,
                                            struct poulsback_texture_moves *moves, bool target);
bool __wrap_poulsback_resource_texture_move(struct pipe_resource *r,
                                            struct poulsback_texture_moves *moves, bool target)
{
    assert(r && moves && target);
    return false;
}
/* nor rows that a first draw turns into another layout */
void __wrap_poulsback_resource_target(struct pipe_resource *r);
void __wrap_poulsback_resource_target(struct pipe_resource *r)
{
    (void)r;
}
int __wrap_poulsback_vertex_shader_position_passed(const struct poulsback_vertex_shader *vs,
                                                   float *w, uint32_t *clamped, uint32_t *colour);
int __wrap_poulsback_vertex_shader_position_passed(const struct poulsback_vertex_shader *vs,
                                                   float *w, uint32_t *clamped, uint32_t *colour)
{
    (void)vs;
    *w = 0.0f;
    *clamped = 0;
    *colour = wrap_colour;
    return 0;
}
static int teardown_error, layout_error;
static struct pipe_resource *bad_layout;

int __wrap_poulsback_context_flush_frame(struct poulsback_context *c);
int __wrap_poulsback_context_flush_frame(struct poulsback_context *c)
{
    assert(c);
    flushes++;
    return 0;
}
int __wrap_poulsback_ws_render_destroy(struct poulsback_ws_render *r);
int __wrap_poulsback_ws_render_destroy(struct poulsback_ws_render *r)
{
    assert(!r);
    return teardown_error;
}
static bool has_2d = true; /* the GPU's 2D core */
bool __wrap_poulsback_ws_render_has_2d(const struct poulsback_ws_render *r);
bool __wrap_poulsback_ws_render_has_2d(const struct poulsback_ws_render *r)
{
    assert(!r);
    return has_2d;
}
int __wrap_poulsback_resource_texture(struct pipe_resource *r, struct sgx535_texture_layout *out);
int __wrap_poulsback_resource_texture(struct pipe_resource *r, struct sgx535_texture_layout *out)
{
    (void)r;
    (void)out;
    return -ENOENT; /* All resources here are canonical linear images. */
}
int __wrap_poulsback_resource_layout(struct pipe_resource *r, uint32_t *stride, uint64_t *bytes);
static struct pipe_resource *padded; /* an import whose rows pass the 2D core's 16256 bytes */
int __wrap_poulsback_resource_layout(struct pipe_resource *r, uint32_t *stride, uint64_t *bytes)
{
    if (r == bad_layout)
        return layout_error;
    *stride = r == padded ? POULSBACK_2D_MAX_STRIDE + 128u : r->width0 * 4u;
    *bytes = (uint64_t)*stride * r->height0;
    return 0;
}
static void release(struct pipe_screen *s, struct pipe_resource *r)
{
    assert(r->screen == s && !r->reference.count);
    released++;
    free(r);
}
static void fence_reference(struct pipe_screen *s, struct pipe_fence_handle **dst,
                            struct pipe_fence_handle *src)
{
    assert(s && dst && !*dst && !src);
}
static struct pipe_resource *resource(struct pipe_screen *screen)
{
    struct pipe_resource *r = calloc(1, sizeof(*r));
    assert(r);
    *r = (struct pipe_resource){.screen = screen,
                                .target = PIPE_TEXTURE_2D,
                                .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                .width0 = 32,
                                .height0 = 32,
                                .depth0 = 1,
                                .array_size = 1,
                                .bind = PIPE_BIND_RENDER_TARGET};
    pipe_reference_init(&r->reference, 1);
    return r;
}
static void rejected(struct poulsback_context *c, struct pipe_framebuffer_state *input, int error)
{
    const struct pipe_framebuffer_state fb = c->fb, all = c->fanout;
    const unsigned before = flushes;
    const int front_refs = input->cbufs[0].texture->reference.count;
    const int back_refs = input->cbufs[1].texture->reference.count;
    framebuffer(&c->base, input);
    assert(c->error == error && flushes == before);
    assert(!memcmp(&c->fb, &fb, sizeof(fb)) && !memcmp(&c->fanout, &all, sizeof(all)));
    assert(input->cbufs[0].texture->reference.count == front_refs &&
           input->cbufs[1].texture->reference.count == back_refs);
    c->error = 0;
}
/* GL_FRONT_AND_BACK on a double-buffered drawable draws once per target, the first
 * alone counting for the occlusion query. A stencil test that cannot change stencil (KEEP for
 * every operation, or a zero write mask, on each enabled face) reads the same values on both
 * targets; a stencil or depth write has nothing to write here, without a depth buffer: each is
 * drawn into both (test_front_and_back.c has the writes). */
static void fanout_draw(struct poulsback_context *c, struct pipe_resource *front,
                        struct pipe_resource *back, const struct pipe_stencil_state face[2],
                        bool depth_write)
{
    const struct pipe_depth_stencil_alpha_state dsa = {.depth_enabled = depth_write,
                                                       .depth_writemask = depth_write,
                                                       .depth_func = PIPE_FUNC_LESS,
                                                       .stencil = {face[0], face[1]}};
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias one = {.count = 3};
    void *state = c->base.create_depth_stencil_alpha_state(&c->base, &dsa);
    assert(state && !c->error);
    c->base.bind_depth_stencil_alpha_state(&c->base, state);
    skips = 0;
    drawing = c;
    draw(&c->base, &info, 0, NULL, &one, 1);
    drawing = NULL;
    assert(!c->error && !c->query_paused && c->fanout.nr_cbufs == 2 &&
           c->fb.cbufs[0].texture == front);
    assert(skips == 2 && skipped[0].target == front && !skipped[0].paused &&
           skipped[1].target == back && skipped[1].paused &&
           !strcmp(skipped[0].why, "a program or state object is missing") &&
           !strcmp(skipped[1].why, "a program or state object is missing"));
    c->base.bind_depth_stencil_alpha_state(&c->base, NULL);
    c->base.delete_depth_stencil_alpha_state(&c->base, state);
    assert(!c->error);
}
static void read_only_stencil(struct poulsback_context *c, struct pipe_resource *front,
                              struct pipe_resource *back)
{
    const struct pipe_stencil_state keep = {.enabled = 1,
                                            .func = PIPE_FUNC_EQUAL,
                                            .fail_op = PIPE_STENCIL_OP_KEEP,
                                            .zpass_op = PIPE_STENCIL_OP_KEEP,
                                            .zfail_op = PIPE_STENCIL_OP_KEEP,
                                            .valuemask = 0xff,
                                            .writemask = 0xff};
    struct pipe_stencil_state unmasked = keep, write = keep, off = {0};
    unmasked.zpass_op = PIPE_STENCIL_OP_REPLACE;
    unmasked.fail_op = PIPE_STENCIL_OP_INCR;
    unmasked.writemask = 0;
    write.zpass_op = PIPE_STENCIL_OP_REPLACE;
    /* read-only: one-sided KEEP, a zero write mask, two-sided KEEP and zero mask */
    fanout_draw(c, front, back, (struct pipe_stencil_state[2]){keep, off}, false);
    fanout_draw(c, front, back, (struct pipe_stencil_state[2]){unmasked, off}, false);
    fanout_draw(c, front, back, (struct pipe_stencil_state[2]){keep, unmasked}, false);
    fanout_draw(c, front, back, (struct pipe_stencil_state[2]){off, off}, false);
    /* a writable face (front or back alone), a depth write */
    fanout_draw(c, front, back, (struct pipe_stencil_state[2]){write, off}, false);
    fanout_draw(c, front, back, (struct pipe_stencil_state[2]){keep, write}, false);
    write.writemask = 0x01;
    write.zpass_op = PIPE_STENCIL_OP_KEEP;
    write.zfail_op = PIPE_STENCIL_OP_INVERT;
    fanout_draw(c, front, back, (struct pipe_stencil_state[2]){write, keep}, false);
    fanout_draw(c, front, back, (struct pipe_stencil_state[2]){keep, off}, true);
}
/* Each target's replay of a GL_FRONT_AND_BACK draw binds that target alone with st's blend state
 * of the two-buffer draw. st makes it independent once glColorMask was called: with one draw buffer
 * advertised (max_render_targets 1) Mesa replicates the mask into buffer 0 alone, so rt[1].colormask
 * is 0 and differs from rt[0] (st_atom_blend.c colormask_per_rt). With one target bound only rt[0]
 * applies: the replay's state has a form, as the same draw without independent blending; the
 * forms no draw has stay refused. */
static void replay_blend(void)
{
    const struct pipe_depth_stencil_alpha_state z = {.depth_enabled = 1,
                                                     .depth_func = PIPE_FUNC_LEQUAL};
    struct pipe_blend_state b = {.max_rt = 1, .rt = {{.colormask = 0xf}, {.colormask = 0}}};
    assert(!blend_unsupported(&z, &b));
    b.independent_blend_enable = 1;
    assert(!blend_unsupported(&z, &b));
    b.alpha_to_coverage = 1;
    assert(blend_unsupported(&z, &b));
    b.alpha_to_coverage = 0;
    b.alpha_to_one = 1;
    assert(blend_unsupported(&z, &b));
    b.alpha_to_one = 0;
    const struct pipe_depth_stencil_alpha_state bounds = {.depth_bounds_test = 1};
    assert(blend_unsupported(&bounds, &b));
}
/* A host allocation failure in a state call is Gallium's NULL answer or a lost
 * constant update: the context does not stop and no draw is counted skipped for it, and the next
 * call works. */
static void allocation_failures(struct poulsback_context *c)
{
    const struct pipe_blend_state blend = {.rt = {{.colormask = PIPE_MASK_RGBA}}};
    /* a state object without host memory: Gallium's NULL, not a stopped context or a skipped draw */
    const unsigned skips_before = c->capacity[CAPACITY_SKIP], skipped_before = c->skipped;
    failing_allocation = 1;
    assert(!create_blend(&c->base, &blend));
    assert(!failing_allocation && !c->error && c->capacity[CAPACITY_SKIP] == skips_before &&
           c->skipped == skipped_before);
    void *state = create_blend(&c->base, &blend);
    assert(state && !c->error);
    delete_blend(&c->base, state);
    /* a user constant buffer of another size (one of the held size takes its memory) whose copy
     * fails: the stage's constants are lost (its draws refused,
     * not drawn with the old uniforms) until an update succeeds, which may repeat the same data */
    const uint32_t words[4] = {1, 2, 3, 4};
    const uint32_t other[2] = {5, 6};
    const struct pipe_constant_buffer user = {.user_buffer = words, .buffer_size = sizeof(words)},
                                      next = {.user_buffer = other, .buffer_size = sizeof(other)};
    constants(&c->base, MESA_SHADER_FRAGMENT, 0, &next);
    assert(!c->error && !c->constant[1].lost);
    /* the draw path's check is cached per state serial: prime it before the failure */
    c->refusal = NULL;
    (void)state_supported(c, true);
    const char *const primed = c->refusal;
    failing_allocation = 1;
    constants(&c->base, MESA_SHADER_FRAGMENT, 0, &user);
    assert(!failing_allocation && !c->error && c->constant[1].lost &&
           c->capacity[CAPACITY_SKIP] == skips_before && c->skipped == skipped_before);
    c->refusal = NULL;
    assert(!state_supported(c, true) && !strcmp(c->refusal, "constants without host memory"));
    constants(&c->base, MESA_SHADER_FRAGMENT, 0, &user);
    assert(!c->error && !c->constant[1].lost && c->constant[1].bytes == sizeof(words) &&
           !memcmp(c->constant[1].data, words, sizeof(words)));
    /* and the refusal is not kept once the update succeeds */
    c->refusal = NULL;
    (void)state_supported(c, true);
    assert(c->refusal == primed || (c->refusal && primed && !strcmp(c->refusal, primed)));
    constants(&c->base, MESA_SHADER_FRAGMENT, 0, NULL);
    assert(!c->error && !c->constant[1].bytes);
}
static struct pipe_resource *sized(struct pipe_screen *screen, const struct pipe_resource *t)
{
    struct pipe_resource *r = resource(screen);
    *r = *t;
    r->screen = screen;
    pipe_reference_init(&r->reference, 1);
    return r;
}
/* A wide drawable. A source over 2048 is the CPU's copy, never util_blitter's. GL_FRONT_AND_BACK
 * binds each target alone through the stage, the first included: both draws reach the bound state,
 * the first counts for the query. The framebuffer util_blitter saves is the one given, both
 * targets of it. */
static void wide_targets(struct pipe_screen *screen)
{
    struct pipe_resource window = {.width0 = 2944, .height0 = 1080};
    struct poulsback_context *c = calloc(1, sizeof(*c));
    assert(c);
    struct pipe_resource small = {.width0 = 256, .height0 = 256, .bind = PIPE_BIND_RENDER_TARGET};
    const struct pipe_blit_info read_back = {
        .dst = {.resource = &small, .format = PIPE_FORMAT_B8G8R8A8_UNORM},
        .src = {.resource = &window, .format = PIPE_FORMAT_B8G8R8A8_UNORM},
        .mask = PIPE_MASK_RGBA};
    assert(!blitter_reaches(c, &read_back));
    memset(c, 0, sizeof(*c));
    /* front and back of a 2944 x 1080 drawable */
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                    .width0 = 2944,
                                    .height0 = 1080,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *front = sized(screen, &t), *back = sized(screen, &t);
    struct pipe_framebuffer_state input = {.width = 2944, .height = 1080, .nr_cbufs = 2};
    input.cbufs[0] = (struct pipe_surface){.texture = front, .format = front->format};
    input.cbufs[1] = (struct pipe_surface){.texture = back, .format = back->format};
    c->base.screen = screen;
    c->base.stream_uploader = u_upload_create_default(&c->base);
    c->base.const_uploader = c->base.stream_uploader;
    list_inithead(&c->states);
    assert(c->base.stream_uploader && !poulsback_sampler_bank_create(&c->base, &c->samplers));
    c->base.set_framebuffer_state = framebuffer;
    framebuffer(&c->base, &input);
    assert(!c->error && c->fanout.nr_cbufs == 2 &&
           util_framebuffer_state_equal(&c->bound_fb, &input));
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias one = {.count = 3};
    skips = 0;
    drawing = c;
    draw(&c->base, &info, 0, NULL, &one, 1);
    drawing = NULL;
    assert(!c->error && skips == 2 && !skipped[0].paused && skipped[1].paused &&
           !strcmp(skipped[0].why, "a program or state object is missing") &&
           !strcmp(skipped[1].why, "a program or state object is missing") &&
           skipped[0].target == c->wide.stage && skipped[1].target == c->wide.stage);
    /* a wide window's depth has no copy: a draw that writes it is refused before either target */
    static struct state depth = {.kind = DEPTH,
                                 .u.depth = {.depth_enabled = 1, .depth_writemask = 1}};
    struct pipe_resource zs = {.screen = screen};
    c->fanout.zsbuf.texture = &zs;
    c->bound[DEPTH] = &depth;
    skips = 0;
    drawing = c;
    draw(&c->base, &info, 0, NULL, &one, 1);
    drawing = NULL;
    assert(!c->error && skips == 1 &&
           !strcmp(skipped[0].why, "a depth or stencil write into two colour targets"));
    c->bound[DEPTH] = NULL;
    c->fanout.zsbuf.texture = NULL;
    destroy(&c->base);
    pipe_resource_reference(&front, NULL);
    pipe_resource_reference(&back, NULL);
}
/* On a 2944 x 1080 drawable Mesa's whole-drawable quad (a pass-through program, w its
 * input's) is drawn once per stage tile, each from user rows clipped to its tile with the bound
 * vertex buffer back afterwards; a draw past the stage that is no such rectangle is refused by
 * name; an empty draw moves nothing. */
static void wide_replays(struct pipe_screen *screen)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    assert(c);
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                    .width0 = 2944,
                                    .height0 = 1080,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *back = sized(screen, &t);
    struct pipe_framebuffer_state input = {.width = 2944, .height = 1080, .nr_cbufs = 1};
    input.cbufs[0] = (struct pipe_surface){.texture = back, .format = back->format};
    c->base.screen = screen;
    c->base.stream_uploader = u_upload_create_default(&c->base);
    c->base.const_uploader = c->base.stream_uploader;
    list_inithead(&c->states);
    assert(c->base.stream_uploader && !poulsback_sampler_bank_create(&c->base, &c->samplers));
    c->base.set_framebuffer_state = framebuffer;
    framebuffer(&c->base, &input);
    assert(!c->error && c->wide.active && c->fb.width == 2048 &&
           util_framebuffer_state_equal(&c->bound_fb, &input));
    static float quad[4][8] = {{-1, -1, 0, 1, 0, 0, 0, 1},
                               {1, -1, 0, 1, 1, 0, 0, 1},
                               {1, 1, 0, 1, 1, 1, 0, 1},
                               {-1, 1, 0, 1, 0, 1, 0, 1}};
    static struct state elements = {.kind = ELEMENTS}, vs = {.kind = VS};
    static int program;
    vs.u.vs.gpu = (struct poulsback_vertex_shader *)&program; /* read through the wraps only */
    elements.u.ve.count = 2;
    elements.u.ve.element[0] = (struct pipe_vertex_element){
        .src_offset = 0, .src_stride = 32, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT};
    elements.u.ve.element[1] = (struct pipe_vertex_element){
        .src_offset = 16, .src_stride = 32, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT};
    c->bound[ELEMENTS] = &elements;
    c->bound[VS] = &vs;
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = quad};
    c->vb_count = 1;
    c->viewport = c->wide.viewport =
        (struct pipe_viewport_state){.scale = {1472, 540, 1}, .translate = {1472, 540, 0}};
    const struct pipe_draw_info fan = {.mode = MESA_PRIM_TRIANGLE_FAN, .instance_count = 1};
    const struct pipe_draw_start_count_bias four = {.count = 4};
    skips = 0;
    drawing = c;
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(!c->error && skips == 2 &&
           !strcmp(skipped[0].why, "a program or state object is missing") &&
           !strcmp(skipped[1].why, "a program or state object is missing"));
    assert(skipped[0].tile.x0 == 0 && skipped[0].tile.x1 == 2048 && skipped[0].tile.y1 == 1080 &&
           skipped[0].x == 0 && skipped[1].tile.x0 == 2048 && skipped[1].tile.x1 == 2944 &&
           skipped[1].x == 896);
    assert(skipped[0].rows == c->wide.rows[0] && skipped[1].rows == c->wide.rows[0]);
    /* disjoint tiles: each counts for the occlusion query, none twice */
    assert(!skipped[0].paused && !skipped[1].paused);
    /* the bound rows are back; the last tile's fan starts at column 2048 */
    assert(c->vb[0].buffer.user == quad && c->vb[0].is_user_buffer && !c->wide.replay);
    float row[4][8];
    memcpy(row, c->wide.rows[0], sizeof(row));
    assert(fabsf(row[0][0] - 576.0f / 1472.0f) < 1e-6f && row[1][0] == 1.0f &&
           fabsf(row[0][4] - 2048.0f / 2944.0f) < 1e-6f && row[0][3] == 1.0f);
    /* in polygon mode GL_LINE the tiles' own edges would show: refused by name */
    static struct state lines = {.kind = RASTER};
    lines.u.raster.fill_front = lines.u.raster.fill_back = PIPE_POLYGON_MODE_LINE;
    c->bound[RASTER] = &lines;
    skips = 0;
    drawing = c;
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a draw past the wide stage"));
    lines.u.raster.fill_front = PIPE_POLYGON_MODE_FILL;
    lines.u.raster.fill_back = PIPE_POLYGON_MODE_POINT;
    skips = 0;
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a draw past the wide stage"));
    /* a user clip plane would cut the tiles' corners: refused too */
    lines.u.raster.fill_back = PIPE_POLYGON_MODE_FILL;
    lines.u.raster.clip_plane_enable = 1;
    skips = 0;
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a draw past the wide stage"));
    /* flat shading takes each fan's provoking corner: util_blitter's flat state with no colour
     * input is tiled, a colour read from an input that differs between vertices is refused */
    lines.u.raster.clip_plane_enable = 0;
    lines.u.raster.flatshade = 1;
    skips = 0;
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(skips == 2 && !strcmp(skipped[0].why, "a program or state object is missing"));
    wrap_colour = 1u << 1;
    skips = 0;
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a draw past the wide stage"));
    wrap_colour = 0;
    lines.u.raster.flatshade = 0;
    /* plain fill: tiled again */
    skips = 0;
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(skips == 2 && !strcmp(skipped[0].why, "a program or state object is missing"));
    c->bound[RASTER] = NULL;
    /* a triangle over the whole drawable is no rectangle: refused by name, nothing drawn */
    const struct pipe_draw_info list = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias three = {.count = 3};
    skips = 0;
    draw(&c->base, &list, 0, NULL, &three, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a draw past the wide stage") &&
           c->wide.view.x == 896);
    /* an empty draw neither moves the stage nor counts */
    const struct pipe_draw_start_count_bias none = {.count = 0};
    skips = 0;
    draw(&c->base, &list, 0, NULL, &none, 1);
    assert(!skips && c->wide.view.x == 896 && !c->error);
    drawing = NULL;
    /* A binding or a flush (another context may draw the drawable in between) loads the
     * stage again; a store still pending keeps the newest pixels on it */
    c->wide.loaded = true;
    framebuffer(&c->base, &input);
    assert(c->wide.active && !c->wide.loaded);
    c->wide.loaded = c->wide.pending = true;
    framebuffer(&c->base, &input);
    assert(c->wide.active && c->wide.loaded);
    c->wide.pending = false;
    flush(&c->base, NULL, 0); /* no render here: the context stops after the wide steps */
    assert(!c->wide.loaded);
    c->bound[ELEMENTS] = c->bound[VS] = NULL;
    c->vb[0] = (struct pipe_vertex_buffer){0};
    c->vb_count = 0;
    destroy(&c->base);
    pipe_resource_reference(&back, NULL);
}
/* Through draw() on a 3840 x 1080 drawable: the stage's origin keeps the viewport in
 * the vertex range (a stage that holds the mask but not that moves); a viewport past -1024 is
 * clipped there, as at origin 0, and draws; Mesa's whole-drawable quad under a scissor its
 * vertices miss draws nothing and moves nothing, and the stage that followed vertices is marked
 * so no later draw joins its open draw; a map of the wide depth is refused by name. */
static void wide_dispatch(struct pipe_screen *screen)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    assert(c);
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                    .width0 = 3840,
                                    .height0 = 1080,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *back = sized(screen, &t);
    struct pipe_framebuffer_state input = {.width = 3840, .height = 1080, .nr_cbufs = 1};
    input.cbufs[0] = (struct pipe_surface){.texture = back, .format = back->format};
    c->base.screen = screen;
    c->base.stream_uploader = u_upload_create_default(&c->base);
    c->base.const_uploader = c->base.stream_uploader;
    list_inithead(&c->states);
    assert(c->base.stream_uploader && !poulsback_sampler_bank_create(&c->base, &c->samplers));
    c->base.set_framebuffer_state = framebuffer;
    framebuffer(&c->base, &input);
    assert(!c->error && c->wide.active);
    static float quad[4][4] = {{-1, -1, 0, 1}, {1, -1, 0, 1}, {1, 1, 0, 1}, {-1, 1, 0, 1}};
    static struct state elements = {.kind = ELEMENTS}, vs = {.kind = VS}, raster = {.kind = RASTER};
    static int program;
    vs.u.vs.gpu = (struct poulsback_vertex_shader *)&program;
    elements.u.ve.count = 1;
    elements.u.ve.element[0] = (struct pipe_vertex_element){
        .src_stride = 16, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT};
    raster.u.raster.scissor = 1;
    c->bound[ELEMENTS] = &elements;
    c->bound[VS] = &vs;
    c->bound[RASTER] = &raster;
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = quad};
    c->vb_count = 1;
    const struct pipe_draw_info list = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1},
                                fan = {.mode = MESA_PRIM_TRIANGLE_FAN, .instance_count = 1};
    const struct pipe_draw_start_count_bias three = {.count = 3}, four = {.count = 4};
    drawing = c;
    /* GL's viewport 0..2048 under a scissor at 1900..2000, the stage at 1792: it moves to 1024 */
    c->viewport = c->wide.viewport =
        (struct pipe_viewport_state){.scale = {1024, 540, 1}, .translate = {1024, 540, 0}};
    c->wide.scissor = (struct pipe_scissor_state){1900, 0, 2000, 1080};
    c->wide.view.x = 1792;
    skips = 0;
    draw(&c->base, &list, 0, NULL, &three, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a program or state object is missing") &&
           c->wide.view.x == 1024 && !c->wide.narrowed);
    /* a viewport at -1500..548: clipped to -1024 its reach holds at origin 0; drawn, not refused */
    c->viewport = c->wide.viewport =
        (struct pipe_viewport_state){.scale = {1024, 540, 1}, .translate = {-476, 540, 0}};
    c->wide.scissor = (struct pipe_scissor_state){0, 0, 3840, 1080};
    skips = 0;
    draw(&c->base, &list, 0, NULL, &three, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a program or state object is missing") &&
           c->wide.view.x == 0);
    /* a viewport at 2000..4048 hangs past the window's edge: clipped there its reach holds at the
     * last origin, 1792; drawn, not refused */
    c->viewport = c->wide.viewport =
        (struct pipe_viewport_state){.scale = {1024, 540, 1}, .translate = {3024, 540, 0}};
    skips = 0;
    draw(&c->base, &list, 0, NULL, &three, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a program or state object is missing") &&
           c->wide.view.x == 1792 && joinable(c));
    /* a whole-drawable quad of a literal-w program under a scissor at 3000..3100, its vertices
     * over 0..1000: no pixel, nothing drawn, the stage where it was, the draw marked */
    literal_w = true;
    /* a literal-w quad over columns 2000..3800 under the whole-drawable viewport, the stage at 0:
     * it moves over the vertices (1792), and the open draw it leaves takes no join */
    c->viewport = c->wide.viewport =
        (struct pipe_viewport_state){.scale = {1920, 540, 1}, .translate = {1920, 540, 0}};
    c->wide.scissor = (struct pipe_scissor_state){0, 0, 3840, 1080};
    c->wide.view.x = 0;
    for (unsigned k = 0; k < 4; k++)
        quad[k][0] = quad[k][0] < 0 ? -1.0f + 4000.0f / 3840.0f : -1.0f + 7600.0f / 3840.0f;
    skips = 0;
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a program or state object is missing") &&
           c->wide.view.x == 1792 && c->wide.narrowed && !joinable(c));
    for (unsigned k = 0; k < 4; k++)
        quad[k][0] = quad[k][0] < -1.0f + 5000.0f / 3840.0f ? -1.0f : -1.0f + 2000.0f / 3840.0f;
    c->wide.view.x = 0;
    c->viewport = c->wide.viewport =
        (struct pipe_viewport_state){.scale = {1920, 540, 1}, .translate = {1920, 540, 0}};
    c->wide.scissor = (struct pipe_scissor_state){3000, 0, 3100, 1080};
    skips = 0;
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(!skips && c->wide.view.x == 0 && c->wide.narrowed && !c->error);
    /* the same quad under a scissor it covers: the stage follows its vertices */
    c->wide.scissor = (struct pipe_scissor_state){0, 0, 3840, 1080};
    draw(&c->base, &fan, 0, NULL, &four, 1);
    assert(skips == 1 && !strcmp(skipped[0].why, "a program or state object is missing") &&
           c->wide.narrowed && c->wide.view.x == 0);
    literal_w = false;
    drawing = NULL;
    /* the wide depth is the planes': a map of it is refused by name */
    const struct pipe_resource zt = {.target = PIPE_TEXTURE_2D,
                                     .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                     .width0 = 3840,
                                     .height0 = 1080,
                                     .depth0 = 1,
                                     .array_size = 1,
                                     .bind = PIPE_BIND_DEPTH_STENCIL};
    struct pipe_resource *depth = sized(screen, &zt);
    struct pipe_transfer *transfer = NULL;
    const struct pipe_box box = {.width = 16, .height = 16, .depth = 1};
    c->refusal = NULL;
    assert(!map_texture(&c->base, depth, 0, PIPE_MAP_READ, &box, &transfer) &&
           !strcmp(c->refusal, "a map of a wide window's depth") && !c->error);
    /* a binding without the depth (util_blitter's colour blit into the window) keeps the
     * window's depth: its planes and last whole clears are there when the depth binds again */
    struct pipe_framebuffer_state deep = input, staged;
    deep.zsbuf = (struct pipe_surface){.texture = depth, .format = depth->format};
    assert(poulsback_context_wide_bind(c, &deep, &staged) == 1);
    struct pipe_resource *plane = c->wide.planes[c->wide.plane].plane;
    assert(c->wide.depth == depth && plane && staged.zsbuf.texture == plane);
    /* a depth nothing drew is not lost (a scissored depth clear per view draws); one another
     * context drew or cleared since (its write count moved) is lost whole until a whole clear */
    const struct sgx535_rect used = {10, 10, 20, 20}, far = {3700, 1000, 3800, 1070};
    assert(!poulsback_wide_plane_shadowed(&c->wide, &used, true, true) &&
           !poulsback_wide_plane_shadowed(&c->wide, &far, true, true));
    wrap_depth_writes++; /* another context's draw */
    poulsback_wide_depth_sync(&c->wide, wrap_depth_writes);
    const char *lost = poulsback_wide_plane_shadowed(&c->wide, &used, true, false);
    assert(lost && !strcmp(lost, "depth drawn at a wide stage origin no longer held"));
    lost = poulsback_wide_plane_shadowed(&c->wide, &far, false, true);
    assert(lost && !strcmp(lost, "depth drawn at a wide stage origin no longer held"));
    const struct poulsback_wide_clear whole = {.depth = true, .stencil_whole = true};
    poulsback_wide_plane_cleared(&c->wide, &whole);
    assert(!poulsback_wide_plane_shadowed(&c->wide, &used, true, true) &&
           !poulsback_wide_plane_shadowed(&c->wide, &far, true, true));
    /* the same count seen again changes nothing */
    poulsback_wide_depth_sync(&c->wide, wrap_depth_writes);
    assert(!poulsback_wide_plane_shadowed(&c->wide, &used, true, true));
    /* through the use and the clear commit (another context: the count moved by the mock) */
    const char *const held = "depth drawn at a wide stage origin no longer held";
    struct poulsback_wide *const w = &c->wide;
    /* this context's own draws: each takes the count one up and stays usable */
    uint32_t before = wrap_depth_writes;
    assert(!poulsback_context_wide_plane_use(c, &used, true, true, true, true));
    assert(!poulsback_context_wide_plane_use(c, &used, true, true, true, true));
    assert(wrap_depth_writes == before + 2u && w->depth_seen == wrap_depth_writes);
    /* another context's draw: this one's next use of the depth is refused by name */
    wrap_depth_writes++;
    c->refusal = NULL;
    assert(poulsback_context_wide_plane_use(c, &used, true, false, false, false) == -EOPNOTSUPP &&
           c->refusal && !strcmp(c->refusal, held));
    /* a whole clear commit lifts it, and moves the count for the other contexts */
    before = wrap_depth_writes;
    w->plan = (struct poulsback_wide_clear){.planned = true, .depth = true, .stencil_whole = true};
    assert(!poulsback_context_wide_clear_commit(c, 0) && wrap_depth_writes == before + 1u);
    assert(!poulsback_context_wide_plane_use(c, &used, true, true, false, false));
    /* another context's stencil write, then this one's whole depth-only clear: the stencil
     * stays lost, the depth draws */
    wrap_depth_writes++;
    w->plan = (struct poulsback_wide_clear){.planned = true, .depth = true};
    assert(!poulsback_context_wide_clear_commit(c, 0));
    assert(!poulsback_context_wide_plane_use(c, &used, true, false, true, false));
    c->refusal = NULL;
    assert(poulsback_context_wide_plane_use(c, &used, false, true, false, false) == -EOPNOTSUPP &&
           c->refusal && !strcmp(c->refusal, held));
    /* Another thread's write between this context's sync and its own write (the count one
     * further than this context's next): lost here, not taken as seen */
    w->plan = (struct poulsback_wide_clear){.planned = true, .depth = true, .stencil_whole = true};
    assert(!poulsback_context_wide_clear_commit(c, 0) &&
           !poulsback_wide_plane_shadowed(w, &used, true, true));
    wrap_depth_writes++; /* after the sync, before the increment */
    poulsback_wide_depth_written(w, &wrap_depth_writes);
    assert(w->depth_seen == wrap_depth_writes &&
           poulsback_wide_plane_shadowed(w, &used, true, false));
    /* the last whole clear: the depth and stencil clears the rebinds below keep */
    w->plan = (struct poulsback_wide_clear){.planned = true, .depth = true, .stencil_whole = true};
    assert(!poulsback_context_wide_clear_commit(c, 0) && w->has_clear_z && w->has_clear_s);
    assert(poulsback_context_wide_bind(c, &input, &staged) == 1);
    assert(!staged.zsbuf.texture && c->wide.depth == depth &&
           c->wide.planes[c->wide.plane].plane == plane && c->wide.has_clear_z);
    assert(poulsback_context_wide_bind(c, &deep, &staged) == 1);
    assert(staged.zsbuf.texture == plane && c->wide.planes[c->wide.plane].plane == plane &&
           c->wide.has_clear_z && c->wide.has_clear_s);
    /* a colour-only binding of another wide image whose stage has another size: the planes go,
     * and the depth they drew is lost (a later use refused by name), not read from a new plane */
    const struct sgx535_rect drawn = {100, 100, 200, 200};
    poulsback_wide_plane_drawn(&c->wide, &drawn, true, true);
    const struct pipe_resource tall_t = {.target = PIPE_TEXTURE_2D,
                                         .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                         .width0 = 2100,
                                         .height0 = 1500,
                                         .depth0 = 1,
                                         .array_size = 1,
                                         .bind = PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *tall = sized(screen, &tall_t);
    struct pipe_framebuffer_state other = {.width = 2100, .height = 1500, .nr_cbufs = 1};
    other.cbufs[0] = (struct pipe_surface){.texture = tall, .format = tall->format};
    assert(poulsback_context_wide_bind(c, &other, &staged) == 1);
    assert(!c->wide.planes[0].plane && c->wide.depth == depth && c->wide.z_lost.x0 <= 100 &&
           c->wide.z_lost.x1 >= 200 && c->wide.s_lost.y0 <= 100 && c->wide.s_lost.y1 >= 200);
    framebuffer(&c->base, &input);
    /* another depth nothing drew binds fresh, not lost; back to one whose count moved since
     * (drawn here before, or by another context): lost whole, no plane holds it */
    struct pipe_resource *depth2 = sized(screen, &zt);
    struct pipe_framebuffer_state deep2 = input;
    deep2.zsbuf = (struct pipe_surface){.texture = depth2, .format = depth2->format};
    wrap_depth_writes = 0;
    assert(poulsback_context_wide_bind(c, &deep2, &staged) == 1 && c->wide.depth == depth2 &&
           c->wide.z_lost.x1 <= c->wide.z_lost.x0);
    wrap_depth_writes = 5;
    assert(poulsback_context_wide_bind(c, &deep, &staged) == 1 && c->wide.depth == depth &&
           c->wide.z_lost.x0 == 0 && c->wide.z_lost.x1 == 3840 && c->wide.s_lost.y1 == 1080);
    framebuffer(&c->base, &input);
    pipe_resource_reference(&depth2, NULL);
    pipe_resource_reference(&tall, NULL);
    pipe_resource_reference(&depth, NULL);
    /* an import whose rows the 2D core cannot move takes no stage: its draws keep their name */
    struct pipe_resource *import = sized(screen, &t);
    padded = import;
    struct pipe_framebuffer_state imported = input;
    imported.cbufs[0] = (struct pipe_surface){.texture = import, .format = import->format};
    framebuffer(&c->base, &imported);
    /* its frame is the 3840-wide drawable, refused (as "a drawable over 2048 pixels") */
    assert(!c->error && !c->wide.active && c->fb.width == 3840 &&
           !poulsback_context_target_supported(c));
    padded = NULL;
    /* without a 2D core no window over 2048 takes a stage */
    has_2d = false;
    framebuffer(&c->base, &input);
    assert(!c->error && !c->wide.active && c->fb.width == 3840 &&
           !poulsback_context_target_supported(c));
    has_2d = true;
    framebuffer(&c->base, &input);
    assert(!c->error && c->wide.active);
    pipe_resource_reference(&import, NULL);
    /* a resize under 2048: the window system drops the drawable (and the depth went before); the
     * next binding, a small one, releases them with the stage and the planes at once */
    pipe_resource_reference(&back, NULL);
    const struct pipe_resource small_t = {.target = PIPE_TEXTURE_2D,
                                          .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                          .width0 = 1920,
                                          .height0 = 1080,
                                          .depth0 = 1,
                                          .array_size = 1,
                                          .bind = PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *resized = sized(screen, &small_t);
    struct pipe_framebuffer_state small = {.width = 1920, .height = 1080, .nr_cbufs = 1};
    small.cbufs[0] = (struct pipe_surface){.texture = resized, .format = resized->format};
    framebuffer(&c->base, &small);
    assert(!c->error && !c->wide.active && !c->wide.window && !c->wide.stage && !c->wide.depth &&
           !c->wide.planes[0].plane);
    c->bound[ELEMENTS] = c->bound[VS] = c->bound[RASTER] = NULL;
    c->vb[0] = (struct pipe_vertex_buffer){0};
    c->vb_count = 0;
    destroy(&c->base);
    pipe_resource_reference(&resized, NULL);
}

/* Each operation that a refusal skips counts as its own kind, for either sort of refusal. */
static void skipped_kinds(void)
{
    static const enum poulsback_metrics_skip kinds[] = {
        POULSBACK_METRICS_DRAW, POULSBACK_METRICS_CLEAR, POULSBACK_METRICS_BLIT,
        POULSBACK_METRICS_MAP};
    struct poulsback_context *c = calloc(1, sizeof(*c));
    assert(c);
    for (unsigned i = 0; i < ARRAY_SIZE(kinds); i++) {
        memset(counted, 0, sizeof(counted));
        poulsback_context_outcome(c, -EOPNOTSUPP, kinds[i]);
        poulsback_context_outcome(c, -ENOMEM, kinds[i]);
        for (unsigned k = 0; k < POULSBACK_METRICS_SKIPS; k++)
            assert(counted[k] == (k == (unsigned)kinds[i] ? 2u : 0u));
    }
    assert(!c->error && c->skipped == 2u * ARRAY_SIZE(kinds));
    free(c);
}

int main(void)
{
    struct pipe_screen screen = {
        .resource_create = sized, .resource_destroy = release, .fence_reference = fence_reference};
    struct pipe_screen foreign = {0};
    struct pipe_resource *front = resource(&screen), *back = resource(&screen);
    struct pipe_framebuffer_state input = {.width = 32, .height = 32, .nr_cbufs = 2}, one;
    struct poulsback_context *c = calloc(1, sizeof(*c));
    assert(c);
    c->base.screen = &screen;
    c->base.stream_uploader = u_upload_create_default(&c->base);
    c->base.const_uploader = c->base.stream_uploader;
    assert(c->base.stream_uploader);
    list_inithead(&c->states);
    assert(!poulsback_sampler_bank_create(&c->base, &c->samplers));
    input.cbufs[0] = (struct pipe_surface){.texture = front, .format = front->format};
    input.cbufs[1] = (struct pipe_surface){.texture = back, .format = back->format};
    poulsback_surface_fanout_target(&input, 0, &one);
    framebuffer(&c->base, &one);
    /* the binding holds the target twice: as bound and as given (bound_fb, pending clears) */
    assert(!c->error && flushes == 1 && front->reference.count == 3 && back->reference.count == 1);

    /* A bad second target cannot flush the old frame, change its binding or
     * leak a temporary reference to the already validated first target. */
    back->screen = &foreign;
    rejected(c, &input, -EINVAL);
    back->screen = &screen;
    back->bind = 0;
    rejected(c, &input, -EOPNOTSUPP);
    back->bind = PIPE_BIND_RENDER_TARGET;
    back->last_level = 1;
    rejected(c, &input, -EOPNOTSUPP);
    back->last_level = 0;
    back->array_size = 2;
    rejected(c, &input, -EOPNOTSUPP);
    back->array_size = 1;
    bad_layout = back;
    layout_error = -EPROTO;
    rejected(c, &input, -EPROTO);
    bad_layout = NULL;

    framebuffer(&c->base, &input);
    assert(!c->error && flushes == 2 && c->fanout.nr_cbufs == 2 &&
           c->fb.cbufs[0].texture == front && front->reference.count == 4 &&
           back->reference.count == 3);
    back->bind = 0;
    rejected(c, &input, -EOPNOTSUPP); /* an existing full binding is atomic too */
    back->bind = PIPE_BIND_RENDER_TARGET;
    c->base.set_framebuffer_state = framebuffer;
    c->base.create_depth_stencil_alpha_state = create_depth;
    c->base.bind_depth_stencil_alpha_state = bind_depth;
    c->base.delete_depth_stencil_alpha_state = delete_depth;
    read_only_stencil(c, front, back);
    replay_blend();
    allocation_failures(c);
    skipped_kinds();

    /* Teardown failure retains the whole graph, including both framebuffer
     * bindings. Successful teardown drops every binding's resource reference. */
    teardown_error = -EIO;
    destroy(&c->base);
    assert(c->error == -EIO && front->reference.count == 4 && back->reference.count == 3 &&
           c->fanout.nr_cbufs == 2 && !released);
    teardown_error = 0;
    destroy(&c->base);
    assert(front->reference.count == 1 && back->reference.count == 1 && !released);
    pipe_resource_reference(&front, NULL);
    pipe_resource_reference(&back, NULL);
    assert(released == 2);
    wide_targets(&screen);
    wide_replays(&screen);
    wide_dispatch(&screen);
    puts(
        "PASS fanout rejection atomicity, read-only stencil on both targets, temporary references, "
        "allocation failures without a stop, teardown retention and release");
    return 0;
}
