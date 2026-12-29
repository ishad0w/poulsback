// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The window depth that a GLX swap over the whole screen leaves out of memory
 * (docs/internals/mesa/frames.md#glx-swaps-over-the-whole-screen), through a real GL context of the
 * locked Mesa on the product's screen, over the capability table's kernel (test_captable_kernel.c),
 * which runs no job.
 *
 * A model stands in for the jobs. Each program here covers whole cells of a grid of four by four, so
 * 16 depth and stencil values are the whole buffer. What it clears and draws is replayed twice: with
 * the loads and stores that the driver asked for in each job, into the depth buffer's own memory,
 * where GL's reads find it, and as GL defines it, on a buffer that keeps everything. A job that loads nothing starts at the farthest depth and with stencil that nobody
 * knows (docs/hardware/3d.md). A frame is right when the same draws pass their tests in both and no
 * test that GL defines met unknown stencil, and a read when it returns GL's value. The clock is the
 * test's, too.
 *
 * Whether a program is one whose swaps leave depth out from the first on is asked of this program
 * again, under that program's file name.
 *
 * usage: poulsback-swap-depth */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/driconf.h"
#include "util/os_time.h"
#include "util/u_inlines.h"
#include "util/xmlconfig.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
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

enum { LEARN = 300, FAR = 0xffffff, NOBODY_KNOWS = 0x5a };
/* cells, a bit each, by rows from the bottom left as GL counts; the masks here are rectangles */
enum { GRID = 4, CELLS = GRID * GRID, LEFT = 0x3333, RIGHT = 0xcccc, BOTH = 0xffff };
static const int64_t FRAME_NS = 16000000, PAUSE_NS = 250000000;

struct cell {
    uint32_t depth;
    uint8_t stencil;
    bool unknown; /* the stencil: nothing wrote all of it */
};
struct window {
    struct pipe_frontend_drawable base;
    unsigned size, back;
    struct pipe_resource *colour[2], *depth; /* the other colour is the front */
    struct cell gl[CELLS];                   /* what GL's buffer holds */
    bool known; /* GL defines it: nothing does before its first whole write */
};
static struct window *drawn, *others;
static struct poulsback_context *context;
static struct st_context *current;

/* what the program did since the last job, noted ahead of the GL call: a draw to two buffers ends
 * jobs inside it. The last UNDER_WAY steps are of a clear that does not belong to a job it ends. */
struct step {
    enum { CLEAR_DEPTH, CLEAR_STENCIL, DRAW } kind;
    unsigned cells;
    uint32_t depth;
    GLenum func; /* a draw's depth test, or 0 */
    bool write;  /* its depth write */
    uint8_t stencil, mask;
    GLenum test, op; /* its stencil test and what a pass does, or 0 */
};
static struct step steps[64];
static unsigned step_count, under_way;
static struct {
    unsigned jobs;
    bool loaded, left_out; /* the last job's */
    bool wrong;            /* a draw passed its tests where GL's would not, or the reverse */
    bool lost;             /* the swap to come may drop its frame */
} frame;
static struct cell scratch[CELLS]; /* the engine's, between the jobs of a split */
static bool split_open;
static int64_t now = 1;

int64_t __wrap_os_time_get_nano(void);
int64_t __wrap_os_time_get_nano(void)
{
    return now;
}
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    fprintf(stderr, "skipped (%d): %s\n", (int)what, why ? why : "");
    CHECK(!"every draw reaches a job");
}
static bool passes(GLenum func, uint32_t value, uint32_t with)
{
    switch (func) {
    case GL_LESS:
        return value < with;
    case GL_LEQUAL:
        return value <= with;
    case GL_GREATER:
        return value > with;
    case GL_EQUAL:
        return value == with;
    default:
        return true;
    }
}
/* STEPS on H; each draw's passes in PASSED, a bit per cell, and its tests of unknown stencil in
 * UNKNOWN. */
static void replay(struct cell h[CELLS], uint16_t passed[ARRAY_SIZE(steps)],
                   uint16_t unknown[ARRAY_SIZE(steps)])
{
    for (unsigned i = 0; i < step_count; i++) {
        const struct step *s = &steps[i];
        passed[i] = unknown[i] = 0;
        for (unsigned k = 0; k < CELLS; k++) {
            if (!(s->cells & (1u << k)))
                continue;
            if (s->kind == CLEAR_DEPTH) {
                h[k].depth = s->depth;
            } else if (s->kind == CLEAR_STENCIL) {
                h[k].stencil = (uint8_t)((h[k].stencil & ~s->mask) | (s->stencil & s->mask));
                h[k].unknown &= s->mask != 0xff;
                continue;
            }
            if (s->kind == DRAW && s->test == GL_EQUAL && h[k].unknown)
                unknown[i] |= (uint16_t)(1u << k);
            if (s->kind == DRAW && passes(s->test, s->stencil, h[k].stencil) &&
                passes(s->func, s->depth, h[k].depth)) {
                passed[i] |= (uint16_t)(1u << k);
                if (s->func && s->write)
                    h[k].depth = s->depth;
                if (s->op == GL_REPLACE)
                    h[k].stencil = s->stencil, h[k].unknown = false;
            }
        }
    }
}
/* The window's words in memory: read, or written where the job at PLACE renders. */
static void memory(struct poulsback_ws_render *r, struct poulsback_ws_depth *depth,
                   const struct poulsback_ws_target *place, struct cell h[CELLS])
{
    const bool write = place != NULL;
    const struct poulsback_ws_box all = {.width = drawn->size, .height = drawn->size};
    void *address;
    uint32_t stride;
    int e = poulsback_ws_depth_cpu_access(depth, write, &all, &address, &stride);
    if (e == -EBUSY && !poulsback_ws_render_reap(r))
        e = poulsback_ws_depth_cpu_access(depth, write, &all, &address, &stride);
    CHECK(!e);
    for (unsigned y = 0; y < drawn->size; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)address + (size_t)y * stride);
        for (unsigned x = 0; x < drawn->size; x++) {
            struct cell *at =
                &h[(drawn->size - 1 - y) * GRID / drawn->size * GRID + x * GRID / drawn->size];
            if (write && place->region_width &&
                (x - place->region_x >= place->region_width ||
                 y - place->region_y >= place->region_height))
                continue;
            if (write)
                row[x] = at->depth | (uint32_t)at->stencil << 24;
            else
                *at = (struct cell){row[x] & FAR, (uint8_t)(row[x] >> 24), false};
        }
    }
    CHECK(!poulsback_ws_depth_cpu_end(depth));
}
int __real_poulsback_ws_render_submit_engine(struct poulsback_ws_render *,
                                             struct poulsback_ws_image *,
                                             const struct poulsback_ws_target *,
                                             struct poulsback_ws_depth *, bool,
                                             struct pipe_fence_handle **, uint64_t *,
                                             enum poulsback_publication *, bool *);
int __wrap_poulsback_ws_render_submit_engine(struct poulsback_ws_render *,
                                             struct poulsback_ws_image *,
                                             const struct poulsback_ws_target *,
                                             struct poulsback_ws_depth *, bool,
                                             struct pipe_fence_handle **, uint64_t *,
                                             enum poulsback_publication *, bool *);
int __wrap_poulsback_ws_render_submit_engine(struct poulsback_ws_render *r,
                                             struct poulsback_ws_image *target,
                                             const struct poulsback_ws_target *place,
                                             struct poulsback_ws_depth *depth, bool split,
                                             struct pipe_fence_handle **fence, uint64_t *id,
                                             enum poulsback_publication *publication,
                                             bool *rejected)
{
    const bool ours = drawn && depth && context && r == context->render &&
                      context->scene_depth_target == drawn->depth;
    struct cell tile[CELLS];
    for (unsigned k = 0; k < CELLS; k++)
        tile[k] = (struct cell){FAR, NOBODY_KNOWS, true};
    if (ours && split_open)
        memcpy(tile, scratch, sizeof(tile));
    else if (ours && !place->no_depth_load)
        memory(r, depth, NULL, tile);
    const int e = __real_poulsback_ws_render_submit_engine(r, target, place, depth, split, fence,
                                                           id, publication, rejected);
    if (e)
        return e; /* the driver submits the job again, or drops it */
    if (!ours)
        return e;
    uint16_t passed[ARRAY_SIZE(steps)], right[ARRAY_SIZE(steps)], met[ARRAY_SIZE(steps)],
        undefined[ARRAY_SIZE(steps)];
    if (!drawn->known)
        memcpy(drawn->gl, tile, sizeof(tile));
    drawn->known = true;
    step_count -= under_way;
    replay(tile, passed, met);
    replay(drawn->gl, right, undefined);
    for (unsigned i = 0; i < step_count; i++)
        frame.wrong |= (((passed[i] ^ right[i]) | met[i]) & ~undefined[i]) != 0;
    frame.jobs++;
    frame.loaded = !place->no_depth_load;
    frame.left_out = place->no_depth_store;
    if (split)
        memcpy(scratch, tile, sizeof(tile));
    else if (!place->no_depth_store && !place->zfree)
        memory(r, depth, place, tile);
    split_open = split;
    memmove(steps, &steps[step_count], under_way * sizeof(*steps));
    step_count = under_way;
    return e;
}

