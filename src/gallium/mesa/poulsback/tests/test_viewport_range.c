// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The viewports that the driver sends in the place of GL's: those of wide points and lines, and those
 * that reach past the frame pixels at which the SGX535 holds a vertex, -1024 to 3071
 * (docs/internals/mesa/draw-state.md#viewports-past-the-vertex-range), through a real GL context of
 * the locked Mesa on the product's screen, over the capability table's kernel
 * (test_captable_kernel.c), which runs no job.
 *
 * Such a draw has a narrower viewport and four factors that place its vertices for it. Both
 * together put every point where GL's own viewport puts it, and the hardware clips at the band of
 * GL's viewport, or at the range's edge where that is nearer; the draw's mask stays GL's. For a
 * program whose position is a matrix's and one with a branch, a flat draw whose colours share the
 * position among them, and for a program without room for four constants, which reads the factors
 * as an input. A program without room at all skips the draw by name. A viewport whose clip band is
 * inside the range reaches the hardware as it is, with the program's own constants. In a window
 * over 2048 the range is that of the stage, for a viewport that hangs past the window's right edge
 * and for Mesa's blit over the whole window.
 *
 * Wide points and lines under a viewport that leaves a part of the target out
 * (docs/internals/mesa/draw-state.md#wide-points-and-lines-at-the-viewports-edge) are clipped at
 * the viewport and masked by the scissor and their own reach, in a framebuffer and a window, also
 * where the target alone changed. Thin ones, filled and outlined triangles, those of OpenGL ES and
 * those whose scissor lies inside the viewport keep GL's viewport and its mask. So do those of a
 * program without room, without a refusal in the trace, and those whose program made for them has no
 * link. Later draws do not try again a layout that the program made for such a shape refused.
 *
 * usage: poulsback-viewport-range */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "poulsback_vertex.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s: CHECK failed: %s\n", __FILE__, __LINE__, title, #x);       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static const char *title = "setup";
#include "test_gl_context.h"

/* the last draw's viewport words and vertex constants */
static unsigned skipped, draws, constant_count;
static float viewport[6], constants[SGX535_VERTEX_CONSTANTS];
static struct sgx535_rect cover;
static const char *skip_reason;
/* what the last draw's last element holds, where the driver wrote it into the frame's stream */
static const float *row;
static struct {
    const uint8_t *cpu;
    uint64_t va;
    uint32_t bytes;
} stream, previous_stream;
int __real_poulsback_ws_render_stream(struct poulsback_ws_render *, uint32_t, uint32_t, void **,
                                      uint64_t *, uint32_t *);
int __wrap_poulsback_ws_render_stream(struct poulsback_ws_render *, uint32_t, uint32_t, void **,
                                      uint64_t *, uint32_t *);
int __wrap_poulsback_ws_render_stream(struct poulsback_ws_render *r, uint32_t bytes,
                                      uint32_t alignment, void **cpu, uint64_t *va,
                                      uint32_t *handle)
{
    const int e = __real_poulsback_ws_render_stream(r, bytes, alignment, cpu, va, handle);
    previous_stream = stream;
    stream.cpu = *cpu, stream.va = *va, stream.bytes = bytes;
    return e;
}
static bool room = true;                     /* a program has room for the factors */
static struct poulsback_vertex_shader *made; /* the last program that has them */
static bool made_links = true;
struct poulsback_vertex_shader *
__real_poulsback_vertex_shader_narrowed(struct poulsback_vertex_shader *, const float words[4]);
struct poulsback_vertex_shader *
__wrap_poulsback_vertex_shader_narrowed(struct poulsback_vertex_shader *, const float words[4]);
struct poulsback_vertex_shader *
__wrap_poulsback_vertex_shader_narrowed(struct poulsback_vertex_shader *vs, const float words[4])
{
    return room ? made = __real_poulsback_vertex_shader_narrowed(vs, words) : NULL;
}
const struct poulsback_frame_gpu_program *__real_poulsback_vertex_shader_program_biased(
    struct poulsback_vertex_shader *, const uint8_t[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *, uint32_t, uint8_t,
    const struct sgx535_vertex_sampler[SGX535_VERTEX_SAMPLERS],
    const struct poulsback_vertex_bias *);
const struct poulsback_frame_gpu_program *__wrap_poulsback_vertex_shader_program_biased(
    struct poulsback_vertex_shader *, const uint8_t[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *, uint32_t, uint8_t,
    const struct sgx535_vertex_sampler[SGX535_VERTEX_SAMPLERS],
    const struct poulsback_vertex_bias *);
const struct poulsback_frame_gpu_program *__wrap_poulsback_vertex_shader_program_biased(
    struct poulsback_vertex_shader *vs, const uint8_t components[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *tc, uint32_t tc_count, uint8_t clip_planes,
    const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS],
    const struct poulsback_vertex_bias *bias)
{
    if (!made_links && vs == made)
        return NULL;
    return __real_poulsback_vertex_shader_program_biased(vs, components, tc, tc_count, clip_planes,
                                                         forms, bias);
}
static unsigned biased; /* outputs given the draw's bias, the first step of a biased link */
bool __real_sgx535_vertex_nir_bias(struct sgx535_vertex_nir_program *,
                                   const struct sgx535_vertex_nir_program *, uint16_t, uint32_t,
                                   uint32_t, bool);
bool __wrap_sgx535_vertex_nir_bias(struct sgx535_vertex_nir_program *,
                                   const struct sgx535_vertex_nir_program *, uint16_t, uint32_t,
                                   uint32_t, bool);
bool __wrap_sgx535_vertex_nir_bias(struct sgx535_vertex_nir_program *p,
                                   const struct sgx535_vertex_nir_program *ir, uint16_t location,
                                   uint32_t t, uint32_t words, bool scaled)
{
    biased++;
    return __real_sgx535_vertex_nir_bias(p, ir, location, t, words, scaled);
}
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    skip_reason = why;
    skipped++;
    __real_poulsback_metrics_skipped(what, why);
}
static const struct poulsback_context *driver;
int __real_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *, const poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *, const poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *r,
                                        const poulsback_frame_shape *shape,
                                        const struct poulsback_frame_gpu_draw *g)
{
    /* A twiddled target loads its old colour with a quad before the application draw. */
    if (driver && g->program == &driver->load_program) {
        CHECK(g->count == 6 && g->element_count == 2 && g->fragment &&
              g->fragment->texture_bo_count);
        /* This quad reserved its rows after the application's. */
        CHECK(g->element[0].address == stream.va);
        stream = previous_stream;
        return __real_poulsback_ws_render_draw_gpu(r, shape, g);
    }
    CHECK(g->fragment && g->fragment->has_viewport);
    memcpy(viewport, g->fragment->viewport, sizeof(viewport));
    memcpy(constants, g->constants, 4u * g->constant_count);
    constant_count = g->constant_count;
    const struct poulsback_frame_gpu_element *last = &g->element[g->element_count - 1u];
    if (!last->stride && last->dwords == 4 && last->address - stream.va < stream.bytes)
        row = (const float *)(stream.cpu + (last->address - stream.va));
    CHECK(g->cover);
    cover = *g->cover;
    draws++;
    return __real_poulsback_ws_render_draw_gpu(r, shape, g);
}

enum { SIZE = 2048 };
static void draw(GLenum shade)
{
    draws = 0, row = NULL;
    GL(ShadeModel)(shade);
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && draws == 1);
    /* nothing that the driver bound for the draw stays */
    const unsigned buffers = driver->vb_count;
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(Flush)();
    CHECK(driver->vb_count == buffers && !driver->sent_viewport);
}
/* A draw under glViewport(ORIGIN, SIZE), whose rows go from the target's bottom up; FULL: by the
 * program without room. */
static void past(const GLint origin[2], const GLsizei size[2], GLenum shade, bool full)
{
    GL(Viewport)(origin[0], origin[1], size[0], size[1]);
    draw(shade);
    CHECK(constant_count > 4 && !row == !full);
    CHECK(cover.x0 == MAX2(origin[0], 0) && cover.x1 == MIN2(origin[0] + size[0], SIZE) &&
          cover.y0 == MAX2(origin[1], 0) && cover.y1 == MIN2(origin[1] + size[1], SIZE));
    for (unsigned a = 0; a < 2; a++) {
        const float t = viewport[2 * a], s = viewport[2 * a + 1];
        const float *k = (full ? row : constants + constant_count - 4) + 2 * a;
        const float low = (float)origin[a], high = (float)(origin[a] + size[a]);
        /* the clip band, a quarter of the size around the viewport, inside the range */
        const float band = (float)size[a] / 4.0f;
        const float first = MAX2(low - band, -1024.0f), last = MIN2(high + band, 3071.9375f);
        CHECK(fabsf(t - 1.5f * fabsf(s) - first) < 1.0f / 1024.0f &&
              fabsf(t + 1.5f * fabsf(s) - last) < 1.0f / 1024.0f);
        for (float ndc = -1.0f; ndc <= 1.0f; ndc += 0.125f)
            for (float w = 0.5f; w <= 4.0f; w *= 2.0f) {
                const float at = (k[0] * (ndc * w) + k[1] * w) / w * s + t;
                CHECK(fabsf(at - (low + (ndc + 1.0f) * 0.5f * (high - low))) < 1.0f / 64.0f);
            }
    }
}
static void cases(bool full)
{
    static const struct {
        const char *name;
        GLint origin[2];
        GLsizei size[2];
    } views[] = {{"past the right edge", {1000, 0}, {2048, 64}},
                 {"past the left edge", {-2000, 0}, {2048, 64}},
                 {"past the top", {0, 600}, {64, 2048}},
                 {"past the bottom", {3, -2040}, {64, 2048}},
                 {"past two edges", {2040, -1500}, {2048, 1510}},
                 {"the band alone past the left edge", {-513, 0}, {2048, 64}},
                 {"the band alone past the right edge", {512, 0}, {2048, 64}}};
    title = "the band up to the left edge";
    GL(Viewport)(-512, 0, SIZE, 64);
    draw(GL_SMOOTH);
    const unsigned own = constant_count;
    CHECK(viewport[0] == 512.0f && viewport[1] == 1024.0f);
    title = "the band up to the right edge";
    GL(Viewport)(511, 0, SIZE, 64);
    draw(GL_SMOOTH);
    CHECK(constant_count == own && viewport[0] == 1535.0f && viewport[1] == 1024.0f);
    for (unsigned i = 0; i < ARRAY_SIZE(views); i++) {
        title = views[i].name;
        past(views[i].origin, views[i].size, GL_SMOOTH, full);
        CHECK(constant_count == own + (full ? 0 : 4));
        if (!full)
            past(views[i].origin, views[i].size, GL_FLAT, false);
    }
    title = "inside the range again";
    GL(Viewport)(0, 0, SIZE, 64);
    draw(GL_SMOOTH);
    CHECK(constant_count == own && viewport[0] == 1024.0f && viewport[1] == 1024.0f);
}

/* FRAGMENT NULL: fixed-function fragments */
static GLuint use_both(const char *source, const char *fragment)
{
    const GLuint program = GL(CreateProgram)();
    GLint linked = 0;
    for (unsigned k = 0; k < (fragment ? 2u : 1u); k++) {
        const GLuint shader = GL(CreateShader)(k ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        GL(ShaderSource)(shader, 1, k ? &fragment : &source, NULL);
        GL(CompileShader)(shader);
        GL(AttachShader)(program, shader);
    }
    GL(LinkProgram)(program);
    GL(GetProgramiv)(program, GL_LINK_STATUS, &linked);
    CHECK(linked);
    GL(UseProgram)(program);
    return program;
}
static void use(const char *source)
{
    use_both(source, NULL);
}

/* A program that reads 128 constants, with INPUTS added to its colour. */
static void use_full(const char *declared, const char *inputs)
{
    char source[2048];
    int n = snprintf(source, sizeof(source),
                     "uniform vec4 u[40]; %s"
                     "void main() { gl_Position = gl_Vertex; gl_FrontColor = vec4(0.0)%s;\n",
                     declared, inputs);
    for (unsigned k = 0; k < 40; k++)
        n += snprintf(source + n, sizeof(source) - n, "gl_FrontColor += u[%u] * gl_Vertex;\n", k);
    snprintf(source + n, sizeof(source) - n, "}\n");
    use(source);
}

enum { WIDE = 2560, ROWS = 64 };
static uint32_t window_size[2] = {WIDE, ROWS};
static struct pipe_resource *buffers[ST_ATTACHMENT_COUNT];
static bool validate(struct st_context *st, struct pipe_frontend_drawable *window,
                     const enum st_attachment_type *statts, unsigned count,
                     struct pipe_resource **out, struct pipe_resource **resolve)
{
    struct pipe_screen *screen = st->pipe->screen;
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = window->visual->color_format,
                                    .width0 = window_size[0],
                                    .height0 = (uint16_t)window_size[1],
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET};
    (void)resolve;
    for (unsigned i = 0; i < count; i++) {
        if (!buffers[statts[i]])
            buffers[statts[i]] = screen->resource_create(screen, &t);
        CHECK(buffers[statts[i]]);
        pipe_resource_reference(&out[i], buffers[statts[i]]);
    }
    return true;
}
static bool flush_front(struct st_context *st, struct pipe_frontend_drawable *window,
                        enum st_attachment_type statt)
{
    return st && window && statt == ST_ATTACHMENT_BACK_LEFT;
}
static void wide_window(struct pipe_frontend_screen *frontend, const float (*vertex)[3])
{
    const struct st_visual visual = {.buffer_mask = ST_ATTACHMENT_BACK_LEFT_MASK,
                                     .color_format = PIPE_FORMAT_B8G8R8A8_UNORM};
    struct pipe_frontend_drawable window = {.stamp = 1,
                                            .ID = 1,
                                            .fscreen = frontend,
                                            .visual = &visual,
                                            .flush_front = flush_front,
                                            .validate = validate};
    struct st_context *st = gl_context_current(frontend, API_OPENGL_COMPAT, NULL);
    title = "a window over 2048";
    driver = (const struct poulsback_context *)st->pipe;
    CHECK(st_api_make_current(st, &window, &window));
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(3, GL_FLOAT, 0, vertex);
    GL(Viewport)(1200, 0, 2048, ROWS);
    skipped = draws = 0;
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && draws && driver->wide.active);
    const float left = 1200.0f - (float)driver->wide.view.x, s = viewport[1], t = viewport[0];
    const float *k = constants + constant_count - 4;
    CHECK(left >= -1024.0f && fabsf(t + 1.5f * s - 3071.9375f) < 1.0f / 1024.0f);
    for (float ndc = -1.0f; ndc <= 1.0f; ndc += 0.125f)
        CHECK(fabsf((k[0] * ndc + k[1]) * s + t - (left + (ndc + 1.0f) * 1024.0f)) < 1.0f / 64.0f);
    /* Mesa's blit over the whole window, cut to the last stage. Its viewport is the window's; an
     * application's is at most a stage wide, so one that leaves the range covers no stage, and its
     * quad would need a load anyway. */
    GLint most[2];
    GLuint texture, framebuffer;
    GL(GetIntegerv)(GL_MAX_VIEWPORT_DIMS, most);
    CHECK(most[0] == 2048 && most[1] == 2048);
    GL(GenTextures)(1, &texture);
    GL(BindTexture)(GL_TEXTURE_2D, texture);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GL(GenFramebuffers)(1, &framebuffer);
    GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, framebuffer);
    GL(FramebufferTexture2D)(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    GL(Enable)(GL_SCISSOR_TEST);
    GL(Scissor)(WIDE - 2048, 0, 2048, ROWS);
    draws = 0;
    GL(BlitFramebuffer)(0, 0, 64, 64, 0, 0, WIDE, ROWS, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && draws == 1);
    CHECK(driver->wide.view.x == WIDE - 2048 && driver->viewport_past);
    k = constants + constant_count - 6; /* two scales of the texture coordinate follow */
    for (float ndc = -1.0f; ndc <= 1.0f; ndc += 0.125f)
        CHECK(fabsf((k[0] * ndc + k[1]) * viewport[1] + viewport[0] -
                    ((ndc + 1.0f) * WIDE / 2.0f - (WIDE - 2048))) < 1.0f / 64.0f);
    st_api_make_current(st, NULL, NULL);
    st_destroy_context(st);
    st_api_destroy_drawable(&window);
    for (unsigned i = 0; i < ST_ATTACHMENT_COUNT; i++)
        pipe_resource_reference(&buffers[i], NULL);
}

