// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The window depth that a GLX swap over the whole screen leaves out of memory
 * (docs/internals/mesa/frames.md#glx-swaps-over-the-whole-screen), through a real GL context of the
 * locked Mesa on the product's screen, over the capability table's kernel (test_captable_kernel.c),
 * which runs no job.
 *
 * A model stands in for the jobs. Each program here covers the window's left half, its right half
 * or both, so two depth and stencil values are the whole buffer. What it clears and draws is
 * replayed twice: with the loads and stores that the driver asked for in each job, into the depth
 * buffer's own memory, where GL's reads find it, and as GL defines it, on a buffer that keeps
 * everything. A job that loads nothing starts at the farthest depth and with stencil that nobody
 * knows (docs/hardware/3d.md). A frame is right when the same draws pass their tests in both and no
 * test that GL defines met unknown stencil, and a read when it returns GL's value. The clock is the
 * test's, too.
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

enum { LEARN = 300, FAR = 0xffffff, LEFT = 1, BOTH = 3, NOBODY_KNOWS = 0x5a };
static const int64_t FRAME_NS = 16000000, PAUSE_NS = 250000000;

/* one half's depth and stencil */
struct half {
    uint32_t depth;
    uint8_t stencil;
    bool unknown; /* the stencil: nothing wrote all of it */
};
struct window {
    struct pipe_frontend_drawable base;
    unsigned size, back;
    struct pipe_resource *colour[2], *depth; /* the other colour is the front */
    struct half gl[2];                       /* what GL's buffer holds */
    bool known; /* GL defines it: nothing does before its first whole write */
};
static struct window *drawn, *others;
static struct poulsback_context *context;
static struct st_context *current;

/* what the program did since the last job, noted ahead of the GL call: a draw to two buffers ends
 * jobs inside it */
struct step {
    enum { CLEAR_DEPTH, CLEAR_STENCIL, DRAW } kind;
    unsigned halves;
    uint32_t depth;
    GLenum func; /* a draw's depth test, or 0 */
    bool write;  /* its depth write */
    uint8_t stencil, mask;
    GLenum test, op; /* its stencil test and what a pass does, or 0 */
};
static struct step steps[64];
static unsigned step_count;
static struct {
    unsigned jobs;
    bool loaded, left_out; /* the last job's */
    bool wrong;            /* a draw passed its tests where GL's would not, or the reverse */
    bool lost;             /* the swap to come may drop its frame */
} frame;
static struct half scratch[2]; /* the engine's, between the jobs of a split */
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
    case GL_GREATER:
        return value > with;
    case GL_EQUAL:
        return value == with;
    default:
        return true;
    }
}
/* STEPS on H; each draw's passes in PASSED, a bit per half, and its tests of unknown stencil in
 * UNKNOWN. */