static bool validate(struct st_context *st, struct pipe_frontend_drawable *base,
                     const enum st_attachment_type *statts, unsigned count,
                     struct pipe_resource **out, struct pipe_resource **resolve)
{
    struct pipe_screen *screen = st->pipe->screen;
    struct window *w = (struct window *)base;
    (void)resolve;
    for (unsigned i = 0; i < count; i++) {
        const bool depth = statts[i] == ST_ATTACHMENT_DEPTH_STENCIL;
        const struct pipe_resource t = {
            .target = PIPE_TEXTURE_2D,
            .format = depth ? base->visual->depth_stencil_format : base->visual->color_format,
            .width0 = w->size,
            .height0 = (uint16_t)w->size,
            .depth0 = 1,
            .array_size = 1,
            .bind = depth ? PIPE_BIND_DEPTH_STENCIL
                          : PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET};
        const bool front = statts[i] == ST_ATTACHMENT_FRONT_LEFT;
        struct pipe_resource **own = depth ? &w->depth : &w->colour[w->back ^ front];
        CHECK(depth || front || statts[i] == ST_ATTACHMENT_BACK_LEFT);
        if (!*own)
            *own = screen->resource_create(screen, &t);
        CHECK(*own);
        pipe_resource_reference(&out[i], *own);
    }
    return true;
}
/* Mesa's DRI frontend shows no back buffer this way. */
static bool flush_front(struct st_context *st, struct pipe_frontend_drawable *window,
                        enum st_attachment_type statt)
{
    (void)st, (void)window;
    return statt == ST_ATTACHMENT_FRONT_LEFT;
}
static struct window *window_open(struct pipe_frontend_screen *frontend,
                                  const struct st_visual *visual)
{
    static int id;
    struct window *w = calloc(1, sizeof(*w));
    CHECK(w);
    w->size = 32;
    w->base = (struct pipe_frontend_drawable){.stamp = 1,
                                              .ID = ++id,
                                              .fscreen = frontend,
                                              .visual = visual,
                                              .flush_front = flush_front,
                                              .validate = validate};
    return w;
}
static void window_buffers_drop(struct window *w)
{
    pipe_resource_reference(&w->colour[0], NULL);
    pipe_resource_reference(&w->colour[1], NULL);
    pipe_resource_reference(&w->depth, NULL);
    w->known = false;
    p_atomic_inc(&w->base.stamp);
}
static void window_close(struct window *w)
{
    st_api_destroy_drawable(&w->base);
    window_buffers_drop(w);
    free(w);
}
/* the corners of the next draw, in clip space */
static float corner[4][2];
/* the box of CELLS: its first column and row, and their numbers */
struct box {
    int x, y, width, height;
};
static struct box box_of(unsigned cells)
{
    struct box b = {GRID, GRID, 0, 0};
    for (int k = 0; k < CELLS; k++)
        if (cells & 1u << k)
            b.x = MIN2(b.x, k % GRID), b.y = MIN2(b.y, k / GRID);
    for (int k = 0; k < CELLS; k++)
        if (cells & 1u << k)
            b.width = MAX2(b.width, k % GRID + 1 - b.x),
            b.height = MAX2(b.height, k / GRID + 1 - b.y);
    return b;
}
/* ST becomes current with W to draw into and READ to read from. */
static void make_current(struct st_context *st, struct window *w, struct window *read)
{
    CHECK(st_api_make_current(st, &w->base, &read->base));
    CHECK(!step_count);
    current = st;
    context = (struct poulsback_context *)st->pipe;
    drawn = w;
    GL(Viewport)(0, 0, (GLsizei)w->size, (GLsizei)w->size);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(2, GL_FLOAT, 0, corner);
}
/* A swap: the depth's job stored nothing, or did; the frame was right. */
static bool swap_as(unsigned flags)
{
    struct pipe_fence_handle *fence = NULL;
    frame.jobs = 0, frame.left_out = false;
    st_context_flush(current, ST_FLUSH_FRONT | flags, &fence, NULL, NULL);
    context->base.screen->fence_reference(context->base.screen, &fence, NULL);
    if (frame.lost)
        step_count = 0;
    frame.lost = false;
    CHECK(!step_count && !context->error && GL(GetError)() == GL_NO_ERROR);
    CHECK(!context->swap_depth.partial); /* the next frame's plain draws do nothing for it */
    drawn->back ^= 1u;
    p_atomic_inc(&drawn->base.stamp);
    st_context_invalidate_state(current, ST_INVALIDATE_FB_STATE);
    now += FRAME_NS;
    return frame.left_out;
}
static bool swap(void)
{
    return swap_as(ST_FLUSH_END_OF_FRAME | ST_FLUSH_POULSBACK_WHOLE_SCREEN);
}
/* Whether the frames since the last call were right. */
static bool right(void)
{
    const bool wrong = frame.wrong;
    frame.wrong = false;
    return !wrong;
}
static uint32_t word(double depth)
{
    return (uint32_t)lrint(depth * FAR);
}
static struct step *step(unsigned kind, unsigned cells)
{
    CHECK(step_count < ARRAY_SIZE(steps));
    steps[step_count] = (struct step){.kind = kind, .cells = cells};
    return &steps[step_count++];
}
static void scissor(unsigned cells)
{
    const struct box b = box_of(cells);
    const int side = (int)drawn->size / GRID;
    if (cells == BOTH) {
        GL(Disable)(GL_SCISSOR_TEST);
        return;
    }
    GL(Enable)(GL_SCISSOR_TEST);
    GL(Scissor)(b.x * side, b.y * side, b.width * side, b.height * side);
}
static void viewport(unsigned cells)
{
    const struct box b = box_of(cells);
    const int side = (int)drawn->size / GRID;
    GL(Viewport)(b.x * side, b.y * side, b.width * side, b.height * side);
}
/* glClear of BUFFERS in CELLS, stencil through MASK. */
static void clear(GLbitfield buffers, unsigned cells, double depth, uint8_t stencil, uint8_t mask)
{
    /* one of everything drops what the open job has drawn, so nobody sees whether that was right */
    if (cells == BOTH && mask == 0xff &&
        buffers == (GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT))
        step_count = 0;
    const unsigned before = step_count;
    GLint target;
    if (buffers & GL_DEPTH_BUFFER_BIT)
        step(CLEAR_DEPTH, cells)->depth = word(depth);
    if (buffers & GL_STENCIL_BUFFER_BIT) {
        struct step *s = step(CLEAR_STENCIL, cells);
        s->stencil = stencil, s->mask = mask;
    }
    scissor(cells);
    GL(ClearDepth)(depth);
    GL(ClearStencil)(stencil);
    GL(StencilMask)(mask);
    GL(GetIntegerv)(GL_DRAW_BUFFER, &target);
    under_way = target == GL_FRONT_AND_BACK ? 0 : step_count - before;
    GL(Clear)(buffers);
    under_way = 0;
    GL(StencilMask)(0xff);
    scissor(BOTH);
}
/* What keeps a draw inside its cells: its corners alone, which the driver does not know, a scissor
 * or the viewport round it, or the viewport of its left half, past which wide points reach. */
enum limit { CORNERS, SCISSOR, VIEWPORT, POINTS };
static enum limit limit;
static void quad(unsigned cells)
{
    const struct box b = limit == CORNERS ? box_of(cells) : (struct box){0, 0, GRID, GRID};
    for (int k = 0; k < 4; k++) {
        const bool right = k == 1 || k == 2, top = k >= 2;
        corner[k][0] = (float)(b.x + right * b.width) * 2.0f / GRID - 1.0f;
        corner[k][1] = (float)(b.y + top * b.height) * 2.0f / GRID - 1.0f;
    }
    if (limit == POINTS) { /* one in the middle of two by two cells, on its viewport's right edge */
        const int side = (int)drawn->size / GRID;
        const struct box at = box_of(cells);
        CHECK(at.width == 2 && at.height == 2);
        corner[0][0] = 1, corner[0][1] = 0;
        GL(Viewport)(at.x * side, at.y * side, side, 2 * side);
        GL(PointSize)((float)(2 * side));
        GL(DrawArrays)(GL_POINTS, 0, 1);
    } else {
        if (limit == SCISSOR)
            scissor(cells);
        if (limit == VIEWPORT)
            viewport(cells);
        GL(DrawArrays)(GL_TRIANGLE_FAN, 0, 4);
    }
    scissor(BOTH);
    viewport(BOTH);
}
/* Draws CELLS at DEPTH with the depth test FUNC (0: none). */
static void draw(unsigned cells, double depth, GLenum func, bool write)
{
    struct step *s = step(DRAW, cells);
    s->depth = word(depth), s->func = func, s->write = write;
    if (func) {
        GL(Enable)(GL_DEPTH_TEST);
        GL(DepthFunc)(func);
    }
    GL(DepthMask)(write);
    GL(DepthRange)(depth, depth);
    quad(cells);
    GL(DepthMask)(GL_TRUE);
    GL(Disable)(GL_DEPTH_TEST);
}
/* Draws CELLS where the stencil is STENCIL (TEST GL_EQUAL), or writes it there (OP GL_REPLACE). */
static void draw_stencil(unsigned cells, uint8_t stencil, GLenum test, GLenum op)
{
    struct step *s = step(DRAW, cells);
    s->stencil = stencil, s->test = test, s->op = op;
    GL(Enable)(GL_STENCIL_TEST);
    GL(StencilFunc)(test, stencil, 0xff);
    GL(StencilOp)(GL_KEEP, GL_KEEP, op);
    quad(cells);
    GL(Disable)(GL_STENCIL_TEST);
}
/* What glReadPixels returns of a cell's depth; *RIGHT: it is GL's. */
static uint32_t read_depth(unsigned cell, bool *is_right)
{
    GLfloat value;
    const struct window *w = others ? others : drawn;
    GL(ReadPixels)((GLint)(cell % GRID * w->size / GRID + 3),
                   (GLint)(cell / GRID * w->size / GRID + 5), 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT,
                   &value);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    const uint32_t got = word((double)value);
    /* Z16 keeps 16 bits of it */
    *is_right = labs((long)got - (long)w->gl[cell].depth) <= 0x100;
    return got;
}
static bool reads_right(void)
{
    bool all = true, is_right;
    for (unsigned k = 0; k < CELLS; k++) {
        read_depth(k, &is_right);
        all &= is_right;
    }
    return all;
}
/* A game's frame: a clear of depth (and BUFFERS), a world with a hidden part, and what lies on top
 * without a depth test. */