/* The box of the last draw's cut holds all that the hardware can draw of it under the viewport that
 * it has: the clip band, and half of a point or line of 17 pixels, the largest, past that. */
static void box_held(void)
{
    const struct sgx535_rect *b = &driver->mask_box;
    const int32_t from[2] = {b->x0, b->y0}, to[2] = {b->x1, b->y1},
                  end[2] = {(int32_t)driver->fb.width, (int32_t)driver->fb.height};
    for (unsigned a = 0; a < 2; a++) {
        const float t = viewport[2 * a], far = 1.5f * fabsf(viewport[2 * a + 1]) + 8.5f;
        CHECK(from[a] >= 0 && (!from[a] || (float)from[a] <= t - far));
        CHECK(to[a] <= end[a] && (to[a] == end[a] || (float)to[a] >= t + far));
    }
}
/* The last draw's mask, X0 to X1 and the rows Y0 to Y1. */
static void masked(int x0, int y0, int x1, int y1)
{
    if (driver->mask_cut)
        box_held();
    const struct sgx535_rect want = {x0, y0, x1, y1};
    if (memcmp(&cover, &want, sizeof(want)))
        fprintf(stderr, "%s: mask %d,%d,%d,%d\n", title, cover.x0, cover.y0, cover.x1, cover.y1);
    CHECK(!memcmp(&cover, &want, sizeof(want)));
    CHECK(driver->mask_cut
              ? !memcmp(&driver->mask, &want, sizeof(want))
              : !x0 && !y0 && x1 == (int)driver->fb.width && y1 == (int)driver->fb.height);
}
/* One draw of three vertices of MODE. */
static void shape(GLenum mode)
{
    skipped = draws = 0;
    GL(DrawArrays)(mode, 0, 3);
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && draws == 1 && !driver->sent_viewport);
}
/* The last draw went to the hardware with GL's viewport, whose first column and row are LOW and
 * whose size is SIDE. */
