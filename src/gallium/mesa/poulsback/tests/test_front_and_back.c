// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* glDrawBuffer(GL_FRONT_AND_BACK) and GL_NONE on a window (docs/internals/mesa/draw-state.md,
 * connected state), through a real GL context of the locked Mesa on the product's screen, over the
 * capability table's kernel (test_captable_kernel.c), which runs no job.
 *
 * A draw goes into the front and then the back buffer. One that writes depth or stencil meets the
 * window's values from before it in both: the front's has a copy of them, and the back's writes the
 * window's own. The copy is made once and serves until something else may have written the window's
 * depth: a clear, a map, a flush, another framebuffer, another context or a pass that is missing.
 * Without a copy neither buffer is drawn. Any other draw reads the window's in both. A query counts
 * the front's alone. GL_NONE without a depth buffer draws nothing and skips nothing, but for a
 * query, which it cannot count.
 *
 * usage: poulsback-front-and-back */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/u_inlines.h"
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

enum { SIZE = 32 };
/* the window's buffers by attachment, and the draws of the current call: their targets */
static struct pipe_resource *buffers[ST_ATTACHMENT_COUNT];
static struct poulsback_context *context;
static unsigned skipped, draws, copies;
/* what becomes of the next copy, and which draw of the next call is lost with its frame (from 1) */
static enum { DONE, REFUSED, DROPPED, WRITTEN } copy; /* WRITTEN: another context maps the depth */
static unsigned lost;
/* the draw of the next call after which the copy is gone (from 1) */
static unsigned freed;
/* the draw of the next call before which another context maps the depth (from 1) */
static unsigned between;
static void other(bool map);
static void (*driver_blit)(struct pipe_context *, const struct pipe_blit_info *);
static void counted_blit(struct pipe_context *p, const struct pipe_blit_info *info)
{
    copies++;
    if (copy == REFUSED)
        context->blit_refusal = "the test's";
    else
        driver_blit(p, info);
    if (copy == DROPPED)
        context->capacity[CAPACITY_DROP]++;
    if (copy == WRITTEN)
        other(true);
}
static struct {
    const struct pipe_resource *colour, *depth;
    bool paused;
} drawn[4];
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    skipped++;
    __real_poulsback_metrics_skipped(what, why);
}
int __real_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *,
                                        const struct poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *,
                                        const struct poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *r,
                                        const struct poulsback_frame_shape *shape,
                                        const struct poulsback_frame_gpu_draw *g)
{
    CHECK(draws < ARRAY_SIZE(drawn));
    drawn[draws].colour = context->fb.cbufs[0].texture;
    drawn[draws].depth = context->fb.zsbuf.texture;
    drawn[draws++].paused = context->query_paused;
    if (draws == between)
        other(true);
    if (draws == lost)
        context->capacity[CAPACITY_DROP]++;
    if (draws == freed)
        pipe_resource_reference(&context->fanout_depth, NULL);
    return __real_poulsback_ws_render_draw_gpu(r, shape, g);
}

