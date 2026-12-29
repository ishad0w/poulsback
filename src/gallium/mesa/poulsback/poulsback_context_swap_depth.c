// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Which GLX swaps leave the window's depth and stencil out of memory: those of a window over the
 * whole screen whose program was seen to clear them before every use, or is known to need nothing of
 * an earlier frame (docs/internals/mesa/frames.md#glx-swaps-over-the-whole-screen). */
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
void poulsback_context_swapped_depth(struct pipe_context *p, bool keep, bool drop)
{
    struct poulsback_swap_depth *s = &((struct poulsback_context *)p)->swap_depth;
    s->keep = keep;
    s->drop = drop;
}
enum { DEPTH_PLANE, STENCIL_PLANE };
static bool empty(const struct sgx535_rect *r)
{
    return r->x1 <= r->x0 || r->y1 <= r->y0;
}
/* What this frame has cleared: of depth, and of stencil. */
static struct sgx535_rect *cleared(const struct poulsback_context *c,
                                   struct poulsback_depth_history *history)
{
    if (history->frame != c->swap_depth.frame) {
        memset(history->cleared, 0, sizeof(history->cleared));
        history->frame = c->swap_depth.frame;
    }
    return history->cleared;
}
/* A use of PLANE in R needs what an earlier frame left there, unless this one has cleared all of
 * R or the program's tests are known to come out the same against anything. */
static void use(const struct poulsback_context *c, struct poulsback_depth_history *history,
                unsigned plane, const struct sgx535_rect *r)
{
    if (empty(r))
        return;
    history->stencil |= plane == STENCIL_PLANE;
    history->needed |= !c->swap_depth.drop && !poulsback_rect_holds(&cleared(c, history)[plane], r);
}
/* One rectangle is known: R joins it where both together are one, too. Of two apart from each other
 * the first stays, since a box round both would hold pixels that nobody cleared. */
static void add(struct sgx535_rect *to, const struct sgx535_rect *r)
{
    const bool column = r->x0 == to->x0 && r->x1 == to->x1 && r->y0 <= to->y1 && r->y1 >= to->y0;
    const bool row = r->y0 == to->y0 && r->y1 == to->y1 && r->x0 <= to->x1 && r->x1 >= to->x0;
    if (empty(to) || poulsback_rect_holds(r, to))
        *to = *r;
    else if (column)
        to->y0 = MIN2(to->y0, r->y0), to->y1 = MAX2(to->y1, r->y1);
    else if (row)
        to->x0 = MIN2(to->x0, r->x0), to->x1 = MAX2(to->x1, r->x1);
}
/* Settles the uses since the last call: before a clear, at a part's end and, once a clear left a
 * plane PARTIAL, before the objects that change the draw mask. The mask cuts every draw, so it
 * holds what they reached. The writer's record does not tell depth from stencil: a stencil test
 * counts as a use of depth, too. */
void poulsback_context_swap_depth_used(struct poulsback_context *c)
{
    if (!c->frame || !c->scene_depth_target)
        return;
    struct poulsback_depth_history *history =
        poulsback_resource_depth_history(c->scene_depth_target);
    const struct sgx535_rect all = poulsback_scissor_rect(NULL, c->fb.width, c->fb.height);
    if (poulsback_ws_render_zs_taken(c->render))
        use(c, history, DEPTH_PLANE, c->swap_depth.partial && c->mask_cut ? &c->mask : &all);
    if (c->swap_depth.stencil_used)
        use(c, history, STENCIL_PLANE, &all);
    c->swap_depth.stencil_used = false;
}
/* A draw that tests or writes stencil in a frame that left a plane PARTIAL. */
void poulsback_context_swap_depth_stencil(struct poulsback_context *c)
{
    struct sgx535_rect r;
    poulsback_context_draw_mask(c, &r);
    if (c->scene_depth_target)
        use(c, poulsback_resource_depth_history(c->scene_depth_target), STENCIL_PLANE, &r);
}
/* After a clear of BUFFERS inside S (NULL: everywhere). One of stencil through a mask is a use,
 * since it keeps the other bits. */
void poulsback_context_swap_depth_cleared(struct poulsback_context *c,
                                          const struct pipe_scissor_state *s, unsigned buffers,
                                          uint8_t stencil_mask)
{
    const struct sgx535_rect all = poulsback_scissor_rect(NULL, c->fb.width, c->fb.height),
                             r = poulsback_scissor_rect(s, c->fb.width, c->fb.height);
    if (!c->scene_depth_target || poulsback_surface_mixed(&c->fb))
        return;
    /* the clear's own use of depth or stencil */
    (void)poulsback_ws_render_zs_taken(c->render);
    if (!(buffers & PIPE_CLEAR_DEPTHSTENCIL) || empty(&r))
        return;
    struct poulsback_depth_history *history =
        poulsback_resource_depth_history(c->scene_depth_target);
    struct sgx535_rect *planes = cleared(c, history);
    if (buffers & PIPE_CLEAR_DEPTH)
        add(&planes[DEPTH_PLANE], &r);
    if ((buffers & PIPE_CLEAR_STENCIL) && poulsback_context_stencil_target(c)) {
        history->stencil = true;
        if (stencil_mask == 0xff)
            add(&planes[STENCIL_PLANE], &r);
        else
            use(c, history, STENCIL_PLANE, &r);
    }
    for (unsigned plane = DEPTH_PLANE; plane <= STENCIL_PLANE; plane++)
        c->swap_depth.partial |=
            !empty(&planes[plane]) && !poulsback_rect_holds(&planes[plane], &all);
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
    struct poulsback_depth_history *history =
        poulsback_resource_depth_history(c->scene_depth_target);
    const uint64_t drawable = poulsback_resource_serial(c->scene_depth_target);
    const int64_t now = os_time_get_nano();
    if (history->needed)
        return false;
    if (s->drop)
        return true;
    if (s->drawable != drawable || now - s->last > SWAP_DEPTH_PAUSE_NS)
        s->depth_frames = s->stencil_frames = 0;
    s->drawable = drawable;
    s->last = now;
    const struct sgx535_rect *planes = cleared(c, history);
    /* a frame without depth neither counts nor ends the count, and stores what it has */
    if (empty(&planes[DEPTH_PLANE]))
        return false;
    s->depth_frames = MIN2(s->depth_frames + 1u, SWAP_DEPTH_FRAMES);
    s->stencil_frames =
        empty(&planes[STENCIL_PLANE]) ? 0u : MIN2(s->stencil_frames + 1u, SWAP_DEPTH_FRAMES);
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
    c->swap_depth.covers = c->swap_depth.partial = false;
}