static void as_given(const float low[2], const float side[2])
{
    for (unsigned a = 0; a < 2; a++)
        CHECK(viewport[2 * a] == low[a] + side[a] / 2 && fabsf(viewport[2 * a + 1]) == side[a] / 2);
}
/* The last draw was clipped at that viewport, inside the vertex range, and its vertices stay where
 * GL has them. */
static void clipped(const float low[2], const float side[2], bool flip)
{
    const float *k = constants + constant_count - 4;
    for (unsigned a = 0; a < 2; a++, k += 2) {
        const float t = viewport[2 * a], s = viewport[2 * a + 1], high = low[a] + side[a];
        const float from = t - 1.5f * fabsf(s), to = t + 1.5f * fabsf(s);
        CHECK((s < 0) == (a && flip));
        /* a sixteenth of a pixel outside, where a line's cut end is past the edge's pixel */
        CHECK(fabsf(from - MAX2(low[a] - 0.0625f, -1024.0f)) < 1.0f / 1024.0f);
        CHECK(fabsf(to - MIN2(high + 0.0625f, 3071.9375f)) < 1.0f / 1024.0f);
        for (float ndc = -1.0f; ndc <= 1.0f; ndc += 0.125f)
            for (float w = 0.5f; w <= 4.0f; w *= 2.0f) {
                const float at = (k[0] * (ndc * w) + k[1] * w) / w * s + t;
                const float want = (a && flip ? 1.0f - ndc : 1.0f + ndc) * 0.5f * side[a] + low[a];
                CHECK(fabsf(at - want) < 1.0f / 1024.0f);
            }
    }
}
/* Points and lines with the viewport's lower left corner at 100, 200 of a target WIDTH x HEIGHT;
 * FLIP: its rows go from the top down, a window's. */