static bool validate(struct st_context *st, struct pipe_frontend_drawable *window,
                     const enum st_attachment_type *statts, unsigned count,
                     struct pipe_resource **out, struct pipe_resource **resolve)
{
    struct pipe_screen *screen = st->pipe->screen;
    (void)resolve;
    for (unsigned i = 0; i < count; i++) {
        const bool depth = statts[i] == ST_ATTACHMENT_DEPTH_STENCIL;
        const struct pipe_resource t = {
            .target = PIPE_TEXTURE_2D,
            .format = depth ? window->visual->depth_stencil_format : window->visual->color_format,
            .width0 = SIZE,
            .height0 = SIZE,
            .depth0 = 1,
            .array_size = 1,
            .bind = depth ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET};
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
    return st && window && statt == ST_ATTACHMENT_FRONT_LEFT;
}
/* The window's or a copy's depth and stencil words, all VALUE: written or compared. */
static void words(struct pipe_resource *r, bool write, uint32_t value)
{
    struct pipe_context *p = &context->base;
    struct pipe_transfer *t;
    uint8_t *map =
        pipe_texture_map(p, r, 0, 0, write ? PIPE_MAP_WRITE : PIPE_MAP_READ, 0, 0, SIZE, SIZE, &t);
    CHECK(map);
    const unsigned bytes = util_format_get_blocksize(r->format);
    for (unsigned y = 0; y < SIZE; y++)
        for (unsigned x = 0; x < SIZE; x++) {
            uint8_t *word = map + (size_t)y * t->stride + (size_t)x * bytes;
            if (write)
                memcpy(word, &value, bytes);
            CHECK(!memcmp(word, &value, bytes));
        }
    pipe_texture_unmap(p, t);
}
/* Draws a triangle into both buffers, the front with a copy of the depth when COPIED, which is made
 * anew when MADE. */
static void both(bool copied, bool made)
{
    draws = copies = 0;
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && !context->error);
    /* st asks for the front buffer at its first draw */
    const struct pipe_resource *front = buffers[ST_ATTACHMENT_FRONT_LEFT],
                               *back = buffers[ST_ATTACHMENT_BACK_LEFT],
                               *depth = buffers[ST_ATTACHMENT_DEPTH_STENCIL];
    /* the GPU copies a depth without stencil: a draw of its own, without a colour buffer */
    const unsigned first = made && depth->format != PIPE_FORMAT_Z24_UNORM_S8_UINT;
    CHECK(copies == made);
    CHECK(draws == first + 2u && (!first || !drawn[0].colour));
    CHECK(front && drawn[first].colour == front && !drawn[first].paused);
    CHECK(back && drawn[first + 1].colour == back && drawn[first + 1].paused);
    CHECK(drawn[first + 1].depth == depth);
    CHECK(copied ? drawn[first].depth && drawn[first].depth != depth : drawn[first].depth == depth);
}
/* A triangle without a copy of the depth: neither buffer has it. */
static void neither(void)
{
    draws = copies = 0;
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    /* a copy that the driver refuses counts itself */
    CHECK(copies == 1 && skipped == (copy == DONE ? 2u : 1u) && !context->error);
    for (unsigned i = 0; i < draws; i++)
        CHECK(!drawn[i].colour);
    copy = DONE;
    skipped = 0;
}
/* Another context clears the window's depth, or maps it for writing. */
static void other(bool map)
{
    struct pipe_screen *screen = context->base.screen;
    struct pipe_context *p = screen->context_create(screen, NULL, 0);
    struct pipe_resource *depth = buffers[ST_ATTACHMENT_DEPTH_STENCIL];
    CHECK(p);
    if (map) {
        struct pipe_transfer *t;
        CHECK(pipe_texture_map(p, depth, 0, 0, PIPE_MAP_WRITE, 0, 0, SIZE, SIZE, &t));
        pipe_texture_unmap(p, t);
    } else {
        const struct pipe_framebuffer_state fb = {
            .width = SIZE,
            .height = SIZE,
            .nr_cbufs = 1,
            .cbufs[0] = {.texture = buffers[ST_ATTACHMENT_BACK_LEFT],
                         .format = buffers[ST_ATTACHMENT_BACK_LEFT]->format},
            .zsbuf = {.texture = depth, .format = depth->format}};
        p->set_framebuffer_state(p, &fb);
        p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, NULL, NULL, 0.5, 0);
        p->flush(p, NULL, 0);
    }
    p->destroy(p);
}
/* A copy made while another context has the depth mapped holds none of what it writes until the
 * unmap. */