static void clean_frame(GLbitfield buffers)
{
    clear(GL_DEPTH_BUFFER_BIT | buffers, BOTH, 1, 0, 0xff);
    draw(BOTH, 0.5, GL_LESS, true);
    draw(LEFT, 0.25, GL_LESS, true);
    draw(BOTH, 0.375, GL_LESS, true);
    draw(BOTH, 0, 0, false);
}
static void clean_frames(unsigned n, unsigned *left_out)
{
    *left_out = 0;
    for (unsigned i = 0; i < n; i++) {
        clean_frame(0);
        *left_out += swap();
    }
}
/* Clean frames until the driver leaves the store out, which takes FIRST of them: LEARN, or one for
 * a program that never needs old depth. From then on a frame has nothing to load. */
static unsigned first = LEARN;
static void learn(GLbitfield buffers)
{
    for (unsigned i = 1; i <= first + 20; i++) {
        clean_frame(buffers);
        CHECK(swap() == (i >= first));
        CHECK(frame.jobs == 1 && (i <= first || !frame.loaded));
    }
    CHECK(right() && !poulsback_resource_zs_valid_mask(drawn->depth));
}
/* The context stores at every swap from now on, however clean its frames are. */
static void never_again(void)
{
    unsigned left_out;
    clean_frames(LEARN + 100, &left_out);
    CHECK(!left_out && right() && reads_right());
}
/* Quake's old trick: no clear, and each frame the other half of the depth range, the other way. */
static void z_trick_frame(void)
{
    static unsigned n;
    if (n++ & 1) {
        draw(BOTH, 0.5, GL_GREATER, true);
        draw(LEFT, 0.875, GL_GREATER, true);
        draw(BOTH, 0.75, GL_GREATER, true);
    } else {
        draw(BOTH, 0.4375, GL_LESS, true);
        draw(LEFT, 0.125, GL_LESS, true);
        draw(BOTH, 0.25, GL_LESS, true);
    }
}
static void z_trick_right(unsigned frames)
{
    for (unsigned i = 0; i < frames; i++) {
        z_trick_frame();
        CHECK(!swap() && right());
    }
}

/* The cases. Each has a context and a window of its own. */
static struct pipe_frontend_screen *screen_of;
static const struct st_visual *visual_of;
static struct st_context *own;
static struct window *mine;

static void learns(void)
{
    learn(0);
}
static void learns_with_stencil(void)
{
    learn(GL_STENCIL_BUFFER_BIT);
    /* a frame that leaves stencil alone keeps what is there, so stencil is learnt anew */
    clean_frame(0);
    CHECK(!swap());
    learn(GL_STENCIL_BUFFER_BIT);
}
/* The same frame in other clears: colour first, and a colour mask that is not whole. */
static void learns_other_clears(void)
{
    for (unsigned i = 1; i <= LEARN; i++) {
        GL(ClearColor)(0.5, 0.5, 0.5, 1);
        if (i & 1) {
            GL(Clear)(GL_COLOR_BUFFER_BIT);
            draw(BOTH, 0, 0, false); /* a sky without a depth test */
            clean_frame(GL_STENCIL_BUFFER_BIT);
        } else {
            GL(ColorMask)(GL_TRUE, GL_FALSE, GL_TRUE, GL_TRUE);
            clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, BOTH, 1, 0,
                  0xff);
            GL(ColorMask)(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            clean_frame(GL_STENCIL_BUFFER_BIT);
        }
        CHECK(swap() == (i == LEARN));
    }
    CHECK(right());
}
/* A window that does not cover the screen, and EGL's swap, never count; leaving the whole screen
 * ends it at once. */
static void only_whole_screen(void)
{
    for (unsigned i = 0; i < LEARN + 100; i++) {
        clean_frame(0);
        CHECK(!swap_as(ST_FLUSH_END_OF_FRAME));
    }
    learn(0);
    clean_frame(0);
    CHECK(!swap_as(ST_FLUSH_END_OF_FRAME) && reads_right());
}
static void whole_screen_anew(void)
{
    learn(0);
    clean_frame(0);
    CHECK(!swap_as(ST_FLUSH_END_OF_FRAME));
    CHECK(poulsback_resource_zs_valid_mask(drawn->depth) & POULSBACK_ZS_VALID_DEPTH);
    learn(0);
}
/* EGL's: st invalidates the depth, and the first swap leaves it out. */
static void egl_as_before(void)
{
    for (unsigned i = 0; i < 3; i++) {
        clean_frame(0);
        context->base.invalidate_resource(&context->base, drawn->depth);
        CHECK(swap_as(ST_FLUSH_END_OF_FRAME) && right());
    }
}
static void pause_anew(void)
{
    learn(0);
    now += PAUSE_NS - FRAME_NS;
    clean_frame(0);
    CHECK(swap());
    now += PAUSE_NS - FRAME_NS + 1;
    learn(0);
}
/* Frames without depth in between: a menu. They count neither way, and what the last frame before
 * them left is there. */
static void menu(void)
{
    unsigned left_out;
    clean_frames(LEARN - 1, &left_out);
    for (unsigned i = 0; i < 100; i++) {
        draw(BOTH, 0, 0, false);
        CHECK(!swap());
    }
    CHECK(!left_out && reads_right() && right());
    never_again(); /* the read's part in it */
}
static void menu_counts_nothing(void)
{
    unsigned left_out;
    clean_frames(LEARN - 2, &left_out);
    for (unsigned i = 0; i < 100; i++) {
        draw(BOTH, 0, 0, false);
        CHECK(!swap());
    }
    clean_frame(0);
    CHECK(!left_out && !swap());
    clean_frame(0);
    CHECK(swap() && right());
}
/* (a) The trick from the first frame. */
static void z_trick(void)
{
    z_trick_right(LEARN + 100);
    never_again();
}
/* (b) Depth read in the frame after its swap. */
static void read_after_swap(void)
{
    clean_frame(0);
    swap();
    CHECK(reads_right());
    never_again();
}
/* (c) Clears that leave something which the frame uses: a half, a masked stencil, a masked depth; and
 * a use before the clear. */
static void partial(void)
{
    for (unsigned i = 0; i < LEARN + 100; i++) {
        clear(GL_DEPTH_BUFFER_BIT, LEFT, 1, 0, 0xff);
        draw(LEFT, 0.5, GL_LESS, true);
        draw(BOTH, 0.75 - i / 1024.0, GL_LESS, true); /* on the right nearer in each frame */
        CHECK(!swap() && right());
    }
    never_again();
}
static void partial_by_corners(void)
{
    /* everything that uses depth stays inside the cleared half, by its corners alone */
    for (unsigned i = 0; i < LEARN + 100; i++) {
        clear(GL_DEPTH_BUFFER_BIT, LEFT, 1, 0, 0xff);
        draw(LEFT, 0.5, GL_LESS, true);
        CHECK(!swap() && right());
    }
}
/* Clears of a rectangle, and draws that a scissor, a viewport or both keep inside it, while a status
 * bar under the whole viewport uses no depth: as clean as frames that clear everything. */