static void shapes(int width, int height, bool flip)
{
    const int y = flip ? height - 280 : 200;
    const float low[2] = {100, (float)y}, side[2] = {64, 80};
    GL(Viewport)(100, 200, 64, 80);
    title = "a triangle in a part of the target";
    shape(GL_TRIANGLES);
    masked(100, y, 164, y + 80);
    as_given(low, side);
    title = "thin points and lines";
    shape(GL_POINTS);
    masked(100, y, 164, y + 80);
    as_given(low, side);
    shape(GL_LINE_STRIP);
    masked(100, y, 164, y + 80);
    as_given(low, side);
    title = "wide points";
    GL(PointSize)(16);
    shape(GL_POINTS);
    masked(91, y - 9, 173, y + 89);
    clipped(low, side, flip);
    title = "smooth points, squares one pixel larger";
    GL(PointSize)(15);
    GL(Enable)(GL_POINT_SMOOTH);
    shape(GL_POINTS);
    GL(Disable)(GL_POINT_SMOOTH);
    GL(PointSize)(16);
    masked(91, y - 9, 173, y + 89);
    clipped(low, side, flip);
    title = "wide lines";
    GL(LineWidth)(6);
    shape(GL_LINE_STRIP);
    masked(96, y - 4, 168, y + 84);
    clipped(low, side, flip);
    title = "a triangle after them";
    shape(GL_TRIANGLES);
    masked(100, y, 164, y + 80);
    as_given(low, side);
    title = "wide outlines";
    GL(PolygonMode)(GL_FRONT_AND_BACK, GL_LINE);
    shape(GL_TRIANGLES);
    masked(100, y, 164, y + 80);
    as_given(low, side);
    GL(PolygonMode)(GL_FRONT_AND_BACK, GL_FILL);
    title = "wide lines with a pattern";
    GL(LineStipple)(1, 0x00ff);
    GL(Enable)(GL_LINE_STIPPLE);
    shape(GL_LINE_STRIP);
    GL(Disable)(GL_LINE_STIPPLE);
    masked(96, y - 4, 168, y + 84);
    clipped(low, side, flip);
    title = "a scissor across the viewport's edge";
    GL(Enable)(GL_SCISSOR_TEST);
    GL(Scissor)(98, 210, 40, 300);
    shape(GL_POINTS);
    if (flip)
        masked(98, y - 9, 138, height - 210);
    else
        masked(98, 210, 138, y + 89);
    clipped(low, side, flip);
    title = "a scissor inside the viewport";
    GL(Scissor)(100, 200, 64, 80);
    shape(GL_POINTS);
    masked(100, y, 164, y + 80);
    as_given(low, side);
    GL(Disable)(GL_SCISSOR_TEST);
    if (!flip) { /* a window's own viewport has no words */
        title = "a viewport as large as the target";
        GL(Viewport)(0, 0, width, height);
        shape(GL_POINTS);
        masked(0, 0, width, height);
        as_given((const float[2]){0, 0}, (const float[2]){(float)width, (float)height});
    }
    title = "a viewport that leaves out the target's lower rows alone";
    GL(Viewport)(0, 200, width, height - 200);
    shape(GL_POINTS);
    masked(0, flip ? 0 : 191, width, flip ? height - 191 : height);
    clipped((const float[2]){0, flip ? 0.0f : 200.0f},
            (const float[2]){(float)width, (float)height - 200}, flip);
    title = "a viewport that leaves out the target's right columns alone";
    GL(Viewport)(0, 0, 64, height);
    shape(GL_POINTS);
    masked(0, 0, 73, height);
    clipped((const float[2]){0, 0}, (const float[2]){64, (float)height}, flip);
    title = "a viewport past the target's corner";
    GL(Viewport)(width - 40, height - 20, 64, 80);
    shape(GL_POINTS);
    const float corner[2] = {(float)width - 40, flip ? -60.0f : (float)height - 20};
    clipped(corner, side, flip);
    if (flip)
        masked(width - 49, 0, width, 29);
    else
        masked(width - 49, height - 29, width, height);
    GL(PointSize)(1);
    GL(LineWidth)(1);
}
/* A wide line that no program made for it draws: it has GL's viewport and is not skipped.
 * TRACED_REFUSAL: the trace names one, that of the program made. */