static void other_maps_around_a_draw(void)
{
    struct pipe_screen *screen = context->base.screen;
    struct pipe_context *p = screen->context_create(screen, NULL, 0);
    struct pipe_transfer *t;
    CHECK(p);
    CHECK(pipe_texture_map(p, buffers[ST_ATTACHMENT_DEPTH_STENCIL], 0, 0, PIPE_MAP_WRITE, 0, 0,
                           SIZE, SIZE, &t));
    if (t->resource->format == PIPE_FORMAT_Z24_UNORM_S8_UINT)
        neither(); /* the CPU's copy, which waits for no map */
    else
        both(true, true);
    pipe_texture_unmap(p, t);
    p->destroy(p);
    both(true, true);
    both(true, false);
}
static void depth_writes(void)
{
    struct pipe_resource *depth = buffers[ST_ATTACHMENT_DEPTH_STENCIL];
    GLuint query;
    words(depth, true, 0x5a123456u);
    GL(DepthMask)(GL_TRUE);
    both(true, true);
    const struct pipe_resource *made = context->fanout_depth;
    if (depth->format == PIPE_FORMAT_Z24_UNORM_S8_UINT) /* the CPU's copy: no job runs here */
        words(context->fanout_depth, false, 0x5a123456u);
    both(true, false);
    GL(DepthMask)(GL_FALSE);
    both(false, false);
    GL(DepthMask)(GL_TRUE);
    both(true, false);
    GL(GenQueries)(1, &query);
    GL(BeginQuery)(GL_SAMPLES_PASSED, query);
    both(true, false);
    GL(Clear)(GL_DEPTH_BUFFER_BIT);
    both(true, true);
    GL(EndQuery)(GL_SAMPLES_PASSED);
    GL(DeleteQueries)(1, &query);
    words(depth, true, 0x5a123456u);
    both(true, true);
    GL(Flush)();
    both(true, true);
    CHECK(context->fanout_depth == made);
    GL(DrawBuffer)(GL_BACK);
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(DrawBuffer)(GL_FRONT_AND_BACK);
    both(true, true);
    for (lost = 1; lost <= 2; lost++) { /* either pass's frame */
        both(true, false);
        const unsigned pass = lost;
        lost = 0;
        both(true, true);
        lost = pass;
    }
    lost = 0;
    other(false);
    both(true, true);
    other(true);
    both(true, true);
    for (between = 1; between <= 2; between++) { /* in either pass */
        both(true, false);
        const unsigned pass = between;
        between = 0;
        both(true, true);
        between = pass;
    }
    between = 0;
    GL(Clear)(GL_DEPTH_BUFFER_BIT);
    copy = WRITTEN;
    both(true, true);
    copy = DONE;
    both(true, true);
    other_maps_around_a_draw();
    freed = 2;
    both(true, false);
    freed = 0;
    both(true, true);
    GL(DepthMask)(GL_FALSE); /* a draw that writes no depth loses the copy too */
    freed = 2;
    both(false, false);
    freed = 0;
    GL(DepthMask)(GL_TRUE);
    both(true, true);
    GL(Clear)(GL_DEPTH_BUFFER_BIT);
    copy = REFUSED;
    neither();
    copy = DROPPED;
    neither();
    both(true, true);
    GL(DrawBuffer)(GL_BACK);
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(Flush)();
    CHECK(!context->fanout_depth);
    GL(DrawBuffer)(GL_FRONT_AND_BACK);
}
static void window(struct pipe_frontend_screen *frontend, enum pipe_format depth)
{
    static const float vertex[3][3] = {{0, 0, 0}, {0.5f, 0, 0}, {0, 0.5f, 0}};
    const struct st_visual visual = {.buffer_mask = ST_ATTACHMENT_FRONT_LEFT_MASK |
                                                    ST_ATTACHMENT_BACK_LEFT_MASK |
                                                    (depth ? ST_ATTACHMENT_DEPTH_STENCIL_MASK : 0),
                                     .color_format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                     .depth_stencil_format = depth};
    struct pipe_frontend_drawable window = {.stamp = 1,
                                            .ID = 1u + depth,
                                            .fscreen = frontend,
                                            .visual = &visual,
                                            .flush_front = flush_front,
                                            .validate = validate};
    struct st_context *st = gl_context_current(frontend, API_OPENGL_COMPAT, NULL);
    context = (struct poulsback_context *)st->pipe;
    driver_blit = context->base.blit;
    context->base.blit = counted_blit;
    title = depth ? util_format_name(depth) : "no depth";
    CHECK(st_api_make_current(st, &window, &window));
    GL(Viewport)(0, 0, SIZE, SIZE);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(3, GL_FLOAT, 0, vertex);
    GL(DrawBuffer)(GL_FRONT_AND_BACK);
    both(false, false);
    if (depth) {
        GL(Enable)(GL_DEPTH_TEST);
        GL(DepthMask)(GL_FALSE);
        both(false, false);
        depth_writes();
        GL(Disable)(GL_DEPTH_TEST);
    }
    if (depth == PIPE_FORMAT_Z24_UNORM_S8_UINT) {
        GL(Enable)(GL_STENCIL_TEST);
        GL(StencilFunc)(GL_EQUAL, 1, 0xff);
        both(false, false);
        GL(StencilOp)(GL_KEEP, GL_KEEP, GL_INCR);
        both(true, true);
        GL(Disable)(GL_STENCIL_TEST);
    }
    if (!depth) {
        GLuint query;
        GL(DrawBuffer)(GL_NONE);
        draws = 0;
        GL(DrawArrays)(GL_TRIANGLES, 0, 3);
        GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        GL(Flush)();
        CHECK(!draws && !skipped);
        GL(GenQueries)(1, &query);
        GL(BeginQuery)(GL_SAMPLES_PASSED, query);
        GL(DrawArrays)(GL_TRIANGLES, 0, 3);
        GL(Flush)();
        CHECK(!draws && skipped == 1);
        GL(EndQuery)(GL_SAMPLES_PASSED);
        GL(DeleteQueries)(1, &query);
        skipped = 0;
    }
    CHECK(GL(GetError)() == GL_NO_ERROR);
    st_api_make_current(st, NULL, NULL);
    st_destroy_context(st);
    st_api_destroy_drawable(&window);
    for (unsigned i = 0; i < ST_ATTACHMENT_COUNT; i++)
        pipe_resource_reference(&buffers[i], NULL);
}

int main(void)
{
    struct pipe_frontend_screen frontend = {0};
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    window(&frontend, PIPE_FORMAT_Z24_UNORM_S8_UINT);
    window(&frontend, PIPE_FORMAT_Z24X8_UNORM);
    window(&frontend, PIPE_FORMAT_Z16_UNORM);
    window(&frontend, PIPE_FORMAT_NONE);
    st_screen_destroy(&frontend);
    screen->destroy(screen);
    title = "the end";
    CHECK(!captable_held());
    puts("poulsback-front-and-back: ok");
    return 0;
}
