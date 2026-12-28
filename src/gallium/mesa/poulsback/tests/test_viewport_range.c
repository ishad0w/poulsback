// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Viewports that reach past the frame pixels at which the SGX535 holds a vertex, -1024 to 3071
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
} stream;
int __real_poulsback_ws_render_stream(struct poulsback_ws_render *, uint32_t, uint32_t, void **,
                                      uint64_t *, uint32_t *);
int __wrap_poulsback_ws_render_stream(struct poulsback_ws_render *, uint32_t, uint32_t, void **,
                                      uint64_t *, uint32_t *);
int __wrap_poulsback_ws_render_stream(struct poulsback_ws_render *r, uint32_t bytes,
                                      uint32_t alignment, void **cpu, uint64_t *va,
                                      uint32_t *handle)
{
    const int e = __real_poulsback_ws_render_stream(r, bytes, alignment, cpu, va, handle);
    stream.cpu = *cpu, stream.va = *va, stream.bytes = bytes;
    return e;
}
static bool room = true; /* a program has room for the factors */
struct poulsback_vertex_shader *
__real_poulsback_vertex_shader_narrowed(struct poulsback_vertex_shader *, const float words[4]);
struct poulsback_vertex_shader *
__wrap_poulsback_vertex_shader_narrowed(struct poulsback_vertex_shader *, const float words[4]);
struct poulsback_vertex_shader *
__wrap_poulsback_vertex_shader_narrowed(struct poulsback_vertex_shader *vs, const float words[4])
{
    return room ? __real_poulsback_vertex_shader_narrowed(vs, words) : NULL;
}
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    skip_reason = why;
    skipped++;
    __real_poulsback_metrics_skipped(what, why);
}
int __real_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *, const poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *, const poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *r,
                                        const poulsback_frame_shape *shape,
                                        const struct poulsback_frame_gpu_draw *g)
{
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
static const struct poulsback_context *driver;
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

static void use(const char *source)
{
    const GLuint shader = GL(CreateShader)(GL_VERTEX_SHADER), program = GL(CreateProgram)();
    GLint linked = 0;
    GL(ShaderSource)(shader, 1, &source, NULL);
    GL(CompileShader)(shader);
    GL(AttachShader)(program, shader);
    GL(LinkProgram)(program);
    GL(GetProgramiv)(program, GL_LINK_STATUS, &linked);
    CHECK(linked);
    GL(UseProgram)(program);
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
static struct pipe_resource *buffers[ST_ATTACHMENT_COUNT];
static bool validate(struct st_context *st, struct pipe_frontend_drawable *window,
                     const enum st_attachment_type *statts, unsigned count,
                     struct pipe_resource **out, struct pipe_resource **resolve)
{
    struct pipe_screen *screen = st->pipe->screen;
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = window->visual->color_format,
                                    .width0 = WIDE,
                                    .height0 = ROWS,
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

int main(void)
{
    static const float vertex[3][3] = {{0, 0, 0}, {0.5f, 0, 0}, {0, 0.5f, 0}};
    struct pipe_frontend_screen frontend = {0};
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(SIZE);
    driver = (const struct poulsback_context *)st->pipe;
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(3, GL_FLOAT, 0, vertex);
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
    screen->destroy(screen);
    title = "the end";
    CHECK(!captable_held());
    puts("poulsback-viewport-range: ok");
    return 0;
}