static void by_region(void)
{
    for (unsigned way = 0; way < 4; way++) {
        for (unsigned i = 1; i <= LEARN + 20; i++) {
            const unsigned view = way & 1 ? 0x7770 : LEFT;
            clear(GL_DEPTH_BUFFER_BIT | GL_COLOR_BUFFER_BIT | (way & 2 ? GL_STENCIL_BUFFER_BIT : 0),
                  view, 1, 0, 0xff);
            limit = way & 1 ? VIEWPORT : SCISSOR;
            draw(view, 0.5, GL_LESS, true);
            draw(view & 0x0ff0, 0.25, GL_LESS, true);
            draw(view, 0.375, GL_LESS, true);
            if (way & 2)
                draw_stencil(view, 0, GL_EQUAL, GL_KEEP);
            limit = CORNERS;
            draw(BOTH, 0, 0, false);
            CHECK(swap() == (i >= LEARN) && right());
            CHECK(frame.jobs == 1 && (i <= LEARN || !frame.loaded));
        }
        /* a menu's pause between the ways */
        now += PAUSE_NS;
    }
}
/* One frame of a program that clears VIEW and draws CELLS inside LIMIT. */
static void region_frame(unsigned view, enum limit by, unsigned cells)
{
    clear(GL_DEPTH_BUFFER_BIT, view, 1, 0, 0xff);
    limit = by;
    draw(cells, 0.5, GL_LESS, true);
    limit = CORNERS;
}
static void region_never(unsigned view, enum limit by, unsigned cells)
{
    for (unsigned i = 0; i < LEARN + 20; i++) {
        region_frame(view, by, cells);
        CHECK(!swap() && right());
    }
    never_again();
}
static void region_across(void)
{
    region_never(LEFT, SCISSOR, 0x7777);
}
static void region_outside(void)
{
    region_never(LEFT, VIEWPORT, 0x8888);
}
/* The scissor of the clear is gone when the draw comes. */
static void region_scissor_ends(void)
{
    region_never(0x0ff0, CORNERS, 0x0ff0);
}
/* A wide point whose centre lies on the edge of the cleared viewport reaches past it. */
static void region_points_past(void)
{
    for (unsigned i = 0; i < LEARN + 20; i++) {
        clear(GL_DEPTH_BUFFER_BIT, LEFT, 1, 0, 0xff);
        limit = POINTS;
        draw(0x0660, 0.5, GL_LESS, true);
        limit = CORNERS;
        CHECK(!swap() && right());
    }
    never_again();
}
static void region_points_inside(void)
{
    for (unsigned i = 1; i <= LEARN + 2; i++) {
        clear(GL_DEPTH_BUFFER_BIT, 0x7777, 1, 0, 0xff);
        limit = POINTS;
        draw(0x0033, 0.5, GL_LESS, true);
        limit = CORNERS;
        CHECK(swap() == (i >= LEARN) && right());
    }
}
/* Two clears: one inside the other, one beside the other, and all of it at last. */
static void regions_joined(void)
{
    static const unsigned pairs[][2] = {
        {0x7777, 0x0330}, {0x0330, 0x7777}, {LEFT, RIGHT}, {0xff00, 0x00ff}, {0x0fff, 0xff00}};
    for (unsigned k = 0; k < ARRAY_SIZE(pairs); k++) {
        const unsigned both = pairs[k][0] | pairs[k][1];
        for (unsigned i = 1; i <= LEARN + 2; i++) {
            clear(GL_DEPTH_BUFFER_BIT, pairs[k][0], 1, 0, 0xff);
            region_frame(pairs[k][1], SCISSOR, both);
            CHECK(swap() == (i >= LEARN) && right());
        }
        now += PAUSE_NS;
    }
}
/* Panes that touch at a corner, and a test in a third: a box round both would hide it. */
static void region_panes(void)
{
    for (unsigned i = 0; i < LEARN + 20; i++) {
        clear(GL_DEPTH_BUFFER_BIT, 0x0033, 1, 0, 0xff);
        clear(GL_DEPTH_BUFFER_BIT, 0xcc00, 1, 0, 0xff);
        limit = SCISSOR;
        draw(0x0033, 0.5, GL_LESS, true);
        draw(0x00cc, 0.75 - i / 1024.0, GL_LESS, true); /* nearer in each frame */
        limit = CORNERS;
        CHECK(!swap() && right());
    }
    never_again();
}
/* Stencil has a rectangle of its own. */
static void region_stencil(void)
{
    for (unsigned i = 1; i <= LEARN + 2; i++) {
        clear(GL_DEPTH_BUFFER_BIT, BOTH, 1, 0, 0xff);
        clear(GL_STENCIL_BUFFER_BIT, LEFT, 1, 3, 0xff);
        limit = SCISSOR;
        draw_stencil(LEFT, 3, GL_EQUAL, GL_REPLACE);
        draw(BOTH, 0.5, GL_LESS, true);
        limit = CORNERS;
        CHECK(swap() == (i >= LEARN) && right());
    }
    /* a mask outside of it, drawn once and tested in every frame */
    for (unsigned i = 0; i < LEARN + 20; i++) {
        clear(GL_DEPTH_BUFFER_BIT, BOTH, 1, 0, 0xff);
        clear(GL_STENCIL_BUFFER_BIT, LEFT, 1, 3, 0xff);
        if (!i)
            draw_stencil(RIGHT, 9, GL_ALWAYS, GL_REPLACE);
        draw_stencil(BOTH, 9, GL_EQUAL, GL_KEEP);
        CHECK(!swap() && right());
    }
    never_again();
}
/* A framebuffer object with a depth buffer of its own, cleared whole in the middle of the frame. */
static void region_other_target(void)
{
    GLuint texture, depth, framebuffer;
    GL(GenTextures)(1, &texture);
    GL(BindTexture)(GL_TEXTURE_2D, texture);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GL(BindTexture)(GL_TEXTURE_2D, 0);
    GL(GenRenderbuffers)(1, &depth);
    GL(BindRenderbuffer)(GL_RENDERBUFFER, depth);
    GL(RenderbufferStorage)(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 32, 32);
    GL(GenFramebuffers)(1, &framebuffer);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    GL(FramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
    for (unsigned i = 1; i <= LEARN + 2; i++) {
        region_frame(LEFT, SCISSOR, LEFT);
        GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
        GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        quad(BOTH);
        GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
        limit = SCISSOR;
        draw(LEFT, 0.25, GL_LESS, true);
        limit = CORNERS;
        CHECK(swap() == (i >= LEARN) && right());
    }
    GL(DeleteFramebuffers)(1, &framebuffer);
    GL(DeleteRenderbuffers)(1, &depth);
    GL(DeleteTextures)(1, &texture);
}
/* A stencil clear through a mask keeps the other bits: a use. Mesa draws a quad for it, so the
 * driver's own is called here. */
static void region_masked_stencil(void)
{
    const struct pipe_scissor_state left = {.maxx = 16, .maxy = 32};
    for (unsigned i = 0; i < LEARN + 20; i++) {
        clear(GL_DEPTH_BUFFER_BIT, LEFT, 1, 0, 0xff);
        struct step *s = step(CLEAR_STENCIL, LEFT);
        s->stencil = (uint8_t)i, s->mask = 0x0f;
        context->base.clear(&context->base, PIPE_CLEAR_STENCIL, 0, s->mask, &left, NULL, 1,
                            s->stencil);
        CHECK(!swap() && poulsback_resource_depth_history(mine->depth)->needed);
    }
    never_again();
}
/* A use of the whole window, without a clear, before a draw that reaches nothing: its scissor is
 * empty, or lies beside its viewport. */
static void region_nothing_after_use(void)
{
    for (unsigned i = 0; i < LEARN + 20; i++) {
        draw(BOTH, 0.75 - i / 1024.0, GL_LESS, true); /* nearer in each frame */
        step(DRAW, 0);
        if (i & 1) {
            GL(Enable)(GL_SCISSOR_TEST);
            GL(Scissor)(8, 8, 0, 0);
        } else {
            viewport(LEFT);
            scissor(0x8888);
        }
        GL(DrawArrays)(GL_TRIANGLE_FAN, 0, 4);
        scissor(BOTH);
        viewport(BOTH);
        CHECK(!swap() && right());
        CHECK(poulsback_resource_depth_history(mine->depth)->needed);
    }
    never_again();
}
/* Learnt by a rectangle, then a frame whose draw goes past it: nothing is loaded, it finds the
 * farthest depth there, and that ends it. */
static void region_habit_broken(void)
{
    region_frame(BOTH, SCISSOR, BOTH);
    CHECK(!swap());
    for (unsigned i = 2; i <= LEARN + 5; i++) {
        region_frame(LEFT, SCISSOR, LEFT);
        CHECK(swap() == (i >= LEARN) && right());
    }
    region_frame(LEFT, SCISSOR, BOTH);
    CHECK(!swap() && !frame.loaded && !right());
    never_again();
}
/* Learnt, then a pause, a frame without depth and a test without a clear, twice over: the first
 * time may be wrong, the second is right. */
static void paused_then_uncleared(void)
{
    learn(0);
    for (unsigned i = 0; i < 2; i++) {
        now += 10 * PAUSE_NS;
        draw(BOTH, 0, 0, false);
        CHECK(!swap());
        draw(BOTH, 0.4375, GL_LESS, true);
        CHECK(!swap() && right() == (i == 1));
        clean_frame(0);
        CHECK(!swap() && right());
    }
    never_again();
}

/* Random frames against the rule itself, written once more on pixels: what each draw may reach has
 * to lie in the one rectangle that the frame has cleared before. Each frame begins as if learnt, so
 * a clean one leaves the store out whatever the one before it did, and has to be right. */
struct plane {
    uint32_t row[32];
};
static uint32_t span(int x0, int x1)
{
    return x1 <= x0 ? 0 : (uint32_t)((UINT64_C(1) << x1) - (UINT64_C(1) << x0));
}
static struct plane pixels(int x0, int y0, int x1, int y1)
{
    struct plane p = {0};
    for (int y = MAX2(y0, 0); y < MIN2(y1, 32); y++)
        p.row[y] = span(MAX2(x0, 0), MIN2(x1, 32));
    return p;
}
static bool all_of(const struct plane *in, const struct plane *out)
{
    for (unsigned y = 0; y < 32; y++)
        if (in->row[y] & ~out->row[y])
            return false;
    return true;
}
static bool rectangle(const struct plane *p)
{
    uint32_t row = 0;
    unsigned changes = 0;
    for (unsigned y = 0; y < 32; y++) {
        changes += p->row[y] != (y ? p->row[y - 1] : 0);
        if (p->row[y] && row && p->row[y] != row)
            return false;
        row |= p->row[y];
    }
    const uint32_t low = row & -row;
    return row && !(row & (row + low)) && changes <= 2;
}
static void join(struct plane *to, const struct plane *with)
{
    struct plane both;
    for (unsigned y = 0; y < 32; y++)
        both.row[y] = to->row[y] | with->row[y];
    if (rectangle(&both))
        *to = both;
}
static uint32_t dice(uint32_t n)
{
    static uint64_t state = 88172645463325252u;
    state ^= state << 13, state ^= state >> 7, state ^= state << 17;
    return (uint32_t)(state >> 20) % n;
}
static unsigned any_box(void)
{
    const unsigned x = dice(GRID), y = dice(GRID), w = 1 + dice(GRID - x), h = 1 + dice(GRID - y);
    unsigned cells = 0;
    for (unsigned k = 0; k < CELLS; k++)
        if (k % GRID - x < w && k / GRID - y < h)
            cells |= 1u << k;
    return dice(4) ? cells : BOTH;
}
static struct plane pixels_of(unsigned cells)
{
    const struct box b = box_of(cells);
    return pixels(8 * b.x, 8 * b.y, 8 * (b.x + b.width), 8 * (b.y + b.height));
}
static void random_frames(void)
{
    unsigned left_out = 0, clean = 0, ended = 0;
    struct poulsback_swap_depth *s = &context->swap_depth;
    learn(GL_STENCIL_BUFFER_BIT);
    for (unsigned i = 0; i < 40000; i++) {
        struct poulsback_depth_history *history = poulsback_resource_depth_history(mine->depth);
        struct plane cleared[2] = {0};
        bool needed = false, part = false; /* PART: the open job used depth or stencil */
        char program[512] = "";            /* told when the frame fails */
        const unsigned view = any_box();
        s->keep = history->needed = false;
        s->depth_frames = s->stencil_frames = LEARN;
        s->drawable = poulsback_resource_serial(mine->depth), s->last = now;
        for (unsigned n = 1 + dice(7); n; n--) {
            /* mostly the frame's own view, as a game has one */
            unsigned cells = dice(3) ? view : any_box();
            struct plane cover = pixels_of(cells);
            const unsigned what = dice(10);
            const size_t told = strlen(program);
            if (what < 4) {
                const GLbitfield buffers = what < 2    ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT
                                           : what == 2 ? GL_DEPTH_BUFFER_BIT
                                                       : GL_STENCIL_BUFFER_BIT;
                const uint8_t mask = dice(8) ? 0xff : 0x0f;
                const struct plane every = pixels_of(BOTH);
                part = true;
                snprintf(program + told, sizeof(program) - told, " clear %x in %04x mask %02x;",
                         buffers, cells, mask);
                clear(buffers | (dice(2) ? GL_COLOR_BUFFER_BIT : 0), cells, 1, (uint8_t)dice(3),
                      mask);
                /* Mesa draws a quad for stencil through a mask, and clears depth with it; what
                 * keeps it inside its cells are its corners */
                if ((buffers & GL_STENCIL_BUFFER_BIT) && mask != 0xff) {
                    needed |= !all_of(&every, &cleared[0]) || !all_of(&every, &cleared[1]);
                    continue;
                }
                if (buffers & GL_DEPTH_BUFFER_BIT)
                    join(&cleared[0], &cover);
                if (buffers & GL_STENCIL_BUFFER_BIT)
                    join(&cleared[1], &cover);
                continue;
            }
            if (what == 4) {
                snprintf(program + told, sizeof(program) - told, " flush;");
                GL(Flush)();
                part = false;
                continue;
            }
            part |= what != 6;
            limit = dice(8) ? SCISSOR + dice(2) : CORNERS;
            if (limit == CORNERS)
                cover = pixels_of(BOTH);
            if (!dice(6)) {
                const int x = (int)dice(3), y = (int)dice(3);
                limit = POINTS;
                cells = 0x33u << x << GRID * y;
                /* its viewport, wider by half its size and one pixel, cut to the window */
                cover = pixels(8 * x - 9, 8 * y - 9, 8 * x + 8 + 9, 8 * y + 16 + 9);
            }
            snprintf(program + told, sizeof(program) - told, " %s in %04x by %d;",
                     what == 5   ? "stencil"
                     : what == 6 ? "colour"
                                 : "depth",
                     cells, (int)limit);
            if (what == 5) {
                draw_stencil(cells, (uint8_t)dice(3), dice(2) ? GL_EQUAL : GL_ALWAYS,
                             dice(2) ? GL_REPLACE : GL_KEEP);
                needed |= !all_of(&cover, &cleared[0]) || !all_of(&cover, &cleared[1]);
            } else if (what == 6) {
                draw(cells, 0, 0, false);
            } else {
                draw(cells, dice(16) / 16.0, dice(3) ? GL_LESS : GL_GREATER, dice(3));
                needed |= !all_of(&cover, &cleared[0]);
            }
            limit = CORNERS;
        }
        const bool out = swap(), fine = right();
        const bool may = !needed && part && rectangle(&cleared[0]) && rectangle(&cleared[1]);
        if (history->needed != needed || s->keep != needed || out != may || !(needed || fine)) {
            fprintf(stderr, "frame %u:%s needs old depth: %d, by the rule %d; left out: %d, %d\n",
                    i, program, history->needed, needed, out, may);
            CHECK(!"a random frame follows the rule and is right");
        }
        clean += !needed, left_out += out, ended += needed && !fine;
    }
    /* every kind of frame came up often */
    CHECK(left_out > 2000 && clean > left_out && ended > 2000);
}
static void masked_stencil(void)
{
    for (unsigned i = 0; i < LEARN + 100; i++) {
        clear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, BOTH, 1, (uint8_t)i, 0x0f);
        draw(BOTH, 0.5, GL_LESS, true);
        CHECK(!swap() && right());
    }
    never_again();
}
static void masked_depth(void)
{
    for (unsigned i = 0; i < LEARN + 100; i++) {
        GL(DepthMask)(GL_FALSE);
        GL(Clear)(GL_DEPTH_BUFFER_BIT);
        GL(DepthMask)(GL_TRUE);
        draw(BOTH, 0.75 - i / 1024.0, GL_LESS, true);
        CHECK(!swap() && right());
    }
    never_again();
}
static void use_before_clear(void)
{
    for (unsigned i = 0; i < LEARN + 100; i++) {
        draw(BOTH, 0.4375, GL_LESS, false); /* against the last frame's */
        clean_frame(0);
        CHECK(!swap() && right());
    }
    never_again();
}
/* (d) Learnt, then the trick: its first frame may be wrong, no other. */
static void trick_after_learning(void)
{
    learn(0);
    z_trick_frame();
    CHECK(!swap());
    right();
    z_trick_right(20);
    never_again();
}
/* Learnt, then a frame that looks at old depth and is wrong for certain. */
static void wrong_once(void)
{
    learn(0);
    draw(BOTH, 0.4375, GL_LESS, true);
    CHECK(!swap() && !right());
    clean_frame(0);
    CHECK(!swap() && right());
    draw(BOTH, 0.4375, GL_LESS, true);
    CHECK(!swap() && right());
    never_again();
}
/* (e) Two contexts on one window: the second draws on top of what the first cleared. */
static void two_contexts(void)
{
    struct st_context *second = gl_context_current(screen_of, API_OPENGL_COMPAT, NULL);
    for (unsigned i = 0; i < LEARN + 100; i++) {
        make_current(own, mine, mine);
        clean_frame(0);
        make_current(second, mine, mine);
        draw(BOTH, 0.4375, GL_LESS, true);
        CHECK(!swap() && right());
    }
    CHECK(st_api_make_current(second, NULL, NULL));
    st_destroy_context(second);
    make_current(own, mine, mine);
    never_again();
}
/* The second context comes when the first has learnt: its first frame is wrong, and both store. */
static void second_context_later(void)
{
    unsigned left_out;
    learn(0);
    struct st_context *second = gl_context_current(screen_of, API_OPENGL_COMPAT, NULL);
    make_current(second, mine, mine);
    draw(BOTH, 0.4375, GL_LESS, true);
    CHECK(!swap() && !right());
    make_current(own, mine, mine);
    never_again();
    make_current(second, mine, mine);
    clean_frames(LEARN + 100, &left_out);
    CHECK(!left_out && right() && reads_right());
    CHECK(st_api_make_current(second, NULL, NULL));
    st_destroy_context(second);
    make_current(own, mine, mine);
}
/* (f) Depth, 100 frames of colour alone, and a test against that depth. */
static void colour_between(void)
{
    clean_frame(0);
    swap();
    for (unsigned i = 0; i < 100; i++) {
        GL(Clear)(GL_COLOR_BUFFER_BIT);
        draw(BOTH, 0, 0, false);
        CHECK(!swap());
    }
    draw(BOTH, 0.4375, GL_LESS, true);
    CHECK(!swap() && right());
    never_again();
}
/* (g) A second drawable, whose depth is read after its swap; and one that is only drawn. */
static void second_window(void)
{
    struct window *second = window_open(screen_of, visual_of);
    make_current(own, second, second);
    clean_frame(0);
    draw(LEFT, 0.0625, GL_LESS, true);
    swap();
    make_current(own, mine, second);
    clean_frame(0);
    others = second;
    CHECK(reads_right());
    others = NULL;
    CHECK(!swap() && right());
    make_current(own, mine, mine);
    never_again();
    window_close(second);
}
static void other_drawable_anew(void)
{
    struct window *second = window_open(screen_of, visual_of);
    learn(0);
    make_current(own, second, second);
    learn(0);
    make_current(own, mine, mine);
    learn(0);
    window_close(second);
}
/* (h) Learnt, then a flush in the middle of a frame that goes on with its depth, as glFlush and
 * glXCopySubBufferMESA make it, and an FBO in the middle. */
