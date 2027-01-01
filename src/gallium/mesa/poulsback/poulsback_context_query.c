// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Occlusion queries (docs/internals/mesa/draw-state.md#occlusion-queries) on the ISP's eight
 * visibility counters. A result is the sum of its frames' counts, each read once its frame's fence
 * has signalled. A failed frame, and any query of a stopped context, has no count: the query is
 * available with 0, a predicate true. */

#include "poulsback_context_private.h"
#include "poulsback_engine.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct poulsback_query {
    unsigned type;
    uint64_t result; /* the counts of the frames read so far */
    uint32_t end;    /* the query frames before its end, which its result needs */
};
/* A submitted frame's counters: the query each counted for (NULL: none or destroyed). */
struct poulsback_query_frame {
    struct pipe_fence_handle *fence;
    struct poulsback_query *query[8];
    uint32_t seq;
};

static void harvest(struct poulsback_context *c, uint32_t slot)
{
    struct poulsback_query_frame *f = &c->query_frames[slot];
    uint32_t counts[8];
    poulsback_ws_render_query_counts(c->render, slot, counts);
    for (unsigned k = 0; k < 8; k++)
        if (f->query[k]) {
            f->query[k]->result += counts[k];
            f->query[k] = NULL;
        }
    c->base.screen->fence_reference(c->base.screen, &f->fence, NULL);
}

/* 1: signalled; 0: not yet, never after WAIT; negative: its counts never become readable. */
static int frame_state(struct poulsback_context *c, uint32_t slot, bool wait)
{
    struct poulsback_query_frame *f = &c->query_frames[slot];
    if (!f->fence)
        return 1;
    if (wait) {
        const int error = poulsback_fence_wait(c->base.screen, f->fence);
        return error ? error : 1;
    }
    const bool finished = c->base.screen->fence_finish(c->base.screen, &c->base, f->fence, 0);
    const int e = poulsback_fence_error(f->fence);
    return e ? e : finished;
}

uint8_t poulsback_context_query_counter_peek(const struct poulsback_context *c)
{
    uint8_t free;
    if (!c->query_active || c->query_paused)
        return 0;
    if (c->query_vistest)
        return c->query_vistest;
    free = (uint8_t)~c->frame_query_mask;
    return free ? (uint8_t)(__builtin_ctz(free) + 1) : 0;
}

uint8_t poulsback_context_query_counter(struct poulsback_context *c)
{
    uint8_t counter = poulsback_context_query_counter_peek(c);
    if (!counter || c->query_vistest)
        return counter;
    c->query_vistest = counter;
    c->frame_query_mask |= (uint8_t)(1u << (counter - 1u));
    c->frame_query[counter - 1u] = c->query_active;
    return counter;
}

int poulsback_context_query_submit(struct poulsback_context *c, uint32_t *slot)
{
    *slot = UINT32_MAX;
    if (!c->frame_query_mask)
        return 0;
    *slot = c->query_next % POULSBACK_ENGINE_QUERY_SLOTS;
    /* the ring of slots came round */
    if (c->query_frames[*slot].fence) {
        /* A failed wait proves neither a result nor a reusable slot. */
        if (frame_state(c, *slot, true) != 1) {
            *slot = UINT32_MAX;
            return -EIO;
        }
        harvest(c, *slot);
    }
    c->query_frames[*slot].seq = c->query_next++;
    return poulsback_ws_render_query(c->render, c->frame_query_mask, *slot);
}

void poulsback_context_query_frame(struct poulsback_context *c, uint32_t slot,
                                   struct pipe_fence_handle *fence,
                                   enum poulsback_publication publication)
{
    if (publication != POULSBACK_PUBLICATION_NOT && slot < POULSBACK_ENGINE_QUERY_SLOTS) {
        struct poulsback_query_frame *f = &c->query_frames[slot];
        memcpy(f->query, c->frame_query, sizeof(f->query));
        /* Unknown publication never becomes a readable result or a reusable slot. */
        c->base.screen->fence_reference(
            c->base.screen, &f->fence,
            publication == POULSBACK_PUBLICATION_CONFIRMED && fence ? fence : c->failed_fence);
    }
    memset(c->frame_query, 0, sizeof(c->frame_query));
    c->frame_query_mask = 0;
    c->query_vistest = 0;
}

static void forget(struct poulsback_context *c, struct poulsback_query *q)
{
    for (unsigned k = 0; k < 8; k++)
        if (c->frame_query[k] == q)
            c->frame_query[k] = NULL;
    for (uint32_t s = 0; c->query_frames && s < POULSBACK_ENGINE_QUERY_SLOTS; s++)
        for (unsigned k = 0; k < 8; k++)
            if (c->query_frames[s].query[k] == q)
                c->query_frames[s].query[k] = NULL;
}

