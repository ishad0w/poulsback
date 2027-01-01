// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Occlusion query results after a failure (poulsback_context_query.c): a
 * frame of unknown publication (the context's failed fence) and a stopped
 * context both make a waited result available, 0 for a counter and true for
 * a predicate, and the context reports the loss; the failed frame's slot is
 * never reused. An unsubmitted frame counts nothing. No GPU, kernel or frame
 * writer: the query frames are entered as poulsback_context_frame.c enters
 * them, with the winsys's query call wrapped.
 *
 * The hooks Mesa reaches without checking the capability that gates them are
 * answered empty (poulsback_context_query.c), and every other cap-gated hook is
 * NULL exactly when the published screen's cap is off: the screen's init_caps is
 * included for its caps.
 *
 * usage: poulsback-query */
#include "poulsback_screen.c"
#include "poulsback_context_private.h"
#include "poulsback_fence.h"
#include "poulsback_lost.h"

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

static struct pipe_screen screen;
static unsigned queried, refusals;

/* The refusals the hooks name (poulsback_refuse.h). */
void poulsback_metrics_refused(int e)
{
    CHECK(e == -ENOTSUP);
    refusals++;
}

int __wrap_poulsback_ws_render_query(struct poulsback_ws_render *r, uint8_t mask, uint32_t slot);
int __wrap_poulsback_ws_render_query(struct poulsback_ws_render *r, uint8_t mask, uint32_t slot)
{
    CHECK(!r && mask == 1u && slot < POULSBACK_ENGINE_QUERY_SLOTS);
    queried++;
    return 0;
}

static struct poulsback_context *context_create(void)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    CHECK(c);
    c->base.screen = &screen;
    c->failed_fence = poulsback_fence_create_failed(-EIO);
    CHECK(c->failed_fence);
    poulsback_context_query_init(c);
    return c;
}
static void context_destroy(struct poulsback_context *c)
{
    poulsback_context_query_destroy(c);
    screen.fence_reference(&screen, &c->failed_fence, NULL);
    free(c);
}
/* One frame that counted for the active query, entered as the frame flush
 * enters it: a query slot, then the submission's publication. */
static uint32_t counted_frame(struct poulsback_context *c, enum poulsback_publication publication)
{
    uint32_t slot;
    CHECK(poulsback_context_query_counter(c) == 1);
    CHECK(!poulsback_context_query_submit(c, &slot) && slot < POULSBACK_ENGINE_QUERY_SLOTS);
    poulsback_context_query_frame(c, slot, NULL, publication);
    return slot;
}

/* Off-spec entry points (glWindowRectanglesEXT, glGetFirstPerfQueryIdINTEL,
 * glQueryCounter, util_blitter's pauses) reach their hooks with the cap off:
 * the answers are empty and the extensions stay unadvertised. */
static void off_spec_hooks(void)
{
    static const unsigned other[] = {PIPE_QUERY_TIMESTAMP,
                                     PIPE_QUERY_TIME_ELAPSED,
                                     PIPE_QUERY_PRIMITIVES_GENERATED,
                                     PIPE_QUERY_PRIMITIVES_EMITTED,
                                     PIPE_QUERY_SO_OVERFLOW_PREDICATE,
                                     PIPE_QUERY_PIPELINE_STATISTICS};
    struct poulsback_context *c = context_create();
    struct pipe_query *q;
    CHECK(c->base.init_intel_perf_query_info(&c->base) == 0);
    /* zero rectangles is all Mesa lets through: exclusive costs nothing and
     * inclusive, which would discard every draw, is refused by name */
    c->base.set_window_rectangles(&c->base, false, 0, NULL);
    CHECK(!refusals);
    c->base.set_window_rectangles(&c->base, true, 0, NULL);
    CHECK(refusals == 1);
    /* a query of an extension that stays off has no object, and index 0 only */
    for (unsigned k = 0; k < ARRAY_SIZE(other); k++)
        CHECK(!c->base.create_query(&c->base, other[k], 0));
    CHECK(!c->base.create_query(&c->base, PIPE_QUERY_OCCLUSION_COUNTER, 1));
    /* util_blitter's draws pause the active query's counter */
    q = c->base.create_query(&c->base, PIPE_QUERY_OCCLUSION_COUNTER, 0);
    CHECK(q && c->base.begin_query(&c->base, q));
    CHECK(poulsback_context_query_counter_peek(c) == 1);
    c->base.set_active_query_state(&c->base, false);
    CHECK(poulsback_context_query_counter_peek(c) == 0);
    c->base.set_active_query_state(&c->base, true);
    CHECK(poulsback_context_query_counter_peek(c) == 1);
    CHECK(c->base.end_query(&c->base, q));
    c->base.destroy_query(&c->base, q);
    context_destroy(c);
}