static void flush_in_a_frame(void)
{
    GLuint texture, framebuffer;
    GL(GenTextures)(1, &texture);
    GL(BindTexture)(GL_TEXTURE_2D, texture);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GL(BindTexture)(GL_TEXTURE_2D, 0);
    GL(GenFramebuffers)(1, &framebuffer);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
    learn(0);
    for (unsigned i = 0; i < 30; i++) {
        clean_frame(0);
        if (i % 3 == 0) {
            GL(Flush)();
        } else if (i % 3 == 1) {
            st_context_flush(current, ST_FLUSH_FRONT, NULL, NULL, NULL);
        } else {
            GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
            GL(Clear)(GL_COLOR_BUFFER_BIT);
            quad(BOTH);
            GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
        }
        draw(BOTH, 0.4375, GL_LESS, true);
        draw(BOTH, 0.3125, GL_LESS, true);
        CHECK(swap() && frame.loaded && right());
    }
    GL(DeleteFramebuffers)(1, &framebuffer);
    GL(DeleteTextures)(1, &texture);
}
/* (i) A new size after learning, which has a new depth buffer. */
static void resize(void)
{
    learn(0);
    window_buffers_drop(mine);
    mine->size = 48;
    make_current(own, mine, mine);
    z_trick_right(20);
    never_again();
}
static void resize_anew(void)
{
    learn(0);
    window_buffers_drop(mine);
    mine->size = 48;
    make_current(own, mine, mine);
    learn(0);
}
/* The case that is wrong by design, and stated: a program that stops after clean frames and reads
 * depth without drawing again gets the depth of the last frame that was stored, however often it
 * reads. After its next full redraw it reads right for good. */