static void shape_unmade(bool traced_refusal)
{
    char traced[512];
    FILE *log = tmpfile();
    const int errors = dup(STDERR_FILENO);
    CHECK(log && errors >= 0 && dup2(fileno(log), STDERR_FILENO) == STDERR_FILENO);
    shape(GL_LINE_STRIP);
    CHECK(dup2(errors, STDERR_FILENO) == STDERR_FILENO && !close(errors));
    rewind(log);
    traced[fread(traced, 1, sizeof(traced) - 1u, log)] = 0;
    CHECK(!fclose(log) && !strstr(traced, "refused") == !traced_refusal);
    masked(100, 200, 164, 280);
    as_given((const float[2]){100, 200}, (const float[2]){64, 80});
}
static void shapes_by_program(void)
{
    const float low[2] = {100, 200}, side[2] = {64, 80};
    title = "wide lines under a viewport past the vertex range";
    GL(LineWidth)(6);
    GL(Viewport)(1000, 0, SIZE, 64);
    shape(GL_LINE_STRIP);
    masked(996, 0, SIZE, 68);
    clipped((const float[2]){1000, 0}, (const float[2]){SIZE, 64}, false);
    title = "a size from the program";
    use("void main() { gl_Position = gl_Vertex; gl_FrontColor = vec4(1.0);\n"
        "    gl_PointSize = gl_Vertex.x * 40.0; }\n");
    GL(Enable)(GL_VERTEX_PROGRAM_POINT_SIZE);
    GL(Viewport)(100, 200, 64, 80);
    shape(GL_POINTS);
    masked(91, 191, 173, 289);
    clipped(low, side, false);
    GL(Disable)(GL_VERTEX_PROGRAM_POINT_SIZE);
    title = "wide lines of a program without room";
    room = false;
    shape_unmade(false);
    room = true;
    title = "wide lines of a program that has no link when made for them";
    made_links = false, made = NULL;
    shape_unmade(true);
    CHECK(made);
    made_links = true;
    title = "wide lines whose factors are an input";
    use_full("", "");
    row = NULL;
    shape(GL_LINE_STRIP);
    CHECK(row);
    masked(96, 196, 168, 284);
    GL(UseProgram)(0);
    GL(LineWidth)(1);
}
/* Two textures whose coordinates the vertex program would bias and scale for the fragment program.
 * One with a loop cannot, and the one made of it for wide lines and points cannot either: each is
 * asked once for a layout, not in every draw. */
