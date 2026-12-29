// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Which GLX swaps leave the window's depth and stencil out of memory: those of a window over the
 * whole screen whose program was seen to clear them before every use
 * (docs/internals/mesa/frames.md#glx-swaps-over-the-whole-screen). */
#include "poulsback_context_private.h"
#include "util/os_time.h"

/* Clean frames in a row before a swap leaves the store out, and the pause between two swaps that
 * starts them anew. */
#define SWAP_DEPTH_FRAMES 300u
#define SWAP_DEPTH_PAUSE_NS INT64_C(250000000)

/* A context's frame from swap to swap has a number of its own, so that a depth buffer tells another
 * context's clear, and one of an earlier frame, from this frame's. */
static uint32_t next_frame(void)
{
    static uint32_t frames;
    return p_atomic_inc_return(&frames);
}
void poulsback_context_swap_depth_init(struct poulsback_context *c)
{
    c->swap_depth.frame = next_frame();
}
void poulsback_context_keep_swapped_depth(struct pipe_context *p)
{
    ((struct poulsback_context *)p)->swap_depth.keep = true;
}
static uint8_t cleared(const struct poulsback_context *c,
                       const struct poulsback_depth_history *history)
{
    return history->frame == c->swap_depth.frame ? history->cleared : 0u;
}
/* Before a clear and at a part's end: a use of a plane that this frame has not cleared needs what
 * an earlier frame left in it. A part tells depth from stencil only by the stencil tests, so a
 * stencil test or clear ahead of the depth clear counts as a use of depth, too. */
void poulsback_context_swap_depth_used(struct poulsback_context *c)
{
    struct poulsback_frame_use use;
    if (!c->frame || !c->scene_depth_target)
        return;
    poulsback_ws_render_frame_use(c->render, &use);
    struct poulsback_depth_history *history =
        poulsback_resource_depth_history(c->scene_depth_target);
    const bool stencil = c->swap_depth.stencil_used;
    c->swap_depth.stencil_used = false;
    const uint8_t used =
        (use.zs ? POULSBACK_ZS_VALID_DEPTH : 0u) | (stencil ? POULSBACK_ZS_VALID_STENCIL : 0u);
    history->stencil |= stencil;
    history->needed |= (used & ~cleared(c, history)) != 0;
}
/* After a clear. FULL: it covers the drawable; else it is a use of depth (the part's own record says
 * so) and of stencil. */
void poulsback_context_swap_depth_cleared(struct poulsback_context *c, bool full, unsigned buffers,
                                          uint8_t stencil_mask)
{
    const bool stencil = (buffers & PIPE_CLEAR_STENCIL) && poulsback_context_stencil_target(c);
    const uint8_t planes =
        (full && (buffers & PIPE_CLEAR_DEPTH) ? POULSBACK_ZS_VALID_DEPTH : 0u) |
        (full && stencil && stencil_mask == 0xff ? POULSBACK_ZS_VALID_STENCIL : 0u);
    if (stencil && !(planes & POULSBACK_ZS_VALID_STENCIL))
        c->swap_depth.stencil_used = true;
    if (!c->scene_depth_target || !planes)
        return;
    struct poulsback_depth_history *history =
        poulsback_resource_depth_history(c->scene_depth_target);
    history->cleared = cleared(c, history) | planes;
    history->frame = c->swap_depth.frame;
    history->stencil |= (planes & POULSBACK_ZS_VALID_STENCIL) != 0;
}
/* A map or blit of R, from or into it: a use of old depth when a swap has shown R's window. It
 * may have written stencil. */
void poulsback_context_swap_depth_accessed(struct poulsback_context *c, struct pipe_resource *r)
{
    struct poulsback_depth_history *history = r ? poulsback_resource_depth_history(r) : NULL;
    if (!history)
        return;
    history->stencil = true;
    if (history->window)
        history->needed = c->swap_depth.keep = true;
}
/* Counts the frame that a swap ends. WINDOW: its depth buffer is a window's own
 * (ephemeral_window_zs). Returns whether nobody is expected to need its depth and stencil. */
bool poulsback_context_swap_depth_unneeded(struct poulsback_context *c, bool window)
{
    struct poulsback_swap_depth *s = &c->swap_depth;
    if (!window || !s->covers || s->keep || c->wide.active) {
        s->drawable = 0;
        return false;
    }
    const struct poulsback_depth_history *history =
        poulsback_resource_depth_history(c->scene_depth_target);
    const uint64_t drawable = poulsback_resource_serial(c->scene_depth_target);
    const int64_t now = os_time_get_nano();
    if (history->needed)
        return false;
    if (s->drawable != drawable || now - s->last > SWAP_DEPTH_PAUSE_NS)
        s->depth_frames = s->stencil_frames = 0;
    s->drawable = drawable;
    s->last = now;
    const uint8_t planes = cleared(c, history);
    /* a frame without depth neither counts nor ends the count, and stores what it has */
    if (!(planes & POULSBACK_ZS_VALID_DEPTH))
        return false;
    s->depth_frames = MIN2(s->depth_frames + 1u, SWAP_DEPTH_FRAMES);
    s->stencil_frames =
        planes & POULSBACK_ZS_VALID_STENCIL ? MIN2(s->stencil_frames + 1u, SWAP_DEPTH_FRAMES) : 0u;
    /* one word holds both planes: stencil that was ever written has to be learnt as well */
    return s->depth_frames == SWAP_DEPTH_FRAMES &&
           (!history->stencil || s->stencil_frames == SWAP_DEPTH_FRAMES);
}
/* After a swap's flush: the next frame begins. ZS: the bound window's depth buffer, or NULL. A frame
 * of it that needed old depth ends the context's part in this for good: the program may do so again,
 * and the first such frame after a swap without a store is wrong. */
void poulsback_context_swap_depth_next(struct poulsback_context *c, struct pipe_resource *zs)
{
    if (zs) {
        struct poulsback_depth_history *history = poulsback_resource_depth_history(zs);
        history->window = true;
        c->swap_depth.keep |= history->needed;
    }
    c->swap_depth.frame = next_frame();
    c->swap_depth.covers = false;
}