/* A cap-gated hook is NULL exactly when its cap is off (a hook installed behind
 * a cap that is off is dead code, a cap on without its hook a NULL call): the
 * pairs name one gating cap per hook, and the query
 * and mipmap hooks the screen does advertise. The context is the one
 * poulsback_context_create assembles minus draw_vbo, flush and destroy, which
 * no cap gates. */
#define GATED(hook, cap)                                                                           \
    {#hook, #cap, offsetof(struct pipe_context, hook), offsetof(struct pipe_caps, cap),            \
     sizeof(((struct pipe_caps *)0)->cap)}
static void gated_hooks(void)
{
    static const struct {
        const char *hook, *cap;
        size_t hook_at, cap_at, cap_size;
    } gated[] = {GATED(draw_vertex_state, draw_vertex_state),
                 GATED(render_condition, conditional_render),
                 GATED(create_batch_query, performance_monitor),
                 GATED(get_query_result_resource, query_buffer_object),
                 GATED(create_ts_state, mesh_shader),
                 GATED(bind_ts_state, mesh_shader),
                 GATED(create_ms_state, mesh_shader),
                 GATED(bind_ms_state, mesh_shader),
                 GATED(draw_mesh_tasks, mesh_shader),
                 GATED(set_sample_locations, programmable_sample_locations),
                 GATED(evaluate_depth_buffer, programmable_sample_locations),
                 GATED(create_stream_output_target, max_stream_output_buffers),
                 GATED(set_stream_output_targets, max_stream_output_buffers),
                 GATED(set_frontend_noop, frontend_noop),
                 GATED(fence_server_signal, fence_signal),
                 GATED(get_timestamp, query_timestamp),
                 GATED(emit_string_marker, string_marker),
                 GATED(create_texture_handle, bindless_texture),
                 GATED(delete_texture_handle, bindless_texture),
                 GATED(make_texture_handle_resident, bindless_texture),
                 GATED(create_image_handle, bindless_texture),
                 GATED(delete_image_handle, bindless_texture),
                 GATED(make_image_handle_resident, bindless_texture),
                 GATED(create_query, occlusion_query),
                 GATED(destroy_query, occlusion_query),
                 GATED(begin_query, occlusion_query),
                 GATED(end_query, occlusion_query),
                 GATED(get_query_result, occlusion_query),
                 GATED(generate_mipmap, generate_mipmap)};
    struct poulsback_screen published = {.fd = -1};
    struct poulsback_context *c = calloc(1, sizeof(*c));
    CHECK(c);
    init_caps(&published.base);
    c->base.screen = &published.base;
    poulsback_context_frame_init(c);
    poulsback_context_state_init(c);
    for (unsigned k = 0; k < ARRAY_SIZE(gated); k++) {
        const unsigned char *cap = (const unsigned char *)&published.base.caps + gated[k].cap_at;
        const void *hook = *(void *const *)((const char *)&c->base + gated[k].hook_at);
        bool on = false;
        for (size_t b = 0; b < gated[k].cap_size; b++)
            on |= cap[b] != 0;
        if (!hook != !on)
            fprintf(stderr, "hook %s is %s with cap %s %s\n", gated[k].hook, hook ? "set" : "NULL",
                    gated[k].cap, on ? "on" : "off");
        CHECK(!hook == !on);
    }
    /* the off-spec hooks are set behind caps that are off */
    CHECK(c->base.set_window_rectangles && !published.base.caps.max_window_rectangles);
    CHECK(c->base.init_intel_perf_query_info && c->base.set_active_query_state);
    free(c);
}