static void replay(struct half h[2], uint8_t passed[ARRAY_SIZE(steps)],
                   uint8_t unknown[ARRAY_SIZE(steps)])
{
    for (unsigned i = 0; i < step_count; i++) {
        const struct step *s = &steps[i];
        passed[i] = unknown[i] = 0;
        for (unsigned k = 0; k < 2; k++) {
            if (!(s->halves & (1u << k)))
                continue;
            if (s->kind == CLEAR_DEPTH) {
                h[k].depth = s->depth;
            } else if (s->kind == CLEAR_STENCIL) {
                h[k].stencil = (uint8_t)((h[k].stencil & ~s->mask) | (s->stencil & s->mask));
                h[k].unknown &= s->mask != 0xff;
                continue;
            }
            if (s->kind == DRAW && s->test == GL_EQUAL && h[k].unknown)
                unknown[i] |= 1u << k;
            if (s->kind == DRAW && passes(s->test, s->stencil, h[k].stencil) &&
                passes(s->func, s->depth, h[k].depth)) {
                passed[i] |= 1u << k;
                if (s->func && s->write)
                    h[k].depth = s->depth;
                if (s->op == GL_REPLACE)
                    h[k].stencil = s->stencil, h[k].unknown = false;
            }
        }
    }
}
/* The window's words in memory: read or written. */
static void memory(struct poulsback_ws_render *r, struct poulsback_ws_depth *depth, bool write,
                   struct half h[2])
{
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
            struct half *at = &h[x >= drawn->size / 2];
            if (write)
                row[x] = at->depth | (uint32_t)at->stencil << 24;
            else
                *at = (struct half){row[x] & FAR, (uint8_t)(row[x] >> 24), false};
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
    struct half tile[2] = {{FAR, NOBODY_KNOWS, true}, {FAR, NOBODY_KNOWS, true}};
    if (ours && split_open)
        memcpy(tile, scratch, sizeof(tile));
    else if (ours && !place->no_depth_load)
        memory(r, depth, false, tile);
    const int e = __real_poulsback_ws_render_submit_engine(r, target, place, depth, split, fence,
                                                           id, publication, rejected);
    if (e)
        return e; /* the driver submits the job again, or drops it */
    if (!ours)
        return e;
    uint8_t passed[ARRAY_SIZE(steps)], right[ARRAY_SIZE(steps)], met[ARRAY_SIZE(steps)],
        undefined[ARRAY_SIZE(steps)];
    if (!drawn->known)
        memcpy(drawn->gl, tile, sizeof(tile));
    drawn->known = true;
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
        memory(r, depth, true, tile);
    split_open = split;
    step_count = 0;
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
/* ST becomes current with W to draw into and READ to read from. */
static void make_current(struct st_context *st, struct window *w, struct window *read)
{
    CHECK(st_api_make_current(st, &w->base, &read->base));
    CHECK(!step_count);
    current = st;
    context = (struct poulsback_context *)st->pipe;
    drawn = w;
    static const float quad[8][2] = {{-1, -1}, {0, -1}, {0, 1}, {-1, 1},
                                     {0, -1},  {1, -1}, {1, 1}, {0, 1}};
    GL(Viewport)(0, 0, (GLsizei)w->size, (GLsizei)w->size);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(2, GL_FLOAT, 0, quad);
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
static struct step *step(unsigned kind, unsigned halves)
{
    CHECK(step_count < ARRAY_SIZE(steps));
    steps[step_count] = (struct step){.kind = kind, .halves = halves};
    return &steps[step_count++];
}
static void scissor(unsigned halves)
{
    if (halves == BOTH) {
        GL(Disable)(GL_SCISSOR_TEST);
        return;
    }
    GL(Enable)(GL_SCISSOR_TEST);
    GL(Scissor)(halves == LEFT ? 0 : (GLint)drawn->size / 2, 0, (GLsizei)drawn->size / 2,
                (GLsizei)drawn->size);
}
/* glClear of BUFFERS in HALVES, stencil through MASK. */
static void clear(GLbitfield buffers, unsigned halves, double depth, uint8_t stencil, uint8_t mask)
{
    if (buffers & GL_DEPTH_BUFFER_BIT)
        step(CLEAR_DEPTH, halves)->depth = word(depth);
    if (buffers & GL_STENCIL_BUFFER_BIT) {
        struct step *s = step(CLEAR_STENCIL, halves);
        s->stencil = stencil, s->mask = mask;
    }
    scissor(halves);
    GL(ClearDepth)(depth);
    GL(ClearStencil)(stencil);
    GL(StencilMask)(mask);
    GL(Clear)(buffers);
    GL(StencilMask)(0xff);
    scissor(BOTH);
}
static void quad(unsigned halves)
{
    if (halves & 1)
        GL(DrawArrays)(GL_TRIANGLE_FAN, 0, 4);
    if (halves & 2)
        GL(DrawArrays)(GL_TRIANGLE_FAN, 4, 4);
}
/* Draws HALVES at DEPTH with the depth test FUNC (0: none). */
static void draw(unsigned halves, double depth, GLenum func, bool write)
{
    struct step *s = step(DRAW, halves);
    s->depth = word(depth), s->func = func, s->write = write;
    if (func) {
        GL(Enable)(GL_DEPTH_TEST);
        GL(DepthFunc)(func);
    }
    GL(DepthMask)(write);
    GL(DepthRange)(depth, depth);
    quad(halves);
    GL(DepthMask)(GL_TRUE);
    GL(Disable)(GL_DEPTH_TEST);
}
/* Draws HALVES where the stencil is STENCIL (TEST GL_EQUAL), or writes it there (OP GL_REPLACE). */
static void draw_stencil(unsigned halves, uint8_t stencil, GLenum test, GLenum op)
{
    struct step *s = step(DRAW, halves);
    s->stencil = stencil, s->test = test, s->op = op;
    GL(Enable)(GL_STENCIL_TEST);
    GL(StencilFunc)(test, stencil, 0xff);
    GL(StencilOp)(GL_KEEP, GL_KEEP, op);
    quad(halves);
    GL(Disable)(GL_STENCIL_TEST);
}
/* What glReadPixels returns of a half's depth; *RIGHT: it is GL's. */
static uint32_t read_depth(unsigned half, bool *is_right)
{
    GLfloat value;
    const struct window *w = others ? others : drawn;
    GL(ReadPixels)((GLint)(half * w->size / 2 + 3), 5, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &value);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    const uint32_t got = word((double)value);
    /* Z16 keeps 16 bits of it */
    *is_right = labs((long)got - (long)w->gl[half].depth) <= 0x100;
    return got;
}
static bool reads_right(void)
{
    bool left, other;
    read_depth(0, &left);
    read_depth(1, &other);
    return left && other;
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
/* Clean frames until the driver leaves the store out, which takes LEARN of them; from then on a
 * frame has nothing to load. */
static void learn(GLbitfield buffers)
{
    for (unsigned i = 1; i <= LEARN + 20; i++) {
        clean_frame(buffers);
        CHECK(swap() == (i >= LEARN));
        CHECK(frame.jobs == 1 && (i <= LEARN || !frame.loaded));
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
/* (c) Clears that leave something: a half, a masked stencil, a masked depth; and a use before the
 * clear. */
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
static void partial_as_doom(void)
{
    /* everything that uses depth stays inside the cleared half, which the driver does not know */
    for (unsigned i = 0; i < LEARN + 100; i++) {
        clear(GL_DEPTH_BUFFER_BIT, LEFT, 1, 0, 0xff);
        draw(LEFT, 0.5, GL_LESS, true);
        CHECK(!swap() && right());
    }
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
    for (unsigned i = 0; i < 2; i++)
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
 * the last one stores, also at a learnt swap. */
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
        CHECK(!swap() && !split_open && frame.jobs == 1 && right());
        CHECK(poulsback_resource_zs_valid_mask(mine->depth) & POULSBACK_ZS_VALID_DEPTH);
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

/* The switch as a loader hands it over: the driver's options, and VALUE from the environment, which
 * driconf puts ahead of its files. */
static struct pipe_screen *screen_with(driOptionCache *info, driOptionCache *cache,
                                       const char *value)
{
    static const driOptionDescription options[] = {
#include "driinfo_poulsback.h"
    };
    if (value)
        setenv("poulsback_keep_swapped_depth", value, 1);
    else
        unsetenv("poulsback_keep_swapped_depth");
    *cache = (driOptionCache){0};
    driParseOptionInfo(info, options, ARRAY_SIZE(options));
    const struct pipe_screen_config config = {.options = cache, .options_info = info};
    return poulsback_drm_screen_create(captable_device(), &config);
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

int main(void)
{
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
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
    RUN(screen, Z24_UNORM_S8_UINT, partial_as_doom);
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

    /* on and off by the environment, the default, and on by the file */
    static const char *const values[] = {"true", "false", NULL, NULL};
    for (unsigned i = 0; i < ARRAY_SIZE(values); i++) {
        driOptionCache info, cache;
        if (i == 3)
            home_with_option();
        CHECK((screen = screen_with(&info, &cache, values[i])));
        if (i == 0 || i == 3)
            RUN(screen, Z24_UNORM_S8_UINT, switched_off);
        else
            RUN(screen, Z24_UNORM_S8_UINT, learns);
        screen->destroy(screen);
        driDestroyOptionCache(&cache);
        driDestroyOptionInfo(&info);
    }
    title = "the end";
    CHECK(!captable_held());
    puts("poulsback-swap-depth: ok");
    return 0;
}