/* The query frames are allocated here, so that a submit never allocates. */
static struct pipe_query *create_query(struct pipe_context *p, unsigned type, unsigned index)
{
    struct poulsback_context *c = ctx(p);
    struct poulsback_query *q;
    if (index || (type != PIPE_QUERY_OCCLUSION_COUNTER && type != PIPE_QUERY_OCCLUSION_PREDICATE &&
                  type != PIPE_QUERY_OCCLUSION_PREDICATE_CONSERVATIVE))
        return NULL;
    if (!c->query_frames &&
        !(c->query_frames = calloc(POULSBACK_ENGINE_QUERY_SLOTS, sizeof(*c->query_frames))))
        return NULL;
    q = calloc(1, sizeof(*q));
    if (q)
        q->type = type;
    return (struct pipe_query *)q;
}

static void destroy_query(struct pipe_context *p, struct pipe_query *query)
{
    struct poulsback_context *c = ctx(p);
    struct poulsback_query *q = (struct poulsback_query *)query;
    if (c->query_active == q)
        c->query_active = NULL, c->query_vistest = 0;
    forget(c, q);
    free(q);
}

/* A frame whose eight counters are taken is submitted first. Submitted or dropped, it gives them
 * back; a slice frame kept by a capacity refusal is submitted once more, and one that keeps its
 * draws keeps its counters: then the query fails. */
static bool begin_query(struct pipe_context *p, struct pipe_query *query)
{
    struct poulsback_context *c = ctx(p);
    struct poulsback_query *q = (struct poulsback_query *)query;
    if (c->query_active)
        return false;
    if (c->frame_query_mask == 0xffu) {
        int e = poulsback_context_flush_frame(c);
        if (poulsback_context_capacity(e))
            e = poulsback_context_kept_frame_submit(c);
        if (e || c->frame_query_mask == 0xffu)
            return false;
    }
    forget(c, q);
    q->result = 0, q->end = 0;
    c->query_active = q;
    c->query_vistest = 0;
    return true;
}

static bool end_query(struct pipe_context *p, struct pipe_query *query)
{
    struct poulsback_context *c = ctx(p);
    struct poulsback_query *q = (struct poulsback_query *)query;
    if (c->query_active != q)
        return false;
    q->end = c->query_next + (c->frame_query_mask ? 1u : 0u);
    c->query_active = NULL;
    c->query_vistest = 0;
    return true;
}

static bool get_query_result(struct pipe_context *p, struct pipe_query *query, bool wait,
                             union pipe_query_result *result)
{
    struct poulsback_context *c = ctx(p);
    struct poulsback_query *q = (struct poulsback_query *)query;
    /* Queries end in order: the result waits for every query frame before its end, the open one
     * included. */
    if (!c->error && c->frame_query_mask && (int32_t)(c->query_next - q->end) < 0 &&
        poulsback_context_flush_frame(c) && !c->error)
        return false;
    for (uint32_t s = 0; !c->error && c->query_frames && s < POULSBACK_ENGINE_QUERY_SLOTS; s++) {
        const struct poulsback_query_frame *f = &c->query_frames[s];
        int state;
        if (!f->fence || (int32_t)(f->seq - q->end) >= 0)
            continue;
        state = frame_state(c, s, wait);
        if (state < 0)
            fail(c, poulsback_fence_lost(f->fence, state));
        else if (!state)
            return false;
        else
            harvest(c, s);
    }
    /* Gallium's wait must complete. A stopped context's failed frames keep their slots. */
    if (c->error) {
        forget(c, q);
        q->result = 0;
        if (q->type != PIPE_QUERY_OCCLUSION_COUNTER) {
            result->b = true;
            return true;
        }
    }
    if (q->type == PIPE_QUERY_OCCLUSION_COUNTER)
        result->u64 = q->result;
    else
        result->b = q->result != 0;
    return true;
}

/* util_blitter's draws count for no query. */
static void active_query_state(struct pipe_context *p, bool enable)
{
    ctx(p)->query_paused = !enable;
}

/* Mesa calls these hooks for INTEL_performance_query and EXT_window_rectangles without an extension
 * check, though neither is advertised. Mesa lets zero rectangles through; inclusive would then
 * discard everything, which no draw here does, so it is named. */
static unsigned no_intel_perf_queries(struct pipe_context *p)
{
    (void)p;
    return 0;
}
static void no_window_rectangles(struct pipe_context *p, bool include, unsigned count,
                                 const struct pipe_scissor_state *rects)
{
    (void)p, (void)count, (void)rects;
    if (include)
        (void)POULSBACK_REFUSED(-ENOTSUP);
}

void poulsback_context_query_init(struct poulsback_context *c)
{
    struct pipe_context *p = &c->base;
    p->create_query = create_query, p->destroy_query = destroy_query;
    p->begin_query = begin_query, p->end_query = end_query;
    p->get_query_result = get_query_result, p->set_active_query_state = active_query_state;
    p->init_intel_perf_query_info = no_intel_perf_queries;
    p->set_window_rectangles = no_window_rectangles;
}

void poulsback_context_query_destroy(struct poulsback_context *c)
{
    for (uint32_t s = 0; c->query_frames && s < POULSBACK_ENGINE_QUERY_SLOTS; s++)
        c->base.screen->fence_reference(c->base.screen, &c->query_frames[s].fence, NULL);
    free(c->query_frames);
    c->query_frames = NULL;
}