static void reads_without_a_redraw(void)
{
    bool is_right;
    for (unsigned i = 1; i <= LEARN + 100; i++) {
        clear(GL_DEPTH_BUFFER_BIT, BOTH, 1, 0, 0xff);
        draw(BOTH, i / 1024.0, GL_LESS, true);
        CHECK(swap() == (i >= LEARN));
    }
    const uint32_t stored = word((LEARN - 1) / 1024.0);
    for (unsigned i = 0; i < CELLS; i++)
        CHECK(labs((long)read_depth(i, &is_right) - (long)stored) <= 0x100 && !is_right);
    clean_frame(0);
    CHECK(!swap() && reads_right() && reads_right() && right());
    never_again();
}
/* Stencil apart from depth: a mask drawn once and tested in every frame. */
static void stencil_mask(void)
{
    clean_frame(GL_STENCIL_BUFFER_BIT);
    draw_stencil(LEFT, 7, GL_ALWAYS, GL_REPLACE);
    CHECK(!swap());
    for (unsigned i = 0; i < LEARN + 100; i++) {
        clean_frame(0);
        draw_stencil(BOTH, 7, GL_EQUAL, GL_KEEP);
        CHECK(!swap() && right());
    }
    never_again();
}
/* A mask in stencil that nothing ever cleared. */
static void stencil_never_cleared(void)
{
    clean_frame(0);
    draw_stencil(LEFT, 7, GL_ALWAYS, GL_REPLACE);
    CHECK(!swap());
    for (unsigned i = 0; i < LEARN + 100; i++) {
        clean_frame(0);
        draw_stencil(BOTH, 7, GL_EQUAL, GL_KEEP);
        CHECK(!swap() && right());
    }
}
/* Stencil learnt, then a frame that tests the last one's: wrong, and the end of it. */
static void stencil_wrong_once(void)
{
    for (unsigned i = 1; i <= LEARN + 1; i++) {
        clean_frame(GL_STENCIL_BUFFER_BIT);
        draw_stencil(LEFT, 7, GL_ALWAYS, GL_REPLACE);
        CHECK(swap() == (i >= LEARN));
    }
    CHECK(right());
    clean_frame(0);
    draw_stencil(BOTH, 7, GL_EQUAL, GL_KEEP);
    CHECK(!swap() && !right());
    for (unsigned i = 0; i < LEARN + 100; i++) {
        clean_frame(GL_STENCIL_BUFFER_BIT);
        CHECK(!swap() && right());
    }
}
/* Both planes learnt, then a frame that clears depth alone and tests stencil, for the value that
 * every frame before it had cleared to: the test may meet any other, also in the next frame, until
 * the program writes stencil again. */