/* fence_finish without a descriptor for the result. */
static bool unread(struct pipe_screen *s, struct pipe_context *p, struct pipe_fence_handle *f,
                   uint64_t timeout)
{
    (void)s, (void)p, (void)f, (void)timeout;
    return false;
}
int main(void)
{
    union pipe_query_result result;
    struct poulsback_context *c;
    struct pipe_query *q, *predicate;
    uint32_t slot;
    CHECK(!poulsback_fence_screen_init(&screen));

    /* A frame whose publication is unknown holds the failed fence: a waited
     * result is available, 0, the context stops and reports the loss. */
    c = context_create();
    q = c->base.create_query(&c->base, PIPE_QUERY_OCCLUSION_COUNTER, 0);
    CHECK(q && c->base.begin_query(&c->base, q));
    slot = counted_frame(c, POULSBACK_PUBLICATION_MAY);
    CHECK(c->base.end_query(&c->base, q));
    result.u64 = 77;
    CHECK(!c->error && poulsback_lost_status(&c->lost) == PIPE_NO_RESET);
    CHECK(c->base.get_query_result(&c->base, q, true, &result));
    CHECK(result.u64 == 0 && c->error == -EIO);
    CHECK(poulsback_lost_status(&c->lost) == PIPE_UNKNOWN_CONTEXT_RESET);
    CHECK(c->base.get_query_result(&c->base, q, false, &result) && result.u64 == 0);
    /* The slot keeps its failed fence: a frame that comes to it again finds
     * no reusable storage. */
    c->query_next = slot + POULSBACK_ENGINE_QUERY_SLOTS;
    c->frame_query_mask = 1;
    CHECK(poulsback_context_query_submit(c, &slot) == -EIO && slot == UINT32_MAX);
    c->frame_query_mask = 0;
    /* A predicate of the stopped context: available and true. */
    predicate = c->base.create_query(&c->base, PIPE_QUERY_OCCLUSION_PREDICATE, 0);
    CHECK(predicate && c->base.begin_query(&c->base, predicate));
    CHECK(c->base.end_query(&c->base, predicate));
    result.b = false;
    CHECK(c->base.get_query_result(&c->base, predicate, true, &result) && result.b);
    c->base.destroy_query(&c->base, predicate);
    c->base.destroy_query(&c->base, q);
    context_destroy(c);

    /* A context stopped for another cause, with the query's frame in flight
     * (its fence not yet known): available and 0, without waiting. */
    c = context_create();
    q = c->base.create_query(&c->base, PIPE_QUERY_OCCLUSION_PREDICATE_CONSERVATIVE, 0);
    CHECK(q && c->base.begin_query(&c->base, q));
    (void)counted_frame(c, POULSBACK_PUBLICATION_MAY);
    CHECK(c->base.end_query(&c->base, q));
    c->error = -EINVAL;
    result.b = false;
    CHECK(c->base.get_query_result(&c->base, q, false, &result) && result.b);
    c->base.destroy_query(&c->base, q);
    context_destroy(c);

    /* An unsubmitted frame (publication NOT) counted nothing: the result is
     * available and 0, the context goes on. */
    c = context_create();
    q = c->base.create_query(&c->base, PIPE_QUERY_OCCLUSION_COUNTER, 0);
    CHECK(q && c->base.begin_query(&c->base, q));
    (void)counted_frame(c, POULSBACK_PUBLICATION_NOT);
    CHECK(c->base.end_query(&c->base, q));
    result.u64 = 5;
    CHECK(c->base.get_query_result(&c->base, q, true, &result) && result.u64 == 0 && !c->error);
    c->base.destroy_query(&c->base, q);
    context_destroy(c);

    /* A wait that finds no descriptor for its frame's result still completes: the context stops, and
     * no GPU loss is reported. */
    c = context_create();
    poulsback_lost_view_init(&c->lost); /* after the losses above */
    q = c->base.create_query(&c->base, PIPE_QUERY_OCCLUSION_COUNTER, 0);
    CHECK(q && c->base.begin_query(&c->base, q));
    struct pipe_fence_handle *fence = poulsback_fence_create_signalled();
    CHECK(fence && poulsback_context_query_counter(c) == 1);
    CHECK(!poulsback_context_query_submit(c, &slot));
    poulsback_context_query_frame(c, slot, fence, POULSBACK_PUBLICATION_CONFIRMED);
    poulsback_fence_reference(&fence, NULL);
    CHECK(c->base.end_query(&c->base, q));
    screen.fence_finish = unread;
    CHECK(!c->base.get_query_result(&c->base, q, false, &result) && !c->error);
    CHECK(c->base.get_query_result(&c->base, q, true, &result) && result.u64 == 0);
    CHECK(c->error == -EMFILE && poulsback_lost_status(&c->lost) == PIPE_NO_RESET);
    c->base.destroy_query(&c->base, q);
    context_destroy(c);

    off_spec_hooks();
    gated_hooks();
    CHECK(queried == 4);
    printf("poulsback-query: %u checks\n", checks);
    return 0;
}