static void shapes_link_once(void)
{
    static const GLsizei size[2][2] = {{300, 200}, {100, 60}};
    static const GLenum modes[3] = {GL_LINE_STRIP, GL_POINTS, GL_TRIANGLES};
    title = "wide shapes of a program with a loop";
    for (unsigned k = 0; k < 2u; k++) {
        GLuint texture;
        GL(ActiveTexture)(GL_TEXTURE0 + k);
        GL(GenTextures)(1, &texture);
        GL(BindTexture)(GL_TEXTURE_2D, texture);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, size[k][0], size[k][1], 0, GL_RGBA,
                       GL_UNSIGNED_BYTE, NULL);
    }
    const GLuint program =
        use_both("uniform int rounds;\n"
                 "void main() { vec4 p = gl_Vertex;\n"
                 "    for (int i = 0; i < rounds; i++) p = p.yzwx * 0.5 + gl_Vertex;\n"
                 "    gl_TexCoord[0].xy = p.xy; gl_TexCoord[1].xy = p.zw;\n"
                 "    gl_Position = gl_Vertex; }\n",
                 "uniform sampler2D one, two; uniform vec2 factor;\n"
                 "void main() { gl_FragColor = texture2D(one, gl_TexCoord[0].xy * factor) +\n"
                 "    texture2D(two, gl_TexCoord[1].xy); }\n");
    GL(Uniform1i)(GL(GetUniformLocation)(program, "two"), 1);
    GL(Uniform2f)(GL(GetUniformLocation)(program, "factor"), 0.75f, 0.5f);
    GL(Uniform1i)(GL(GetUniformLocation)(program, "rounds"), 9);
    GL(Viewport)(0, 0, SIZE / 2, SIZE);
    GL(PointSize)(16);
    GL(LineWidth)(6);
    for (unsigned k = 0; k < 3u; k++) {
        const unsigned before = biased;
        for (unsigned n = 0; n < 6u; n++) { /* until the variants for these uniforms are made */
            GL(Clear)(GL_COLOR_BUFFER_BIT);
            shape(modes[k]);
            GL(Finish)();
        }
        const unsigned made = biased;
        CHECK(made != before);
        for (unsigned n = 0; n < 10u; n++)
            shape(modes[k]);
        if (biased != made)
            fprintf(stderr, "mode %x: %u tries in ten draws\n", modes[k], biased - made);
        CHECK(biased == made);
    }
    GL(UseProgram)(0);
    GL(ActiveTexture)(GL_TEXTURE0);
    GL(PointSize)(1);
    GL(LineWidth)(1);
}
/* The viewport stays and the target below it changes: one that it covers, a larger one, and the
 * first again. */