static void stencil_unknown(void)
{
    learn(GL_STENCIL_BUFFER_BIT);
    clean_frame(0);
    draw_stencil(BOTH, 0, GL_EQUAL, GL_KEEP);
    CHECK(!swap() && !right());
    clean_frame(0);
    draw_stencil(BOTH, 0, GL_EQUAL, GL_KEEP);
    CHECK(!swap() && !right());
    clean_frame(GL_STENCIL_BUFFER_BIT);
    draw_stencil(BOTH, 0, GL_EQUAL, GL_KEEP);
    CHECK(!swap() && right());
    clean_frame(0);
    draw_stencil(BOTH, 0, GL_EQUAL, GL_KEEP);
    CHECK(!swap() && right());
}
/* A mask first tested after many clean frames that leave stencil alone. */
static void stencil_mask_late(void)
{
    unsigned left_out;
    clean_frame(GL_STENCIL_BUFFER_BIT);
    draw_stencil(LEFT, 7, GL_ALWAYS, GL_REPLACE);
    CHECK(!swap());
    clean_frames(LEARN + 100, &left_out);
    CHECK(!left_out);
    clean_frame(0);
    draw_stencil(BOTH, 7, GL_EQUAL, GL_KEEP);
    CHECK(!swap() && right());
}
/* A mask that glDrawPixels brings in the first frame. */
static void stencil_pixels(void)
{
    static uint8_t mask[32 * 32];
    unsigned left_out;
    memset(mask, 7, sizeof(mask));
    clean_frame(0);
    GL(WindowPos2i)(0, 0);
    GL(DrawPixels)(32, 32, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, mask);
    CHECK(!swap());
    clean_frames(LEARN + 100, &left_out);
    CHECK(!left_out);
}
/* What reads or copies old depth, each once after learning: every later swap stores. */
static void copies(void)
{
    for (unsigned kind = 0; kind < 7; kind++) {
        GLuint texture, framebuffer;
        uint8_t stencil[4];
        struct st_context *st = gl_context_current(screen_of, API_OPENGL_COMPAT, NULL);
        make_current(st, mine, mine);
        window_buffers_drop(mine);
        make_current(st, mine, mine);
        learn(0);
        switch (kind) {
        case 0:
            GL(ReadPixels)(0, 0, 1, 1, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, stencil);
            break;
        case 1:
            GL(ReadPixels)(0, 0, 1, 1, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, stencil);
            break;
        case 2:
            GL(WindowPos2i)(0, 0);
            GL(CopyPixels)(0, 0, 32, 32, GL_DEPTH);
            break;
        case 3:
            GL(WindowPos2i)(0, 0);
            GL(CopyPixels)(0, 0, 32, 32, GL_STENCIL);
            break;
        case 4:
            GL(ReadPixels)(0, 0, 1, 1, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, stencil);
            break;
        case 5:
            GL(GenRenderbuffers)(1, &texture);
            GL(BindRenderbuffer)(GL_RENDERBUFFER, texture);
            GL(RenderbufferStorage)(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 32, 32);
            GL(GenFramebuffers)(1, &framebuffer);
            GL(BindFramebuffer)(GL_DRAW_FRAMEBUFFER, framebuffer);
            GL(FramebufferRenderbuffer)(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                                        GL_RENDERBUFFER, texture);
            GL(BlitFramebuffer)(0, 0, 32, 32, 0, 0, 32, 32, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
            GL(DeleteFramebuffers)(1, &framebuffer);
            GL(DeleteRenderbuffers)(1, &texture);
            break;
        default:
            GL(GenTextures)(1, &texture);
            GL(BindTexture)(GL_TEXTURE_2D, texture);
            GL(CopyTexImage2D)(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, 0, 0, 32, 32, 0);
            GL(BindTexture)(GL_TEXTURE_2D, 0);
            GL(DeleteTextures)(1, &texture);
            break;
        }
        CHECK(GL(GetError)() == GL_NO_ERROR);
        clean_frame(0);
        CHECK(!swap());
        right();
        never_again();
        CHECK(st_api_make_current(st, NULL, NULL));
        st_destroy_context(st);
    }
    make_current(own, mine, mine);
}
/* Reads of colour, and of another framebuffer's depth, are nobody's use of the window's. */
static void other_reads(void)
{
    GLuint texture[2], framebuffer;
    uint32_t pixel;
    learn(0);
    GL(ReadPixels)(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &pixel);
    GL(GenTextures)(2, texture);
    GL(GenFramebuffers)(1, &framebuffer);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
    for (unsigned i = 0; i < 2; i++) {
        GL(BindTexture)(GL_TEXTURE_2D, texture[i]);
        GL(TexImage2D)(GL_TEXTURE_2D, 0, i ? GL_DEPTH24_STENCIL8 : GL_RGBA8, 32, 32, 0,
                       i ? GL_DEPTH_STENCIL : GL_RGBA, i ? GL_UNSIGNED_INT_24_8 : GL_UNSIGNED_BYTE,
                       NULL);
        GL(FramebufferTexture2D)(GL_FRAMEBUFFER,
                                 i ? GL_DEPTH_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0,
                                 GL_TEXTURE_2D, texture[i], 0);
    }
    GL(BindTexture)(GL_TEXTURE_2D, 0);
    CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    GL(ReadPixels)(0, 0, 1, 1, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, &pixel);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
    GL(DeleteFramebuffers)(1, &framebuffer);
    GL(DeleteTextures)(2, texture);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    clean_frame(0);
    CHECK(swap() && right());
}
/* Depth that glDrawPixels brings after the clear is a draw's, nobody's use of old depth. */
static void depth_pixels(void)
{
    static GLfloat pixels[32 * 32];
    for (unsigned i = 1; i <= LEARN + 20; i++) {
        clean_frame(0);
        GL(WindowPos2i)(0, 0);
        GL(Enable)(GL_DEPTH_TEST);
        GL(DrawPixels)(32, 32, GL_DEPTH_COMPONENT, GL_FLOAT, pixels);
        GL(Disable)(GL_DEPTH_TEST);
        CHECK(swap() == (i >= LEARN));
    }
}
/* A learnt swap whose job the kernel refuses for want of memory: once, and it is submitted again as
 * it was; twice, and the frame is lost, which leaves the depth buffer as it was before. */
static void refused(void)
{
    learn(0);
    for (unsigned parts = 1; parts <= 2; parts++)
        for (unsigned times = 1; times <= 2; times++) {
            clean_frame(0);
            if (parts == 2) {
                GL(Flush)();
                draw(BOTH, 0.4375, GL_LESS, true);
            }
            captable_refuse_jobs(times);
            frame.lost = times == 2;
            CHECK(swap() == (times == 1) && right());
            CHECK(!poulsback_resource_zs_valid_mask(mine->depth) == (parts == 1 || times == 1));
            clean_frame(0);
            CHECK(swap() && right());
        }
    /* what the first part stored is there after the second is lost */
    clean_frame(0);
    GL(Flush)();
    draw(BOTH, 0, GL_LESS, true);
    captable_refuse_jobs(2);
    frame.lost = true;
    CHECK(!swap() && reads_right());
    never_again();
}
/* A frame in two jobs of a split, whose depth goes from one to the next in the engine's scratch:
 * the last one stores at a learnt swap. A program that drops from its first swap can
 * leave that store out, but the next frame must not load the old attachment. */
static void split(void)
{
    learn(0);
    for (unsigned i = 0; i < 3; i++) {
        struct poulsback_ws_depth *depth = NULL;
        struct poulsback_ws_target place;
        clean_frame(0);
        CHECK(!poulsback_resource_depth_acquire(mine->depth, context->render, &depth) && depth);
        CHECK(!poulsback_context_target_place(context, &place));
        CHECK(!poulsback_ws_render_split_ready(context->render, depth, &place, true));
        CHECK(!poulsback_ws_depth_unref(depth));
        CHECK(!poulsback_context_split_frame(context) && split_open);
        draw(BOTH, 0.4375, GL_LESS, true);
        draw(BOTH, 0.3125, GL_LESS, true);
        const bool drop = first == 1;
        CHECK(swap() == drop && !split_open && frame.jobs == 1 && right());
        const unsigned valid = poulsback_resource_zs_valid_mask(mine->depth);
        CHECK(drop ? !valid : (valid & POULSBACK_ZS_VALID_DEPTH));
        clean_frame(0);
        CHECK(swap() && right());
    }
}
/* Draws to both buffers that write depth: the second one draws against a copy of the window's
 * depth, and the copy ends it. */
static void front_and_back(void)
{
    learn(0);
    GL(DrawBuffer)(GL_FRONT_AND_BACK);
    clean_frame(0);
    CHECK(!swap() && right());
    clean_frame(0);
    draw(BOTH, 0.4375, GL_LESS, true);
    CHECK(!swap() && right());
    GL(DrawBuffer)(GL_BACK);
    never_again();
}
/* A swap while the program draws depth alone stores and starts the count anew, and the next frame
 * may test against that depth. */
static void no_colour_buffer(void)
{
    learn(0);
    clean_frame(0);
    GL(DrawBuffer)(GL_NONE);
    draw(BOTH, 0.3125, GL_LESS, true);
    CHECK(!swap() && right());
    GL(DrawBuffer)(GL_BACK);
    learn(0);
    GL(DrawBuffer)(GL_NONE);
    clear(GL_DEPTH_BUFFER_BIT, BOTH, 1, 0, 0xff);
    draw(BOTH, 0.5, GL_LESS, true);
    CHECK(!swap());
    GL(DrawBuffer)(GL_BACK);
    draw(BOTH, 0.4375, GL_LESS, true);
    draw(BOTH, 0.4687, GL_LESS, true);
    CHECK(!swap() && right());
    never_again();
}
/* A swap while the program's own framebuffer is bound: the window's frame ended with the change and
 * stored, before learning and after it. */
static void framebuffer_left_bound(void)
{
    GLuint texture, framebuffer;
    GL(GenTextures)(1, &texture);
    GL(BindTexture)(GL_TEXTURE_2D, texture);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GL(BindTexture)(GL_TEXTURE_2D, 0);
    GL(GenFramebuffers)(1, &framebuffer);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    for (unsigned i = 0; i < 2 * LEARN; i++) {
        GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
        if (i == LEARN)
            learn(0);
        clean_frame(0);
        GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
        GL(Clear)(GL_COLOR_BUFFER_BIT);
        quad(BOTH);
        CHECK(!swap() && right());
        CHECK(poulsback_resource_zs_valid_mask(mine->depth) & POULSBACK_ZS_VALID_DEPTH);
    }
    GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
    draw(BOTH, 0.3, GL_LESS, true);
    CHECK(!swap() && right());
    GL(DeleteFramebuffers)(1, &framebuffer);
    GL(DeleteTextures)(1, &texture);
    never_again();
}
static void switched_off(void)
{
    never_again();
}

/* A program that never needs old depth. */
static void picture(unsigned cells, bool write)
{
    limit = SCISSOR;
    draw(cells, 0, GL_LEQUAL, write);
    limit = CORNERS;
}
/* A Quake III engine: pictures at depth 0, loading screens of nothing else, views that clear their
 * own rectangle, one of them inside another, and shadows by stencil. */
static void engine_frames(void)
{
    for (unsigned i = 0; i < 400; i++) {
        const unsigned view = i & 1 ? 0x7770 : BOTH;
        const GLbitfield stencil = i & 2 ? GL_STENCIL_BUFFER_BIT : 0;
        if (i % 7 < 3) {
            picture(BOTH, i & 1);
            picture(LEFT, false);
        } else {
            clear(GL_DEPTH_BUFFER_BIT | stencil, view, 1, 0, 0xff);
            limit = SCISSOR;
            draw(view, 0.5, GL_LEQUAL, true);
            draw(view & 0x0ff0, 0.25, GL_LEQUAL, true);
            draw(view, 0.25, GL_EQUAL, false);
            if (stencil) {
                draw_stencil(view & LEFT, 1, GL_ALWAYS, GL_REPLACE);
                draw_stencil(view, 1, GL_EQUAL, GL_KEEP);
            }
            picture(BOTH, false);
            clear(GL_DEPTH_BUFFER_BIT, 0x0033, 1, 0, 0xff);
            limit = SCISSOR;
            draw(0x0033, 0.75, GL_LEQUAL, true);
            picture(BOTH, true);
        }
        CHECK(swap() && right() && (!i || !frame.loaded));
    }
    /* a window that does not cover the screen keeps its depth */
    clean_frame(0);
    CHECK(!swap_as(ST_FLUSH_END_OF_FRAME));
    draw(BOTH, 0.3125, GL_LESS, true);
    CHECK(swap() && frame.loaded && right());
}
/* The word is taken: a test that does need old depth is wrong each time, and ends nothing. A read
 * after a swap does. */
static void taken_at_its_word(void)
{
    learn(0);
    for (unsigned i = 0; i < 3; i++) {
        draw(BOTH, 0.75, GL_LESS, true);
        CHECK(swap() && !right());
    }
    CHECK(!reads_right());
    never_again();
}
/* A copy into the window's depth ends it, too, before the first test. */
static void drawn_into(void)
{
    static uint8_t mask[32 * 32];
    clean_frame(0);
    CHECK(swap());
    GL(WindowPos2i)(0, 0);
    GL(DrawPixels)(32, 32, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, mask);
    CHECK(!swap());
    never_again();
}
/* What the first swap of a clean frame does, for named(). */
static bool left_out_first;
static void first_swap(void)
{
    clean_frame(0);
    left_out_first = swap();
    CHECK(right());
}

static void run(struct pipe_screen *screen, enum pipe_format depth, const char *name,
                void (*body)(void))
{
    struct pipe_frontend_screen frontend = {.screen = screen};
    const struct st_visual visual = {.buffer_mask = ST_ATTACHMENT_BACK_LEFT_MASK |
                                                    ST_ATTACHMENT_DEPTH_STENCIL_MASK,
                                     .color_format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                     .depth_stencil_format = depth};
    title = name;
    screen_of = &frontend, visual_of = &visual;
    mine = window_open(&frontend, &visual);
    own = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    make_current(own, mine, mine);
    frame.wrong = false;
    body();
    CHECK(GL(GetError)() == GL_NO_ERROR && !context->error);
    CHECK(st_api_make_current(own, NULL, NULL));
    drawn = NULL, context = NULL;
    st_destroy_context(own);
    window_close(mine);
}
#define RUN(screen, format, body) run(screen, PIPE_FORMAT_##format, #body " " #format, body)

/* The options as a loader hands them over: the driver's, with KEEP and DROP from the environment,
 * which driconf puts ahead of its files. */
static void option(const char *name, const char *value)
{
    CHECK(!(value ? setenv(name, value, 1) : unsetenv(name)));
}
static struct pipe_screen *screen_with(driOptionCache *info, driOptionCache *cache,
                                       const char *keep, const char *drop)
{
    static const driOptionDescription options[] = {
#include "driinfo_poulsback.h"
    };
    option("poulsback_keep_swapped_depth", keep);
    option("poulsback_drop_swapped_depth", drop);
    *cache = (driOptionCache){0};
    driParseOptionInfo(info, options, ARRAY_SIZE(options));
    const struct pipe_screen_config config = {.options = cache, .options_info = info};
    return poulsback_drm_screen_create(captable_device(), &config);
}
/* CASES on a screen with KEEP and DROP. */
static void with_options(const char *keep, const char *drop, void (*cases)(struct pipe_screen *))
{
    driOptionCache info, cache;
    struct pipe_screen *screen = screen_with(&info, &cache, keep, drop);
    CHECK(screen);
    cases(screen);
    screen->destroy(screen);
    driDestroyOptionCache(&cache);
    driDestroyOptionInfo(&info);
}
static void learning(struct pipe_screen *screen)
{
    RUN(screen, Z24_UNORM_S8_UINT, learns);
}
static void keeping(struct pipe_screen *screen)
{
    RUN(screen, Z24_UNORM_S8_UINT, switched_off);
}
static void dropping(struct pipe_screen *screen)
{
    first = 1;
    RUN(screen, Z24_UNORM_S8_UINT, engine_frames);
    RUN(screen, Z16_UNORM, learns);
    RUN(screen, Z24_UNORM_S8_UINT, taken_at_its_word);
    RUN(screen, Z24_UNORM_S8_UINT, drawn_into);
    RUN(screen, Z24_UNORM_S8_UINT, egl_as_before);
    RUN(screen, Z24_UNORM_S8_UINT, copies);
    RUN(screen, Z24_UNORM_S8_UINT, other_reads);
    RUN(screen, Z24_UNORM_S8_UINT, flush_in_a_frame);
    RUN(screen, Z24_UNORM_S8_UINT, other_drawable_anew);
    RUN(screen, Z24_UNORM_S8_UINT, refused);
    RUN(screen, Z24_UNORM_S8_UINT, split);
    RUN(screen, Z24_UNORM_S8_UINT, front_and_back);
    first = LEARN;
}
static void once(struct pipe_screen *screen)
{
    RUN(screen, Z24_UNORM_S8_UINT, first_swap);
}

/* Whether the first swap leaves depth out in a process started as ARGV0. */
enum { STORES = 10, LEAVES_OUT };
static int named(const char *argv0)
{
    int status;
    title = argv0;
    fflush(NULL);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        execl("/proc/self/exe", argv0, "first swap", (char *)NULL);
        _exit(1);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
    return WEXITSTATUS(status);
}
static void programs(void)
{
    static const char *const engines[] = {
        "/usr/lib/ioquake3/ioquake3", "./ioquake3.x86", "ioquake3.x86_64",
        "./ioquake3_opengl2.x86",     "openarena",      "./openarena.i386"};
    static const char *const others[] = {"/usr/bin/glxgears", "/usr/lib/openarena/other",
                                         "ioquake3-tool", "openarena-demo", "open"};
    option("poulsback_keep_swapped_depth", NULL);
    for (unsigned i = 0; i < ARRAY_SIZE(engines); i++)
        CHECK(named(engines[i]) == LEAVES_OUT);
    for (unsigned i = 0; i < ARRAY_SIZE(others); i++)
        CHECK(named(others[i]) == STORES);
    option("poulsback_keep_swapped_depth", "true");
    CHECK(named("ioquake3") == STORES);
}

/* A .drirc with the option for this program, in a home directory of its own. */
static char home[] = "poulsback-swap-depth-XXXXXX", drirc[sizeof(home) + sizeof("/.drirc")];
static void home_removed(void)
{
    unlink(drirc);
    rmdir(home);
}
static void home_with_option(void)
{
    CHECK(mkdtemp(home) && !setenv("HOME", home, 1));
    snprintf(drirc, sizeof(drirc), "%s/.drirc", home);
    CHECK(!atexit(home_removed));
    FILE *f = fopen(drirc, "w");
    CHECK(f && fputs("<driconf><device driver=\"poulsback\"><application name=\"Test\" "
                     "executable=\"poulsback-swap-depth\"><option "
                     "name=\"poulsback_keep_swapped_depth\" value=\"true\"/>"
                     "</application></device></driconf>\n",
                     f) >= 0);
    CHECK(!fclose(f));
}

int main(int argc, char **argv)
{
    (void)argv;
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    unsetenv("MESA_PROCESS_NAME");
    unsetenv("MESA_DRICONF_EXECUTABLE_OVERRIDE");
    if (argc > 1) {
        with_options(getenv("poulsback_keep_swapped_depth"), NULL, once);
        return left_out_first ? LEAVES_OUT : STORES;
    }
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    RUN(screen, Z24_UNORM_S8_UINT, learns);
    RUN(screen, Z24X8_UNORM, learns);
    RUN(screen, Z16_UNORM, learns);
    RUN(screen, Z24_UNORM_S8_UINT, learns_with_stencil);
    RUN(screen, Z24_UNORM_S8_UINT, learns_other_clears);
    RUN(screen, Z24_UNORM_S8_UINT, only_whole_screen);
    RUN(screen, Z24_UNORM_S8_UINT, whole_screen_anew);
    RUN(screen, Z24_UNORM_S8_UINT, egl_as_before);
    RUN(screen, Z24_UNORM_S8_UINT, pause_anew);
    RUN(screen, Z24_UNORM_S8_UINT, menu);
    RUN(screen, Z24_UNORM_S8_UINT, menu_counts_nothing);
    RUN(screen, Z24_UNORM_S8_UINT, z_trick);
    RUN(screen, Z24_UNORM_S8_UINT, read_after_swap);
    RUN(screen, Z24_UNORM_S8_UINT, partial);
    RUN(screen, Z24_UNORM_S8_UINT, partial_by_corners);
    RUN(screen, Z24_UNORM_S8_UINT, by_region);
    RUN(screen, Z24_UNORM_S8_UINT, region_across);
    RUN(screen, Z24_UNORM_S8_UINT, region_outside);
    RUN(screen, Z24_UNORM_S8_UINT, region_scissor_ends);
    RUN(screen, Z24_UNORM_S8_UINT, region_points_past);
    RUN(screen, Z24_UNORM_S8_UINT, region_points_inside);
    RUN(screen, Z24_UNORM_S8_UINT, regions_joined);
    RUN(screen, Z24_UNORM_S8_UINT, region_panes);
    RUN(screen, Z24_UNORM_S8_UINT, region_stencil);
    RUN(screen, Z24_UNORM_S8_UINT, region_masked_stencil);
    RUN(screen, Z24_UNORM_S8_UINT, region_nothing_after_use);
    RUN(screen, Z24_UNORM_S8_UINT, region_other_target);
    RUN(screen, Z24_UNORM_S8_UINT, region_habit_broken);
    RUN(screen, Z24_UNORM_S8_UINT, paused_then_uncleared);
    RUN(screen, Z24_UNORM_S8_UINT, random_frames);
    RUN(screen, Z24_UNORM_S8_UINT, masked_stencil);
    RUN(screen, Z24_UNORM_S8_UINT, masked_depth);
    RUN(screen, Z24_UNORM_S8_UINT, use_before_clear);
    RUN(screen, Z24_UNORM_S8_UINT, trick_after_learning);
    RUN(screen, Z24_UNORM_S8_UINT, wrong_once);
    RUN(screen, Z24_UNORM_S8_UINT, two_contexts);
    RUN(screen, Z24_UNORM_S8_UINT, second_context_later);
    RUN(screen, Z24_UNORM_S8_UINT, colour_between);
    RUN(screen, Z24_UNORM_S8_UINT, second_window);
    RUN(screen, Z24_UNORM_S8_UINT, other_drawable_anew);
    RUN(screen, Z24_UNORM_S8_UINT, flush_in_a_frame);
    RUN(screen, Z24_UNORM_S8_UINT, resize);
    RUN(screen, Z24_UNORM_S8_UINT, resize_anew);
    RUN(screen, Z24_UNORM_S8_UINT, reads_without_a_redraw);
    RUN(screen, Z16_UNORM, reads_without_a_redraw);
    RUN(screen, Z24_UNORM_S8_UINT, stencil_mask);
    RUN(screen, Z24_UNORM_S8_UINT, stencil_never_cleared);
    RUN(screen, Z24_UNORM_S8_UINT, stencil_wrong_once);
    RUN(screen, Z24_UNORM_S8_UINT, stencil_unknown);
    RUN(screen, Z24_UNORM_S8_UINT, stencil_mask_late);
    RUN(screen, Z24_UNORM_S8_UINT, stencil_pixels);
    RUN(screen, Z24_UNORM_S8_UINT, copies);
    RUN(screen, Z24_UNORM_S8_UINT, other_reads);
    RUN(screen, Z24_UNORM_S8_UINT, depth_pixels);
    RUN(screen, Z24_UNORM_S8_UINT, refused);
    RUN(screen, Z24_UNORM_S8_UINT, split);
    RUN(screen, Z24_UNORM_S8_UINT, front_and_back);
    RUN(screen, Z24_UNORM_S8_UINT, no_colour_buffer);
    RUN(screen, Z24_UNORM_S8_UINT, framebuffer_left_bound);
    screen->destroy(screen);

    with_options(NULL, NULL, learning);
    with_options("false", "false", learning);
    with_options("true", NULL, keeping);
    with_options(NULL, "true", dropping);
    with_options("true", "true", keeping);
    programs();
    home_with_option();
    with_options(NULL, NULL, keeping);
    with_options(NULL, "true", keeping);
    title = "the end";
    CHECK(!captable_held());
    puts("poulsback-swap-depth: ok");
    return 0;
}