static void shapes_in_targets(struct pipe_frontend_screen *frontend, const float (*vertex)[3])
{
    enum { SMALL = 64, LARGE = 256 };
    static const float low[2] = {0, 0}, side[2] = {SMALL, SMALL};
    struct st_context *st = gl_context_current(frontend, API_OPENGL_COMPAT, NULL);
    GLint small, large;
    title = "targets of two sizes";
    driver = (const struct poulsback_context *)st->pipe;
    gl_target(LARGE);
    GL(GetIntegerv)(GL_FRAMEBUFFER_BINDING, &large);
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    gl_target(SMALL);
    GL(GetIntegerv)(GL_FRAMEBUFFER_BINDING, &small);
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(3, GL_FLOAT, 0, vertex);
    GL(PointSize)(16);
    shape(GL_POINTS);
    masked(0, 0, SMALL, SMALL);
    as_given(low, side);
    title = "a larger target under the same viewport";
    GL(BindFramebuffer)(GL_FRAMEBUFFER, (GLuint)large);
    shape(GL_POINTS);
    masked(0, 0, SMALL + 9, SMALL + 9);
    clipped(low, side, false);
    title = "the first target again";
    GL(BindFramebuffer)(GL_FRAMEBUFFER, (GLuint)small);
    shape(GL_POINTS);
    masked(0, 0, SMALL, SMALL);
    as_given(low, side);
    st_destroy_context(st);
}
/* A window that is not over 2048. */
enum { NARROW = 640, HIGH = 480 };
static void shapes_in_window(struct pipe_frontend_screen *frontend, const float (*vertex)[3])
{
    const struct st_visual visual = {.buffer_mask = ST_ATTACHMENT_BACK_LEFT_MASK,
                                     .color_format = PIPE_FORMAT_B8G8R8A8_UNORM};
    struct pipe_frontend_drawable window = {.stamp = 1,
                                            .ID = 2,
                                            .fscreen = frontend,
                                            .visual = &visual,
                                            .flush_front = flush_front,
                                            .validate = validate};
    struct st_context *st = gl_context_current(frontend, API_OPENGL_COMPAT, NULL);
    title = "a window";
    window_size[0] = NARROW, window_size[1] = HIGH;
    driver = (const struct poulsback_context *)st->pipe;
    CHECK(st_api_make_current(st, &window, &window));
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(3, GL_FLOAT, 0, vertex);
    shapes(NARROW, HIGH, true);
    st_api_make_current(st, NULL, NULL);
    st_destroy_context(st);
    st_api_destroy_drawable(&window);
    for (unsigned i = 0; i < ST_ATTACHMENT_COUNT; i++)
        pipe_resource_reference(&buffers[i], NULL);
}
/* OpenGL ES 2.0 clips points and lines in depth alone, and the viewport cuts their pixels. */
static void shapes_es2(struct pipe_frontend_screen *frontend, const float (*vertex)[3])
{
    static const char *const source[2] = {
        "attribute vec4 p; void main() { gl_Position = p; gl_PointSize = 16.0; }",
        "void main() { gl_FragColor = vec4(1.0); }"};
    static const GLenum stage[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
    const float low[2] = {100, 200}, side[2] = {64, 80};
    struct st_context *st = gl_context_current(frontend, API_OPENGLES2, NULL);
    const GLuint program = GL(CreateProgram)();
    title = "OpenGL ES 2.0";
    driver = (const struct poulsback_context *)st->pipe;
    gl_target(512);
    for (unsigned k = 0; k < 2; k++) {
        const GLuint shader = GL(CreateShader)(stage[k]);
        GL(ShaderSource)(shader, 1, &source[k], NULL);
        GL(CompileShader)(shader);
        GL(AttachShader)(program, shader);
    }
    GL(BindAttribLocation)(program, 0, "p");
    GL(LinkProgram)(program);
    GL(UseProgram)(program);
    GL(EnableVertexAttribArray)(0);
    GL(VertexAttribPointer)(0, 3, GL_FLOAT, GL_FALSE, 0, vertex);
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(Viewport)(100, 200, 64, 80);
    GL(LineWidth)(6);
    shape(GL_POINTS);
    masked(100, 200, 164, 280);
    as_given(low, side);
    shape(GL_LINE_STRIP);
    masked(100, 200, 164, 280);
    as_given(low, side);
    st_destroy_context(st);
}

int main(void)
{
    static const float vertex[3][3] = {{0, 0, 0}, {0.5f, 0, 0}, {0, 0.5f, 0}};
    struct pipe_frontend_screen frontend = {0};
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    setenv("POULSBACK_TRACE", "1", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(SIZE);
    driver = (const struct poulsback_context *)st->pipe;
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(3, GL_FLOAT, 0, vertex);
    shapes(SIZE, SIZE, false);
    shapes_by_program();
    shapes_link_once();
    cases(false);
    use("void main() {\n"
        "    if (gl_Vertex.x > 0.1) gl_Position = gl_Vertex;\n"
        "    else gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
        "    gl_FrontColor = gl_Vertex + gl_Color;\n"
        "}\n");
    cases(false);
    use_full("", "");
    cases(true);
    use_full("attribute vec4 a, b, c, d, e, f, g, h, i, j, k, l, m, n, o;\n",
             "+ a + b + c + d + e + f + g + h + i + j + k + l + m + n + o");
    title = "every attribute read";
    GL(Viewport)(1000, 0, SIZE, 64);
    draw(GL_SMOOTH);
    CHECK(viewport[1] < 1024.0f);
    title = "no room";
    room = false;
    draws = 0;
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(Flush)();
    CHECK(!draws && skipped == 1 && !strcmp(skip_reason, "a viewport past the vertex range"));
    GL(Viewport)(0, 0, SIZE, 64);
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(Flush)();
    CHECK(draws == 1 && skipped == 1);
    st_destroy_context(st);
    room = true;
    wide_window(&frontend, vertex);
    shapes_in_targets(&frontend, vertex);
    shapes_in_window(&frontend, vertex);
    shapes_es2(&frontend, vertex);
    st_screen_destroy(&frontend);
    screen->destroy(screen);
    title = "the end";
    CHECK(!captable_held());
    puts("poulsback-viewport-range: ok");
    return 0;
}
