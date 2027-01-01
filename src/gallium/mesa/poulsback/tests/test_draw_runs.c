// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The context's draw of one call's sub-draws (gpu_draw): runs of sub-draws that one
 * index list takes are one GPU draw each, the others go alone, and the GPU reads the same indices
 * either way. The real gpu_draw, gpu_operation, fragment binding and index plans (it includes
 * poulsback_vertex.c and poulsback_context.c) run with a real fragment program; the frame's
 * endpoints (the stream, the sequence, its plan, its draws, the batch boundary and the reclaim)
 * and the vertex program and elements are fakes that record what the GPU would get. Checked:
 * a polygon call [A, B, empty, C past 16 bits, D, E] is three GPU draws (A+B, C, D+E) whose
 * indices are those of the five sub-draws drawn alone; a run without stream room after a reclaim
 * goes as its sub-draws (-ENOSPC: one reclaim per run; -E2BIG: none); a split slice whose rows'
 * copy no frame holds gathers its rows (a line loop's closing line); an indexed call changes
 * runs where its bias changes, and a robust context's indexed sub-draws go alone, each from its
 * own copy of the indices; a frame with runs takes at most POULSBACK_FRAME_WINDOW_DRAWS
 * sub-draws (the batch ends before the operation that would pass it), a frame without them is
 * bounded by its window alone. Open draws through the real draw hook: calls of mixed modes of one
 * class with no hook between wait until a hook enters ctx and are then drawn with the state they
 * had, in runs, with the indices of the calls drawn alone; a class change, a user pointer, the open
 * limit and the frame's sub-draw bound; which unindexed lists join a run and which keep the shared
 * sequence (open_lists);
 * calls from user pointers, copied when made and drawn at the hook as one indexed call of those
 * copies (open_user);
 * calls of user indices into buffers, whose indices alone are copied, and runs of rows far apart
 * (open_indexed);
 * a call the GPU path refuses or has no room for is skipped alone, the open calls around it drawn,
 * and an error that stops the context ends the open draw;
 * draw()'s answers to a call's arguments over an open call (indirect, instanced or no list
 * primitive, no vertex, a span past 32 bits); the context flags creation takes (robust buffer
 * access) and refuses; the message of a skipped draw or blit to GL's debug output, once per reason;
 * the units that the PDS reads without USE: NPOT images inside the texel-centre box (box_draws) and
 * containers within one period (period_draws), also as one program meets them with a colour of bytes
 * or floats or with a derivative (period_meetings); a call whose program is refused before anything
 * of it is drawn goes again without them; a part refused after others of its run are drawn is skipped
 * alone (split_after_refused); a program with an if round its loops, whose bands all draw the form
 * that the vertex program is linked to (guarded_bands);
 * a state change that bypasses ctx stops a self-check build; the buffer map hooks (an
 * unsynchronized map keeps the draw open unless it reads the buffer, any other ends it; no open
 * call is drawn from bytes an open transfer maps), invalidate_resource and flush_resource draw the
 * open calls first; a write-only unsynchronized map of the vertex buffer they read past the bytes
 * they fetch keeps them, as does one of the whole buffer that names its writes with flushes, beside
 * which calls join (Mesa's vbo), a join whose vertices reach into it does not join, and
 * every other map of it ends them. No GPU, GL or device.
 *
 * usage: poulsback-draw-runs */
#include "poulsback_context_private.h"
#include "nir_builder.h"

int fake_stream(struct poulsback_ws_render *, uint32_t bytes, uint32_t alignment, void **cpu,
                uint64_t *address, uint32_t *handle);
void fake_sequence(struct poulsback_ws_render *, uint64_t *address, uint32_t *handle);
int fake_local(struct poulsback_ws_render *, enum poulsback_local_stage, uint32_t stride,
               uint32_t bytes, uint64_t *address);
int fake_fetch_borrow(struct pipe_resource *, uint64_t first, uint64_t end, const void **,
                      size_t *);
bool fake_buffer_writes(const struct pipe_resource *, uint64_t *, uint32_t *);
#define poulsback_resource_buffer_fetch_borrow fake_fetch_borrow
#define poulsback_resource_buffer_writes fake_buffer_writes
#define poulsback_ws_render_stream fake_stream
#define poulsback_ws_render_sequence fake_sequence
#define poulsback_ws_render_local fake_local
#include "poulsback_vertex.c"
#undef poulsback_ws_render_local
#undef poulsback_ws_render_sequence
#undef poulsback_ws_render_stream
#undef poulsback_resource_buffer_writes

int fake_textures_capture(struct poulsback_context *, mesa_shader_stage, uint32_t, uint32_t,
                          struct poulsback_fragment_texture *, const char **,
                          struct poulsback_texture_capture *);
bool fake_capture_room(const struct poulsback_context *, const struct poulsback_texture_capture *);
int fake_capture_release(struct poulsback_texture_capture *);
int fake_capture_share(struct poulsback_texture_capture *,
                       const struct poulsback_texture_capture *);
int fake_load_begin(struct poulsback_context *, struct poulsback_texture_capture *, bool,
                    struct poulsback_load_plan *);
uint8_t fake_counter_peek(const struct poulsback_context *);
uint8_t fake_counter(struct poulsback_context *);
int fake_draw_shape(struct poulsback_context *, bool, bool, bool,
                    const struct poulsback_frame_shape **);
int fake_objects_prepare(struct poulsback_context *, bool, bool, bool,
                         struct poulsback_object_plan *);
bool fake_local_fits(struct poulsback_ws_render *, uint32_t, uint32_t);
int fake_prepare(struct poulsback_context *, const struct poulsback_load_plan *,
                 const struct poulsback_object_plan *, const struct poulsback_frame_prepare *,
                 uint32_t stream_bytes, uint32_t anonymous_bos);
int fake_batch_continue(struct poulsback_context *, unsigned attempt);
int fake_split_frame(struct poulsback_context *);
int fake_idle(struct poulsback_ws_render *);
int fake_reclaim(struct poulsback_context *);
uint64_t fake_frame_sequence(struct poulsback_ws_render *);
uint64_t fake_open_frame(const struct poulsback_ws_render *);
int fake_commit(struct poulsback_context *, struct poulsback_texture_capture *,
                const struct poulsback_load_plan *, const struct poulsback_object_plan *);
int fake_draw_gpu(struct poulsback_ws_render *, const struct poulsback_frame_shape *,
                  const struct poulsback_frame_gpu_draw *);
void fake_retried(struct poulsback_ws_render *);
uint32_t fake_draws(struct poulsback_ws_render *);
uint32_t fake_vs_inputs(const struct poulsback_vertex_shader *);
uint32_t fake_vs_zero(const struct poulsback_vertex_shader *);
uint32_t fake_vs_loop(const struct poulsback_vertex_shader *);
struct sgx535_loop_draw fake_vs_loops(const struct poulsback_vertex_shader *, const void *,
                                      uint32_t, uint64_t, uint64_t, bool);
const char *fake_vs_name(const struct poulsback_vertex_shader *);
uint32_t fake_vs_constants(const struct poulsback_vertex_shader *, const void *, uint32_t, uint32_t,
                           uint32_t *, uint32_t *);
bool fake_vs_local(const struct poulsback_vertex_shader *, struct poulsback_local_area *);
uint32_t fake_vs_memory(const struct poulsback_vertex_shader *, uint32_t);
int fake_elements_prepare(struct poulsback_context *, int32_t, uint32_t, uint32_t, uint32_t,
                          const uint32_t *, uint32_t, uint32_t, uint32_t,
                          struct poulsback_flat_entry *, struct poulsback_vertex_plan *);
int fake_elements_emit(struct poulsback_context *, const struct poulsback_vertex_plan *, uint64_t,
                       struct poulsback_frame_gpu_draw *);
void fake_elements_release(struct poulsback_vertex_plan *);
int fake_framebuffer_ready(struct poulsback_context *);
int fake_ensure_frame(struct poulsback_context *);
int fake_render_create(struct pipe_screen *, struct poulsback_ws_render **);
int fake_vs_tc_input(const struct poulsback_vertex_shader *, uint16_t);
uint64_t fake_vs_invariant(const struct poulsback_vertex_shader *);
uint32_t fake_vs_flat_inputs(const struct poulsback_vertex_shader *);
uint64_t fake_vs_passed(const struct poulsback_vertex_shader *, uint32_t);
int fake_vs_position_input(const struct poulsback_vertex_shader *, float[2]);
const struct poulsback_frame_gpu_program *
fake_vs_program_biased(struct poulsback_vertex_shader *, const uint8_t[SGX535_VERTEX_INPUTS],
                       const struct sgx535_vertex_tc *, uint32_t, uint8_t,
                       const struct sgx535_vertex_sampler[SGX535_VERTEX_SAMPLERS],
                       const struct poulsback_vertex_bias *);
int fake_binding_peek(struct poulsback_sampler_bank *, mesa_shader_stage, unsigned,
                      struct poulsback_sampler_binding *);
bool fake_box_texture(const struct poulsback_sampler_binding *, uint32_t *, uint32_t *);
bool fake_stride_bias_texture(const struct poulsback_sampler_binding *, uint32_t *, uint32_t *);
void fake_metrics_box(enum poulsback_metrics_box, uint32_t, uint32_t);
const struct poulsback_fragment_texture *
fake_container_kept(const struct poulsback_context *, const struct poulsback_sampler_binding *);
bool fake_bias_texture(const struct poulsback_sampler_binding *, uint32_t *, uint32_t *);
const struct poulsback_frame_fragment *fake_fragment_draw(struct poulsback_fragment *,
                                                          const struct poulsback_fragment_state *,
                                                          const char **);
int fake_fragment_witness(struct poulsback_fragment *, struct poulsback_ws_render *);
void fake_loop_truncated(const char *program);
#define poulsback_fragment_draw fake_fragment_draw
#define poulsback_fragment_witness fake_fragment_witness
#define poulsback_metrics_loop_truncated fake_loop_truncated
#define poulsback_vertex_shader_tc_input fake_vs_tc_input
#define poulsback_vertex_shader_invariant fake_vs_invariant
#define poulsback_vertex_shader_flat_inputs fake_vs_flat_inputs
#define poulsback_vertex_shader_passed fake_vs_passed
#define poulsback_vertex_shader_position_input fake_vs_position_input
#define poulsback_vertex_shader_program_biased fake_vs_program_biased
#define poulsback_sampler_binding_peek fake_binding_peek
#define poulsback_context_box_texture fake_box_texture
#define poulsback_context_stride_bias_texture fake_stride_bias_texture
#define poulsback_context_container_kept fake_container_kept
#define poulsback_metrics_box fake_metrics_box
#define poulsback_context_bias_texture fake_bias_texture
#define poulsback_context_textures_capture fake_textures_capture
#define poulsback_context_texture_capture_room fake_capture_room
#define poulsback_context_texture_capture_release fake_capture_release
#define poulsback_context_texture_capture_share fake_capture_share
#define poulsback_context_load_begin fake_load_begin
#define poulsback_context_query_counter_peek fake_counter_peek
#define poulsback_context_query_counter fake_counter
#define poulsback_context_draw_shape fake_draw_shape
#define poulsback_context_objects_draw_prepare fake_objects_prepare
#define poulsback_ws_render_local_fits fake_local_fits
#define poulsback_context_operation_prepare fake_prepare
#define poulsback_context_batch_continue fake_batch_continue
#define poulsback_context_split_frame fake_split_frame
#define poulsback_ws_render_idle fake_idle
#define poulsback_context_reclaim fake_reclaim
#define poulsback_ws_render_frame_sequence fake_frame_sequence
#define poulsback_ws_render_open_frame fake_open_frame
#define poulsback_context_operation_commit fake_commit
#define poulsback_ws_render_draw_gpu fake_draw_gpu
#define poulsback_ws_render_retried fake_retried
#define poulsback_ws_render_draws fake_draws
#define poulsback_vertex_shader_inputs fake_vs_inputs
#define poulsback_vertex_shader_loop_instructions fake_vs_loop
#define poulsback_vertex_shader_loops fake_vs_loops
#define poulsback_vertex_shader_name fake_vs_name
#define poulsback_vertex_shader_samplers fake_vs_zero
#define poulsback_vertex_shader_constants fake_vs_constants
#define poulsback_vertex_shader_local_area fake_vs_local
#define poulsback_vertex_shader_memory_bytes fake_vs_memory
#define poulsback_vertex_elements_prepare fake_elements_prepare
#define poulsback_vertex_elements_emit fake_elements_emit
#define poulsback_vertex_elements_release fake_elements_release
#define poulsback_context_framebuffer_ready fake_framebuffer_ready
#define poulsback_context_ensure_frame fake_ensure_frame
#define poulsback_resource_render_create fake_render_create
#include "poulsback_context.c"
/* the real map_buffer, invalidate_resource and flush_resource hooks; the fakes end here */
#undef poulsback_ws_render_stream
#undef poulsback_ws_render_sequence
#undef poulsback_resource_buffer_fetch_borrow
#undef poulsback_context_textures_capture
#undef poulsback_context_texture_capture_room
#undef poulsback_context_texture_capture_release
#undef poulsback_context_texture_capture_share
#undef poulsback_context_load_begin
#undef poulsback_context_query_counter_peek
#undef poulsback_context_query_counter
#undef poulsback_context_draw_shape
#undef poulsback_context_objects_draw_prepare
#undef poulsback_ws_render_local_fits
#undef poulsback_context_operation_prepare
#undef poulsback_context_batch_continue
#undef poulsback_context_split_frame
#undef poulsback_ws_render_idle
#undef poulsback_context_reclaim
#undef poulsback_ws_render_frame_sequence
#undef poulsback_ws_render_open_frame
#undef poulsback_context_operation_commit
#undef poulsback_ws_render_draw_gpu
#undef poulsback_ws_render_retried
#undef poulsback_ws_render_draws
#undef poulsback_vertex_shader_inputs
#undef poulsback_vertex_shader_loop_instructions
#undef poulsback_vertex_shader_loops
#undef poulsback_vertex_shader_name
#undef poulsback_vertex_shader_samplers
#undef poulsback_vertex_shader_constants
#undef poulsback_vertex_shader_local_area
#undef poulsback_vertex_shader_memory_bytes
#undef poulsback_vertex_elements_prepare
#undef poulsback_vertex_elements_emit
#undef poulsback_vertex_elements_release
#undef poulsback_context_framebuffer_ready
#undef poulsback_context_ensure_frame
#undef poulsback_resource_render_create
#undef poulsback_fragment_draw
#undef poulsback_fragment_witness
#undef poulsback_metrics_loop_truncated
#undef poulsback_vertex_shader_tc_input
#undef poulsback_vertex_shader_invariant
#undef poulsback_vertex_shader_flat_inputs
#undef poulsback_vertex_shader_position_input
#undef poulsback_vertex_shader_program_biased
#undef poulsback_sampler_binding_peek
#undef poulsback_context_box_texture
#undef poulsback_context_stride_bias_texture
#undef poulsback_context_container_kept
#undef poulsback_metrics_box
#undef poulsback_context_bias_texture
void fake_buffer_invalidate(struct pipe_context *, struct pipe_resource *);
#define poulsback_resource_buffer_invalidate fake_buffer_invalidate
#include "poulsback_context_state.c"

#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

/* ---- the frame: a stream, the u16 sequence, its GPU draws as their index values ---- */
#define STREAM_VA 0x100000u
#define SEQUENCE_VA 0x8000000u
static uint8_t stream[1u << 20];
static uint32_t stream_used, frame_draws, flushes, stream_cap = UINT32_MAX;
/* the next operations that find no room (cover_draws) */
static unsigned prepare_misses;
static int over_error;
/* what the GPU reads: each draw's index count and bias, its index values one after another */
enum { GOT_DRAWS = 256 };
static struct {
    uint32_t draws, count[GOT_DRAWS], value[1u << 17];
    int32_t bias[GOT_DRAWS];
    float blend[GOT_DRAWS];        /* the context's blend colour (red) when the draw was made */
    uint64_t program[GOT_DRAWS];   /* the vertex program's identity */
    uint32_t constants[GOT_DRAWS]; /* the name of its constants */
    /* the fragment program's identity, its ISPA pass type (8: none) and whether one of its SA
     * words is 1.0 (fold_draws' int uniform is 3) */
    uint64_t fragment[GOT_DRAWS];
    uint8_t pass[GOT_DRAWS];
    bool three[GOT_DRAWS];
    /* the fragment program's PDS reads (its texture_mask) and its instructions */
    uint32_t texture_mask[GOT_DRAWS], instructions[GOT_DRAWS];
    bool cover[GOT_DRAWS]; /* its operation's load had the cover argument */
    /* its operation's draw mask rows (fake_objects_prepare) and whether one of its fragment SA
     * words was WANT_WORD */
    int32_t mask_y0[GOT_DRAWS], mask_y1[GOT_DRAWS];
    bool want[GOT_DRAWS];
    /* job_split_rounded: the job each draw went to (the context's loop-budget splits so far) and
     * its draw mask's columns */
    uint32_t job[GOT_DRAWS];
    int32_t mask_x0[GOT_DRAWS], mask_x1[GOT_DRAWS];
    const struct poulsback_fragment *form[GOT_DRAWS]; /* the program's form (guarded_bands) */
} got;
/* the form that the last fragment bind took, and the coordinates that the last vertex program was
 * linked for */
static const struct poulsback_fragment *bound_form;
static struct sgx535_vertex_tc linked_tc[SGX535_VERTEX_LINK_TCS];
static uint32_t linked_tcs;
static uint32_t want_word;
/* job_split_rounded: the context whose loop-budget splits name each draw's job */
static const struct poulsback_context *budget_ctx;
/* the cover argument of the last operation's load (-1: none began) */
static int load_cover = -1;
/* the box route (box_draws): the fragment units the capture took in the clamp form, the bias the
 * biased program was asked for, whether that link fails, each unit's box texture size (0: none),
 * stride image size (LINEAR, the bias route's, 0: none) and NPOT bias texture size
 * (poulsback_context_bias_texture, captured with the USE map; 0: none), the vertex input each
 * TEXk copies */
static struct {
    uint32_t capture_box, biased_calls, size[SGX535_FS_MAX_SAMPLERS][2];
    uint32_t stride[SGX535_FS_MAX_SAMPLERS][2], npot[SGX535_FS_MAX_SAMPLERS][2];
    uint32_t volume_mip; /* units the capture takes as mip-filtered padded volumes */
    /* period_draws: each unit's container (width 0: none); how often unit 0's was captured, the
     * first capture that finds another form in its place (0: none), and the operations that shared
     * one held */
    struct poulsback_fragment_texture container[8];
    uint32_t captures, lost_at, shared;
    uint32_t metric[POULSBACK_METRICS_BOXES]; /* the units counted */
    struct poulsback_vertex_bias bias;
    bool link_fails;
    uint32_t fail_call; /* the one biased call whose link fails (1 the first), or 0 */
    int input[2];
} box;
static const struct poulsback_context *drawing;
static bool edges_ok; /* box_draws' outlined polygons */
static int32_t element_bias;
/* the index bounds the last element preparation got */
static uint32_t element_low, element_high;
/* the user pointers the last element preparation read its vertex buffers from */
static const void *drawn_user[PB_VERTEX_BUFFERS];
/* the rows the vertex buffers hold: a fetch past them is refused, as the real elements refuse it */
static uint32_t buffer_rows = UINT32_MAX;
/* a fetch that ends at this row fails as a lost device does (-EIO): the context stops */
static uint32_t lost_row = UINT32_MAX;
/* the rows one frame's vertex bytes hold for a copy over a slice's span: a wider span is -E2BIG,
 * as the real elements answer it; a gathered slice copies its own rows (the last ones kept) */
static uint32_t span_rows = UINT32_MAX, gathered, gather_rows[64];
/* the transfers fake_buffer_map left open, as the resource layer lists them, and its answer to a
 * fetch of [FIRST, END) beside them (poulsback_resource_buffer_fetch): served only when every one
 * on the buffer is an unsynchronized write-only map, no whole discard, disjoint from the range */
static struct fake_transfer {
    const struct pipe_resource *resource;
    unsigned usage;
    uint64_t first, end;
} transfer[4];
static unsigned transfers;
static int fetch_spared(const struct pipe_resource *r, uint64_t first, uint64_t end)
{
    const unsigned spared =
        PIPE_MAP_READ | PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_DISCARD_WHOLE_RESOURCE;
    for (unsigned k = 0; k < transfers; k++)
        if (transfer[k].resource == r &&
            ((transfer[k].usage & spared) != (PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED) ||
             (!POULSBACK_RESOURCE_MAP_FLUSHES(transfer[k].usage) && first < transfer[k].end &&
              transfer[k].first < end)))
            return -EBUSY;
    return 0;
}
/* the bytes a borrowing fetch gets (FETCH_DATA, 4096 of them; none when NULL) and the hull of
 * the ranges asked for since the last reset */
static const void *fetch_data;
static uint64_t fetch_first = UINT64_MAX, fetch_end;
int fake_fetch_borrow(struct pipe_resource *r, uint64_t first, uint64_t end, const void **out,
                      size_t *bytes)
{
    *out = fetch_data, *bytes = fetch_data ? 4096u : 0u;
    fetch_first = MIN2(fetch_first, first), fetch_end = MAX2(fetch_end, end);
    return fetch_spared(r, first, end);
}
/* no write counts: a flat draw keeps nothing (test_flat_cache.c has the cache) */
bool fake_buffer_writes(const struct pipe_resource *r, uint64_t *serial, uint32_t *writes)
{
    (void)r, (void)serial, (void)writes;
    return false;
}

int fake_stream(struct poulsback_ws_render *r, uint32_t bytes, uint32_t alignment, void **cpu,
                uint64_t *address, uint32_t *handle)
{
    (void)r;
    stream_used = (stream_used + alignment - 1u) & ~(alignment - 1u);
    CHECK(stream_used + bytes <= sizeof(stream));
    *cpu = stream + stream_used;
    *address = STREAM_VA + stream_used;
    *handle = 7;
    stream_used += bytes;
    return 0;
}
int fake_local(struct poulsback_ws_render *r, enum poulsback_local_stage stage, uint32_t stride,
               uint32_t bytes, uint64_t *address)
{
    uint32_t handle;
    void *cpu;
    (void)stage, (void)stride;
    return fake_stream(r, bytes, 16, &cpu, address, &handle);
}
void fake_sequence(struct poulsback_ws_render *r, uint64_t *address, uint32_t *handle)
{
    (void)r;
    *address = SEQUENCE_VA;
    *handle = 9;
}
int fake_draw_gpu(struct poulsback_ws_render *r, const struct poulsback_frame_shape *shape,
                  const struct poulsback_frame_gpu_draw *g)
{
    (void)r, (void)shape;
    CHECK(got.draws < ARRAY_SIZE(got.count));
    uint32_t base = 0;
    for (uint32_t k = 0; k < got.draws; ++k)
        base += got.count[k];
    CHECK(base + g->count <= ARRAY_SIZE(got.value) && (!g->edges || edges_ok));
    for (uint32_t i = 0; i < g->count; ++i) {
        uint32_t v = 0;
        if (g->index_handle == 9)
            v = (uint32_t)(g->index_address - SEQUENCE_VA) / 2u + i;
        else {
            CHECK(g->index_handle == 7);
            memcpy(&v, stream + (g->index_address - STREAM_VA) + i * (g->index32 ? 4u : 2u),
                   g->index32 ? 4u : 2u);
        }
        got.value[base + i] = v;
    }
    got.blend[got.draws] = drawing ? drawing->blend_color.color[0] : 0.0f;
    const struct poulsback_frame_fragment *f = g->fragment;
    got.fragment[got.draws] = f ? f->id : 0;
    got.form[got.draws] = bound_form;
    got.pass[got.draws] = f ? (uint8_t)(f->isp[0] >> 25 & 7u) : 8u;
    got.three[got.draws] = false;
    got.texture_mask[got.draws] = f ? f->texture_mask : 0;
    got.instructions[got.draws] = f ? f->instruction_count : 0;
    got.want[got.draws] = false;
    got.job[got.draws] = budget_ctx ? budget_ctx->capacity[CAPACITY_LOOP] : 0;
    for (uint32_t k = 0; f && k < f->constant_count; k++) {
        got.three[got.draws] |= f->constants[k] == 0x3f800000u;
        got.want[got.draws] |= want_word && f->constants[k] == want_word;
    }
    got.program[got.draws] = g->program ? g->program->id : 0;
    got.constants[got.draws] = g->constants_serial;
    got.bias[got.draws] = element_bias;
    got.cover[got.draws] = load_cover == 1;
    got.count[got.draws++] = g->count;
    frame_draws++;
    return 0;
}
int fake_prepare(struct poulsback_context *c, const struct poulsback_load_plan *load,
                 const struct poulsback_object_plan *objects,
                 const struct poulsback_frame_prepare *foreground, uint32_t stream_bytes,
                 uint32_t anonymous_bos)
{
    (void)c, (void)load, (void)objects, (void)foreground, (void)anonymous_bos;
    if (prepare_misses) {
        prepare_misses--;
        return -ENOSPC;
    }
    return stream_bytes > stream_cap ? over_error : 0;
}
/* A fake of poulsback_context_batch_continue's two rules a draw's frame meets here: no second
 * boundary in one operation, none for an empty batch. The real one also refuses inside a
 * mipmap pass and ends an empty utility frame, and submits through the frame writer; this
 * fixture checks where gpu_operation asks for the boundary, not the boundary itself. */
int fake_batch_continue(struct poulsback_context *c, unsigned attempt)
{
    if (attempt || !frame_draws)
        return -E2BIG;
    flushes++;
    frame_draws = 0;
    poulsback_context_frame_closed(c);
    return 0;
}
/* the fixture has no writer for another job of the frame; the job's sum goes on */
int fake_split_frame(struct poulsback_context *c)
{
    (void)c;
    return 0;
}
/* the waits for the submitted jobs */
static uint32_t idle_waits;
int fake_idle(struct poulsback_ws_render *r)
{
    (void)r;
    idle_waits++;
    return 0;
}
int fake_reclaim(struct poulsback_context *c)
{
    c->capacity[CAPACITY_RECLAIM]++;
    return 0;
}
uint32_t fake_draws(struct poulsback_ws_render *r)
{
    (void)r;
    return frame_draws;
}
int fake_elements_prepare(struct poulsback_context *c, int32_t bias, uint32_t low, uint32_t high,
                          uint32_t first_vertex, const uint32_t *gather, uint32_t span,
                          uint32_t provoking, uint32_t per, struct poulsback_flat_entry *flat,
                          struct poulsback_vertex_plan *p)
{
    (void)span, (void)provoking, (void)per, (void)flat;
    element_low = low, element_high = high;
    memset(p, 0, sizeof(*p));
    /* the bytes element 0 fetches from its buffer: none an open transfer maps */
    const struct pipe_vertex_element *a = &c->bound[ELEMENTS]->u.ve.element[0];
    const struct pipe_vertex_buffer *vb = &c->vb[a->vertex_buffer_index];
    const uint64_t origin = (uint64_t)vb->buffer_offset + a->src_offset,
                   v = (uint64_t)((int64_t)bias + first_vertex);
    for (unsigned i = 0; i < c->vb_count; i++)
        drawn_user[i] = c->vb[i].is_user_buffer ? c->vb[i].buffer.user : NULL;
    if (c->bound[ELEMENTS]->u.ve.count && !vb->is_user_buffer)
        CHECK(!fetch_spared(vb->buffer.resource, origin + (v + low) * a->src_stride,
                            origin + (v + high) * a->src_stride +
                                ((c->bound[ELEMENTS]->u.ve.bytes[0] + 3u) & ~3u)));
    if ((int64_t)bias + first_vertex + high >= buffer_rows)
        return -EOPNOTSUPP;
    if ((int64_t)bias + first_vertex + high == lost_row)
        return -EIO;
    if (!gather && high - low >= span_rows)
        return -E2BIG;
    if (gather) {
        gathered++;
        memcpy(gather_rows, gather, MIN2(high + 1u, ARRAY_SIZE(gather_rows)) * 4u);
    }
    p->element_count = 1;
    p->element[0].dwords = 4;
    element_bias = bias;
    return 0;
}
/* the rest take no room and do nothing */
int fake_textures_capture(struct poulsback_context *c, mesa_shader_stage stage, uint32_t mask,
                          uint32_t box_units, struct poulsback_fragment_texture *t,
                          const char **refusal, struct poulsback_texture_capture *capture)
{
    (void)c, (void)refusal, (void)capture;
    CHECK(!mask || stage == MESA_SHADER_FRAGMENT);
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
        if (mask >> u & 1u) {
            t[u] = (struct poulsback_fragment_texture){.width = 64, .height = 64, .handle = 5};
            /* an NPOT bias texture's capture takes the USE map (texture()) */
            if (stage == MESA_SHADER_FRAGMENT && box.npot[u][0])
                t[u].form.apron = SGX535_FS_APRON_BIAS;
            if (stage == MESA_SHADER_FRAGMENT && u < 8u && box.container[u].width) {
                t[u] = box.container[u];
                box.captures += u == 0;
                if (box.lost_at && box.captures >= box.lost_at)
                    t[u].form.apron = SGX535_FS_APRON_NONE;
            }
            if (stage == MESA_SHADER_FRAGMENT && box.volume_mip >> u & 1u)
                t[u].form.padded_volume = SGX535_FS_VOLUME_MIP;
        }
    if (stage == MESA_SHADER_FRAGMENT)
        box.capture_box = box_units;
    return 0;
}
int fake_vs_tc_input(const struct poulsback_vertex_shader *vs, uint16_t location)
{
    (void)vs;
    return location == VARYING_SLOT_TEX0 || location == VARYING_SLOT_VAR4 ? box.input[0]
           : location == VARYING_SLOT_TEX1                                ? box.input[1]
                                                                          : -1;
}
void fake_metrics_box(enum poulsback_metrics_box k, uint32_t units, uint32_t vertices)
{
    (void)vertices;
    box.metric[k] += units;
}
/* the unbiased program's USE instructions (straight_line_split) */
static uint32_t plain_instructions;
static unsigned links_refused; /* the next vertex links that are refused */
const struct poulsback_frame_gpu_program *
fake_vs_program_biased(struct poulsback_vertex_shader *vs,
                       const uint8_t components[SGX535_VERTEX_INPUTS],
                       const struct sgx535_vertex_tc *tc, uint32_t tc_count, uint8_t clip_planes,
                       const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS],
                       const struct poulsback_vertex_bias *bias)
{
    static struct poulsback_frame_gpu_program plain = {.id = 1, .uniform = true};
    static const struct poulsback_frame_gpu_program program = {.id = 2};
    (void)vs, (void)components, (void)clip_planes, (void)forms;
    CHECK(tc_count <= ARRAY_SIZE(linked_tc));
    if (tc_count)
        memcpy(linked_tc, tc, tc_count * sizeof(*tc));
    linked_tcs = tc_count;
    plain.instruction_count = plain_instructions;
    if (!bias && links_refused) {
        links_refused--;
        return NULL;
    }
    if (!bias)
        return &plain;
    box.biased_calls++;
    box.bias = *bias;
    return box.link_fails || box.biased_calls == box.fail_call ? NULL : &program;
}
/* no output is the same on every vertex: every varying keeps its own mode */
uint64_t fake_vs_invariant(const struct poulsback_vertex_shader *vs)
{
    (void)vs;
    return 0;
}
/* input I is output VAR(I) unchanged; the mask the last fragment draw took */
static uint64_t drawn_unorm;
/* the words of the program that the last fragment draw gave, 0 instructions: refused */
struct drawn_program {
    uint32_t count, words[2u * SGX535_FS_MAX_INSTRUCTIONS];
};
static struct drawn_program drawn;
uint64_t fake_vs_passed(const struct poulsback_vertex_shader *vs, uint32_t inputs)
{
    (void)vs;
    return (uint64_t)inputs << VARYING_SLOT_VAR0;
}
int fake_binding_peek(struct poulsback_sampler_bank *b, mesa_shader_stage stage, unsigned unit,
                      struct poulsback_sampler_binding *out)
{
    (void)b;
    CHECK(stage == MESA_SHADER_FRAGMENT && unit < SGX535_FS_MAX_SAMPLERS);
    memset(out, 0, sizeof(*out));
    out->texture_slot = unit;
    return 0;
}
bool fake_box_texture(const struct poulsback_sampler_binding *b, uint32_t *width, uint32_t *height)
{
    *width = box.size[b->texture_slot][0], *height = box.size[b->texture_slot][1];
    return *width != 0;
}
bool fake_stride_bias_texture(const struct poulsback_sampler_binding *b, uint32_t *width,
                              uint32_t *height)
{
    *width = box.stride[b->texture_slot][0], *height = box.stride[b->texture_slot][1];
    return *width != 0;
}
const struct poulsback_fragment_texture *
fake_container_kept(const struct poulsback_context *c, const struct poulsback_sampler_binding *b)
{
    (void)c;
    return b->texture_slot < 8u && box.container[b->texture_slot].width
               ? &box.container[b->texture_slot]
               : NULL;
}
bool fake_bias_texture(const struct poulsback_sampler_binding *b, uint32_t *width, uint32_t *height)
{
    *width = box.npot[b->texture_slot][0], *height = box.npot[b->texture_slot][1];
    return *width != 0;
}
bool fake_capture_room(const struct poulsback_context *c, const struct poulsback_texture_capture *t)
{
    (void)c, (void)t;
    return true;
}
int fake_capture_release(struct poulsback_texture_capture *t)
{
    (void)t;
    return 0;
}
int fake_capture_share(struct poulsback_texture_capture *t,
                       const struct poulsback_texture_capture *held)
{
    (void)t, (void)held;
    box.shared++;
    return 0;
}
int fake_load_begin(struct poulsback_context *c, struct poulsback_texture_capture *t, bool cover,
                    struct poulsback_load_plan *load)
{
    (void)c, (void)t;
    load_cover = cover;
    memset(load, 0, sizeof(*load));
    return 0;
}
/* the vertex program's position: input POSITION_INPUT's x and y, z and w POSITION_ZW */
static int position_input = -1;
static float position_zw[2] = {0.0f, 1.0f};
int fake_vs_position_input(const struct poulsback_vertex_shader *vs, float zw[2])
{
    (void)vs;
    zw[0] = position_zw[0], zw[1] = position_zw[1];
    return position_input;
}
uint8_t fake_counter_peek(const struct poulsback_context *c)
{
    (void)c;
    return 0;
}
uint8_t fake_counter(struct poulsback_context *c)
{
    (void)c;
    return 0;
}
int fake_draw_shape(struct poulsback_context *c, bool solid, bool flat, bool faces,
                    const struct poulsback_frame_shape **shape)
{
    static struct poulsback_frame_shape none;
    (void)c, (void)solid, (void)flat, (void)faces;
    *shape = &none;
    return 0;
}
int fake_objects_prepare(struct poulsback_context *c, bool stencil, bool scissor, bool loaded,
                         struct poulsback_object_plan *p)
{
    (void)stencil, (void)scissor, (void)loaded;
    memset(p, 0, sizeof(*p));
    if (got.draws < ARRAY_SIZE(got.mask_y0)) {
        struct sgx535_rect mask;
        poulsback_context_draw_mask(c, &mask);
        got.mask_y0[got.draws] = mask.y0, got.mask_y1[got.draws] = mask.y1;
        got.mask_x0[got.draws] = mask.x0, got.mask_x1[got.draws] = mask.x1;
    }
    return 0;
}
bool fake_local_fits(struct poulsback_ws_render *r, uint32_t vertex, uint32_t fragment)
{
    (void)r, (void)vertex, (void)fragment;
    return true;
}
uint64_t fake_frame_sequence(struct poulsback_ws_render *r)
{
    (void)r;
    return 1;
}
/* as before a frame's first GPU draw: no program here has a memory copy to find again */
uint64_t fake_open_frame(const struct poulsback_ws_render *r)
{
    (void)r;
    return 0;
}
int fake_commit(struct poulsback_context *c, struct poulsback_texture_capture *t,
                const struct poulsback_load_plan *load, const struct poulsback_object_plan *o)
{
    (void)c, (void)t, (void)load, (void)o;
    return 0;
}
void fake_retried(struct poulsback_ws_render *r)
{
    (void)r;
}
uint32_t fake_vs_inputs(const struct poulsback_vertex_shader *vs)
{
    (void)vs;
    return 1;
}
uint32_t fake_vs_zero(const struct poulsback_vertex_shader *vs)
{
    (void)vs;
    return 0;
}
/* the elements the vertex program makes its colours from (open_lists) */
static uint32_t vertex_flat_inputs;
uint32_t fake_vs_flat_inputs(const struct poulsback_vertex_shader *vs)
{
    (void)vs;
    return vertex_flat_inputs;
}
/* the vertex program's loop instructions, and their known bound (0: unknown) (vertex_budget) */
static uint32_t vertex_loop_k, vertex_rounds;
static uint32_t vertex_cap; /* the last draw's */
uint32_t fake_vs_loop(const struct poulsback_vertex_shader *vs)
{
    (void)vs;
    return vertex_loop_k;
}
struct sgx535_loop_draw fake_vs_loops(const struct poulsback_vertex_shader *vs, const void *cb0,
                                      uint32_t bytes, uint64_t vertices, uint64_t least,
                                      bool pixel_loops)
{
    (void)vs;
    const struct sgx535_loop_trips t = {
        .count = 1,
        .known = vertex_rounds != 0,
        .loop[0] = {
            .top = 1, .compare = SGX535_LOOP_GE, .step = 1.0f, .limit = (float)vertex_rounds}};
    return sgx535_loop_draw(&t, cb0, bytes / 4u, vertices, least, SGX535_LOOP_N_OCC,
                            sgx535_loop_vertex_price(vertex_loop_k),
                            sgx535_loop_cap(vertices, vertex_loop_k),
                            pixel_loops ? 0 : sgx535_loop_room(0), pixel_loops);
}
const char *fake_vs_name(const struct poulsback_vertex_shader *vs)
{
    (void)vs;
    return "vertex";
}
uint32_t fake_vs_constants(const struct poulsback_vertex_shader *vs, const void *cb0,
                           uint32_t bytes, uint32_t loop_cap, uint32_t *out, uint32_t *mask_slot)
{
    (void)vs, (void)cb0, (void)bytes;
    vertex_cap = loop_cap;
    out[0] = 0;
    *mask_slot = 0;
    return 1;
}
bool fake_vs_local(const struct poulsback_vertex_shader *vs, struct poulsback_local_area *local)
{
    (void)vs;
    memset(local, 0, sizeof(*local));
    return true;
}
uint32_t fake_vs_memory(const struct poulsback_vertex_shader *vs, uint32_t bytes)
{
    (void)vs, (void)bytes;
    return 0;
}
int fake_elements_emit(struct poulsback_context *c, const struct poulsback_vertex_plan *p,
                       uint64_t sequence, struct poulsback_frame_gpu_draw *g)
{
    (void)c, (void)p, (void)sequence, (void)g;
    return 0;
}
void fake_elements_release(struct poulsback_vertex_plan *p)
{
    (void)p;
}
int fake_framebuffer_ready(struct poulsback_context *c)
{
    (void)c;
    return 0;
}
int fake_ensure_frame(struct poulsback_context *c)
{
    c->frame = true;
    return 0;
}
/* a context's creation ends here, after its flags were taken (context_flags) */
static unsigned render_creates;
int fake_render_create(struct pipe_screen *s, struct poulsback_ws_render **render)
{
    (void)s, (void)render;
    render_creates++;
    return -ENOMEM;
}

/* ---- a context with a real constant-colour fragment program ---- */
static struct pipe_screen screen;
static struct state states[STATE_KINDS];
/* The program's skipped draws named WHY alone. */
static bool skipped_for(const char *why)
{
    const struct poulsback_reasons *r = &states[FS].u.fs.skipped;
    return r->count == 1u && r->hash[0] == _mesa_hash_string(why);
}
/* The bound elements of normalized bytes, as a bind of such elements leaves the context. */
static void byte_elements(struct poulsback_context *c, uint32_t unorm8)
{
    c->bound[ELEMENTS]->u.ve.unorm8 = unorm8;
    keep_vertex_unorm(c);
}
static struct pipe_resource colour_image = {.format = PIPE_FORMAT_B8G8R8A8_UNORM};

static struct poulsback_context *context(nir_shader **nir)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "run");
    nir_store_output(&b, nir_imm_vec4(&b, 1.0f, 0.5f, 0.25f, 1.0f), nir_imm_int(&b, 0),
                     .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal);
    *nir = b.shader;
    struct poulsback_context *c = calloc(1, sizeof(*c));
    CHECK(c);
    c->base.screen = &screen;
    c->fb.width = c->fb.height = 64;
    c->fb.nr_cbufs = 1;
    c->fb.cbufs[0] = (struct pipe_surface){.texture = &colour_image, .format = colour_image.format};
    for (unsigned k = 0; k < STATE_KINDS; k++)
        c->bound[k] = &states[k];
    states[FS].kind = FS;
    states[FS].u.fs.backend = f;
    states[VS].u.vs.gpu = (struct poulsback_vertex_shader *)&states[VS]; /* faked calls only */
    states[BLEND].u.blend.rt[0].colormask = PIPE_MASK_RGBA;
    states[RASTER].u.raster =
        (struct pipe_rasterizer_state){.depth_clip_near = 1, .depth_clip_far = 1};
    states[ELEMENTS].u.ve.count = 1;
    states[ELEMENTS].u.ve.components[0] = 4;
    c->vb_count = 1;
    return c;
}

/* One call drawn: its GPU draws as GOT records them, from an empty frame. */
static void draw_call(struct poulsback_context *c, const struct pipe_draw_info *info,
                      const struct pipe_draw_start_count_bias *draws, unsigned n)
{
    CHECK(gpu_draw(c, info, NULL, draws, n, false) == 1 && !c->refusal && !c->error);
}
static void reset(struct poulsback_context *c)
{
    memset(&got, 0, sizeof(got));
    stream_used = frame_draws = flushes = 0;
    c->user_lone = c->user_rest = 0; /* each case starts with no lone user calls behind it */
    c->call_drawn = false;
    poulsback_context_frame_closed(c);
}
/* The same call with its sub-draws drawn one by one: N_DRAWS GPU draws and the same indices. */
static void same_as_alone(struct poulsback_context *c, const struct pipe_draw_info *info,
                          const struct pipe_draw_start_count_bias *draws, unsigned n,
                          unsigned n_draws)
{
    static uint32_t values[4096];
    uint32_t total = 0;
    for (uint32_t k = 0; k < got.draws; ++k)
        total += got.count[k];
    memcpy(values, got.value, total * sizeof(*values));
    const uint32_t stream_cap_was = stream_cap;
    stream_cap = UINT32_MAX;
    reset(c);
    for (unsigned i = 0; i < n; ++i)
        draw_call(c, info, &draws[i], 1);
    stream_cap = stream_cap_was;
    uint32_t alone = 0;
    for (uint32_t k = 0; k < got.draws; ++k)
        alone += got.count[k];
    CHECK(got.draws == n_draws && alone == total && !memcmp(values, got.value, total * 4u));
}

/* A draw's vertex constants are named by the uniforms' change count where they are the uniforms'
 * alone. */
static void constant_names(struct poulsback_context *c)
{
    float words[4] = {1, 2, 3, 4};
    const struct pipe_constant_buffer b = {.user_buffer = words, .buffer_size = sizeof(words)};
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES};
    const struct pipe_draw_start_count_bias triangle = {.count = 3};
    static struct sgx535_vertex_nir_program p = {
        .constant = {{SGX535_VERTEX_RESERVED}, {SGX535_VERTEX_WORD, 3}, {SGX535_VERTEX_LITERAL}},
        .constant_count = 3};
    CHECK(uniform_constants(&p));
    p.constant[1].kind = SGX535_VERTEX_INTEGER;
    CHECK(uniform_constants(&p));
    for (uint32_t kind = SGX535_VERTEX_CB0_MASK; kind <= SGX535_VERTEX_STATE; kind++) {
        p.constant[1].kind = kind;
        CHECK(!uniform_constants(&p));
    }
    reset(c);
    for (unsigned i = 0; i < 4; i++) { /* words set, sent again, changed in place, sent again */
        words[2] = i < 2 ? 3 : 5;
        constants(&c->base, MESA_SHADER_VERTEX, 0, &b);
        CHECK(!memcmp(c->constant[0].data, words, sizeof(words)));
        draw_call(c, &info, &triangle, 1);
    }
    CHECK(got.constants[0] && got.constants[1] == got.constants[0] &&
          got.constants[2] == got.constants[0] + 1u && got.constants[3] == got.constants[2]);
    constants(&c->base, MESA_SHADER_VERTEX, 0, NULL);
}

/* Two sets of state objects in turn keep their packed state; another set, any other change of the
 * state and a deleted object, whose address a new one may take, do not. */
static void packed_states(void)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    CHECK(c);
    list_inithead(&c->states);
    c->fb.width = c->fb.height = 64;
    c->fb.nr_cbufs = 1;
    c->fb.cbufs[0] = (struct pipe_surface){.texture = &colour_image, .format = colour_image.format};
    void *blend[3];
    for (unsigned i = 0; i < 3; i++) {
        const struct pipe_blend_state b = {.rt[0].colormask = (unsigned char)(PIPE_MASK_RGBA - i)};
        blend[i] = create_blend(&c->base, &b);
    }
    bind_raster(&c->base, create_raster(&c->base, &states[RASTER].u.raster));
    bind_depth(&c->base, create_depth(&c->base, &states[DEPTH].u.depth));
    const struct {
        unsigned blend; /* bound for the step */
        bool colour, delete;
        bool kept;
    } step[] = {{0},
                {1},
                {0, .kept = true},
                {1, .kept = true},
                {2},
                {1, .kept = true},
                {0},
                {1, .kept = true},
                {1, .colour = true},
                {1, .kept = true},
                {1, .delete = true}};
    const struct pipe_blend_color colour = {{0.5f}};
    for (unsigned i = 0; i < ARRAY_SIZE(step); i++) {
        bind_blend(&c->base, blend[step[i].blend]);
        if (step[i].colour)
            blend_color(&c->base, &colour);
        if (step[i].delete)
            delete_blend(&c->base, blend[0]);
        struct poulsback_fragment_state *s =
            (struct poulsback_fragment_state *)poulsback_context_fragment_state(c, false);
        CHECK(s && s->key.colormask == PIPE_MASK_RGBA - step[i].blend);
        CHECK((s->height == 1234u) == step[i].kept);
        s->height = 1234u; /* the mark of a packed state that is taken again */
    }
    bind_blend(&c->base, NULL);
    delete_blend(&c->base, blend[1]);
    delete_blend(&c->base, blend[2]);
    delete_raster(&c->base, c->bound[RASTER]);
    delete_depth(&c->base, c->bound[DEPTH]);
    bind_raster(&c->base, NULL);
    bind_depth(&c->base, NULL);
    CHECK(!c->error && list_is_empty(&c->states));
    free(c);
}

/* ---- the open draw: the draw_vbo calls of one state generation as one call ---- */
/* a pipe hook: it enters through ctx, then changes the bound state */
static void hook(struct poulsback_context *c)
{
    ctx(&c->base)->blend_color.color[0] += 1.0f;
}
static void call(struct poulsback_context *c, enum mesa_prim mode, unsigned start, unsigned count)
{
    const struct pipe_draw_info info = {.mode = mode, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {start, count, 0};
    draw(&c->base, &info, 0, NULL, &d, 1);
    CHECK(!c->error && !c->refusal);
}
static const struct {
    enum mesa_prim mode;
    unsigned start, count;
} calls_d2[6] = {{MESA_PRIM_POLYGON, 0, 4},        {MESA_PRIM_TRIANGLE_FAN, 4, 5},
                 {MESA_PRIM_TRIANGLE_STRIP, 9, 6}, {MESA_PRIM_TRIANGLES, 15, 6},
                 {MESA_PRIM_QUADS, 21, 8},         {MESA_PRIM_POLYGON, 29, 3}};
static void open_draws(struct poulsback_context *c)
{
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->bound[RASTER]->u.raster.line_width = 1.0f;
    /* mixed modes of one class, no hook between: nothing is drawn until the hook, then with the
     * state the calls had, the six in one run */
    reset(c);
    for (unsigned i = 0; i < ARRAY_SIZE(calls_d2); i++)
        call(c, calls_d2[i].mode, calls_d2[i].start, calls_d2[i].count);
    CHECK(!got.draws && c->open.count == 6);
    hook(c);
    CHECK(!c->open.count && got.draws == 1 && got.count[0] == 6u + 9u + 12u + 6u + 12u + 3u &&
          c->run_extra == 5);
    CHECK(got.blend[0] == 0.0f && c->blend_color.color[0] == 1.0f);
    /* the indices the six calls draw alone */
    static uint32_t values[4096];
    const uint32_t total = 27u + 6u + 15u;
    memcpy(values, got.value, total * sizeof(*values));
    reset(c);
    for (unsigned i = 0; i < ARRAY_SIZE(calls_d2); i++) {
        const struct pipe_draw_info info = {.mode = calls_d2[i].mode, .instance_count = 1};
        const struct pipe_draw_start_count_bias d = {calls_d2[i].start, calls_d2[i].count, 0};
        draw_call(c, &info, &d, 1);
    }
    CHECK(got.draws == 6 && !memcmp(values, got.value, total * 4u));

    /* another primitive class draws the open draw first; so does a hook, and a call from a user
     * pointer whose element has no stride (no row to copy, open_user) is drawn at once */
    reset(c);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    call(c, MESA_PRIM_LINES, 4, 4);
    CHECK(got.draws == 1 && c->open.count == 1);
    ctx(&c->base)->vb[0].is_user_buffer = true;
    CHECK(got.draws == 2 && !c->open.count);
    call(c, MESA_PRIM_LINES, 8, 4);
    CHECK(got.draws == 3 && !c->open.count);
    ctx(&c->base)->vb[0].is_user_buffer = false;

    /* an empty call of the same state joins the open draw; on a wide drawable whose stage
     * followed the open draw's vertices (narrowed) it joins nothing: the open draw is drawn */
    reset(c);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    call(c, MESA_PRIM_POLYGON, 4, 0);
    CHECK(!got.draws && c->open.count == 1);
    reset(c);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    c->wide.active = c->wide.narrowed = true;
    call(c, MESA_PRIM_POLYGON, 4, 0);
    CHECK(got.draws == 1 && !c->open.count);
    c->wide.active = c->wide.narrowed = false;

    /* POULSBACK_OPEN_DRAWS sub-draws at most: the next call draws them (runs of
     * POULSBACK_MERGE_PARTS) and opens again */
    reset(c);
    for (unsigned i = 0; i <= POULSBACK_OPEN_DRAWS; i++)
        call(c, MESA_PRIM_POLYGON, 4u * i, 4);
    CHECK(got.draws == POULSBACK_OPEN_DRAWS / POULSBACK_MERGE_PARTS && c->open.count == 1);
    hook(c);

    /* the frame's sub-draw bound holds across calls: a run of four calls that would pass it ends
     * the batch first */
    reset(c);
    frame_draws = POULSBACK_FRAME_WINDOW_DRAWS - 2u;
    for (unsigned i = 0; i < 4; i++)
        call(c, MESA_PRIM_POLYGON, 4u * i, 4);
    hook(c);
    CHECK(flushes == 1 && got.draws == 1 && frame_draws == 1 && c->run_extra == 3);

    /* a state change that misses ctx (a hook that does not end the generation) under an open
     * draw stops a self-check build at the next call */
    if (POULSBACK_SELFCHECK) {
        fflush(stdout);
        fflush(stderr);
        const pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            reset(c);
            call(c, MESA_PRIM_POLYGON, 0, 4);
            c->blend_color.color[0] += 1.0f;
            call(c, MESA_PRIM_POLYGON, 4, 4);
            _exit(0);
        }
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGABRT);
    }
    drawing = NULL;
}

/* Mesa sends state again between calls that changes nothing, and its immediate-mode vertices at
 * the next offset of the same buffer: an unchanged view, sampler, constant, stencil reference or
 * sample mask call and a vertex-buffer call that moves every buffer by the same whole number of
 * vertices keep the open calls; the calls after the move start that much later and draw what they
 * draw alone. Any other such call draws the open calls first, and the latest offsets are bound
 * once the open calls are drawn, refused or dropped. */
static struct pipe_resource vbo[2] = {{.screen = &screen, .target = PIPE_BUFFER},
                                      {.screen = &screen, .target = PIPE_BUFFER}};
static void bind_vb(struct poulsback_context *c, unsigned n, unsigned resource, unsigned offset,
                    bool user)
{
    struct pipe_vertex_buffer v[2] = {0};
    for (unsigned i = 0; i < n; i++) {
        v[i].is_user_buffer = user;
        if (user)
            v[i].buffer.user = vbo;
        else
            v[i].buffer.resource = &vbo[resource];
        v[i].buffer_offset = offset;
    }
    vertex_buffers(&c->base, n, v);
    CHECK(!c->error);
}
/* one polygon call opened: after ACT, the open call was drawn (and nothing else) or kept */
static void opened(struct poulsback_context *c)
{
    /* the harness's state is checked once: a changed serial takes that answer again */
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    reset(c);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    CHECK(!got.draws && c->open.count == 1);
}
#define ENDED(c) CHECK(got.draws == 1 && !(c)->open.count && !(c)->open.shift && !(c)->error)
#define STILL_OPEN(c) CHECK(!got.draws && (c)->open.count == 1 && !(c)->error)
static void open_rebinds(struct poulsback_context *c)
{
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->bound[RASTER]->u.raster.line_width = 1.0f;
    struct pipe_vertex_element *e = &c->bound[ELEMENTS]->u.ve.element[0];
    const struct pipe_vertex_element element_was = *e;
    e->vertex_buffer_index = 0, e->src_stride = 16;
    for (unsigned i = 0; i < 2; i++)
        pipe_reference_init(&vbo[i].reference, 100);
    CHECK(!poulsback_sampler_bank_create(&c->base, &c->samplers));
    bind_vb(c, 1, 0, 0, false);
    CHECK(vbo[0].reference.count == 101 && c->vb[0].buffer_offset == 0);

    /* moved by 4 then 3 vertices: one open draw of the opening binding, the calls at 0, 4 and 7,
     * the same indices as those three alone; then the latest offset is bound */
    reset(c);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    bind_vb(c, 1, 0, 64, false);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    bind_vb(c, 1, 0, 64, false); /* not moved: kept, no shift */
    bind_vb(c, 1, 0, 112, false);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    CHECK(!got.draws && c->open.count == 3 && c->open.shift == 7 && c->vb[0].buffer_offset == 0 &&
          c->open.draw[1].start == 4 && c->open.draw[2].start == 7 &&
          vbo[0].reference.count == 101);
    hook(c);
    CHECK(got.draws == 1 && !c->open.count && !c->open.shift && c->vb[0].buffer_offset == 112 &&
          vbo[0].reference.count == 101);
    {
        const struct pipe_draw_info polygon = {.mode = MESA_PRIM_POLYGON, .instance_count = 1};
        const struct pipe_draw_start_count_bias alone[3] = {{0, 4, 0}, {4, 4, 0}, {7, 4, 0}};
        same_as_alone(c, &polygon, alone, 3, 3);
    }
    bind_vb(c, 1, 0, 0, false);

    /* unchanged state calls keep the open call: views, samplers, constants, stencil, mask */
    struct pipe_sampler_view templ = {.target = PIPE_TEXTURE_3D, .format = colour_image.format};
    struct pipe_sampler_view *view = NULL, *empty[1] = {NULL};
    static struct pipe_resource texture = {
        .screen = &screen, .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
    pipe_reference_init(&texture.reference, 100);
    CHECK(!poulsback_sampler_view_create(c->samplers, &texture, &templ, &view) && view);
    const struct pipe_sampler_state sampler = {.min_img_filter = PIPE_TEX_FILTER_NEAREST};
    void *state = NULL, *none[1] = {NULL};
    CHECK(!poulsback_sampler_state_create(c->samplers, &sampler, &state) && state);
    static uint32_t bytes[4] = {1, 2, 3, 4};
    const struct pipe_constant_buffer cb = {.user_buffer = bytes, .buffer_size = sizeof(bytes)};
    opened(c);
    set_sampler_views(&c->base, MESA_SHADER_FRAGMENT, 0, 1, 0, empty);
    bind_samplers(&c->base, MESA_SHADER_FRAGMENT, 0, 1, none);
    stencil_ref(&c->base, c->stencil_ref);
    sample_mask(&c->base, c->sample_mask);
    STILL_OPEN(c);
    /* a view, a sampler or constants that change it draw the open call first */
    set_sampler_views(&c->base, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
    ENDED(c);
    opened(c);
    set_sampler_views(&c->base, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
    STILL_OPEN(c);
    set_sampler_views(&c->base, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL); /* a trailing slot held */
    ENDED(c);
    opened(c);
    bind_samplers(&c->base, MESA_SHADER_FRAGMENT, 0, 1, &state);
    ENDED(c);
    opened(c);
    bind_samplers(&c->base, MESA_SHADER_FRAGMENT, 0, 1, &state);
    STILL_OPEN(c);
    constants(&c->base, MESA_SHADER_FRAGMENT, 0, &cb);
    ENDED(c);
    opened(c);
    constants(&c->base, MESA_SHADER_FRAGMENT, 0, &cb);
    STILL_OPEN(c);
    bytes[3] = 5;
    constants(&c->base, MESA_SHADER_FRAGMENT, 0, &cb);
    ENDED(c);
    opened(c);
    struct pipe_stencil_ref ref = c->stencil_ref;
    ref.ref_value[0] ^= 1u;
    stencil_ref(&c->base, ref);
    ENDED(c);
    opened(c);
    sample_mask(&c->base, c->sample_mask ^ 2u); /* a higher bit: sample 0 still drawn */
    ENDED(c);
    sample_mask(&c->base, c->sample_mask ^ 2u);
    bind_samplers(&c->base, MESA_SHADER_FRAGMENT, 0, 1, none);
    set_sampler_views(&c->base, MESA_SHADER_FRAGMENT, 0, 1, 0, empty);
    constants(&c->base, MESA_SHADER_FRAGMENT, 0, NULL);

    /* vertex-buffer calls that end the open call: another buffer, an offset of no whole vertex,
     * offsets moved back, a user pointer, another count; each binds what it names */
    opened(c);
    bind_vb(c, 1, 1, 0, false);
    ENDED(c);
    CHECK(c->vb[0].buffer.resource == &vbo[1] && vbo[1].reference.count == 101 &&
          vbo[0].reference.count == 100);
    bind_vb(c, 1, 0, 32, false);
    opened(c);
    bind_vb(c, 1, 0, 40, false);
    ENDED(c);
    CHECK(c->vb[0].buffer_offset == 40);
    opened(c);
    bind_vb(c, 1, 0, 24, false);
    ENDED(c);
    CHECK(c->vb[0].buffer_offset == 24);
    opened(c);
    bind_vb(c, 1, 0, 40, true);
    ENDED(c);
    CHECK(c->vb[0].is_user_buffer && vbo[0].reference.count == 100);
    bind_vb(c, 1, 0, 0, false);
    opened(c);
    bind_vb(c, 2, 0, 0, false);
    ENDED(c);
    CHECK(c->vb_count == 2);
    bind_vb(c, 1, 0, 0, false);
    /* a moved binding after a backwards move on top of an earlier shift ends it as well, and the
     * offset bound is the call's, not the shifted one's */
    opened(c);
    bind_vb(c, 1, 0, 64, false);
    STILL_OPEN(c);
    bind_vb(c, 1, 0, 48, false);
    ENDED(c);
    CHECK(c->vb[0].buffer_offset == 48);
    bind_vb(c, 1, 0, 0, false);
    /* a buffer read per vertex by one element and as one row by another: a move would shift the
     * one and not the other, so it ends them */
    c->bound[ELEMENTS]->u.ve.count = 2;
    c->bound[ELEMENTS]->u.ve.element[1] = *e;
    c->bound[ELEMENTS]->u.ve.element[1].src_stride = 0;
    c->bound[ELEMENTS]->u.ve.components[1] = c->bound[ELEMENTS]->u.ve.components[0];
    opened(c);
    bind_vb(c, 1, 0, 16, false);
    ENDED(c);
    c->bound[ELEMENTS]->u.ve.count = 1;
    bind_vb(c, 1, 0, 0, false);

    /* the absorbed offsets are bound whatever becomes of the open calls: drawn with a refused
     * sub-draw (the shifted call fetches past the buffer), or dropped by an error */
    buffer_rows = 8;
    states[FS].u.fs.skipped.count = 0;
    reset(c);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    bind_vb(c, 1, 0, 64, false);
    call(c, MESA_PRIM_POLYGON, 0, 4); /* rows 4..7 */
    bind_vb(c, 1, 0, 128, false);
    call(c, MESA_PRIM_POLYGON, 0, 4); /* rows 8..11 of 8: skipped */
    hook(c);
    CHECK(got.draws == 2 && got.count[0] == 6 && got.count[1] == 6 && !c->error && !c->refusal &&
          states[FS].u.fs.skipped.count && c->vb[0].buffer_offset == 128 && !c->open.shift);
    buffer_rows = UINT32_MAX;
    bind_vb(c, 1, 0, 0, false);
    reset(c);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    bind_vb(c, 1, 0, 32, false);
    c->error = -EIO;
    poulsback_context_draw_close(c);
    CHECK(!got.draws && !c->open.count && c->vb[0].buffer_offset == 32);
    c->error = 0;

    /* a call the summed shift would take past 32 bits draws the open calls first (stride 1) */
    e->src_stride = 1;
    bind_vb(c, 1, 0, 0, false);
    reset(c);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    bind_vb(c, 1, 0, UINT_MAX - 2u, false);
    CHECK(c->open.count == 1 && c->open.shift == UINT_MAX - 2u);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    CHECK(got.draws == 1 && c->open.count == 1 && !c->open.shift &&
          c->vb[0].buffer_offset == UINT_MAX - 2u);
    hook(c);
    e->src_stride = 16;

    vertex_buffers(&c->base, 0, NULL);
    CHECK(vbo[0].reference.count == 100 && vbo[1].reference.count == 100);
    CHECK(view->reference.count == 1);
    view->reference.count = 0; /* the caller's last reference, as st's destroy hands it */
    CHECK(!poulsback_sampler_view_destroy(&c->base, view));
    CHECK(!poulsback_sampler_state_delete(c->samplers, state));
    CHECK(!poulsback_sampler_bank_close(c->samplers) &&
          !poulsback_sampler_bank_destroy(c->samplers));
    c->samplers = NULL;
    *e = element_was;
    c->vb_count = 1;
    drawing = NULL;
}

/* An open draw's sub-draws are several GL calls': one the GPU path refuses, or has no room for
 * after its reclaim and split, is skipped and named as that call alone would be, and the calls
 * before and after it are drawn with the indices they draw alone. One whose error stops the
 * context ends the open draw. One call of several sub-draws is that many calls once it opened
 * or joined; drawn directly it ends at its first refusal. */
/* Calls whose vertices are user pointers (Mesa's client arrays): each call's rows, from its
 * lowest to its highest vertex, and its indices into them are copied when it is made, so a
 * user-pointer call of each state rebinding joins the open draw; it is drawn at the hook as one
 * indexed call from the copies, whose rows are the rows the calls read. The opening binding stays
 * bound while it is open, the latest one after. Rows past the u16 indices' reach, a buffer binding
 * or another primitive class draw the open calls first; a robust context draws at once. */
static void user_vb(struct poulsback_context *c, const void *rows)
{
    const struct pipe_vertex_buffer v = {.is_user_buffer = true, .buffer.user = rows};
    vertex_buffers(&c->base, 1, &v);
    CHECK(!c->error);
}
static void user_call(struct poulsback_context *c, unsigned size, const void *indices,
                      unsigned start, unsigned count, int bias)
{
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                        .instance_count = 1,
                                        .index_size = (uint8_t)size,
                                        .has_user_indices = size != 0,
                                        .index.user = indices};
    const struct pipe_draw_start_count_bias d = {start, count, bias};
    draw(&c->base, &info, 0, NULL, &d, 1);
    CHECK(!c->error && !c->refusal);
}
/* every index the GPU got names a copied row equal to the source row the call's own index named */
static void rows_match(const struct poulsback_context *c, uint32_t at, uint32_t n,
                       const float (*src)[4], const uint32_t *source_rows)
{
    for (uint32_t i = 0; i < n; i++)
        CHECK(!memcmp(c->open.row[0] + (size_t)got.value[at + i] * 16u, src[source_rows[i]], 16u));
}
static void open_user(struct poulsback_context *c)
{
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->bound[RASTER]->u.raster.line_width = 1.0f;
    struct pipe_vertex_element *e = &c->bound[ELEMENTS]->u.ve.element[0];
    const struct pipe_vertex_element element_was = *e;
    *e = (struct pipe_vertex_element){.src_stride = 16, .vertex_buffer_index = 0};
    c->bound[ELEMENTS]->u.ve.bytes[0] = 16;
    static float a[8][4], b[8][4];
    for (unsigned i = 0; i < 8; i++)
        for (unsigned k = 0; k < 4; k++)
            a[i][k] = (float)(10 * i + k), b[i][k] = (float)(100 + 10 * i + k);
    static const uint16_t quad[6] = {0, 1, 2, 2, 1, 3}, tail[3] = {1, 2, 3};

    /* two indexed calls and an array call, each from its own pointer: one GPU draw at the hook,
     * its rows the rows each call read; a write after a call returns is not drawn */
    reset(c);
    user_vb(c, a);
    user_call(c, 2, quad, 0, 6, 0);
    user_vb(c, b);
    user_call(c, 2, tail, 0, 3, 0);
    user_call(c, 0, NULL, 5, 3, 0);
    CHECK(!got.draws && c->open.count == 3 && c->open.user && c->open.rows == 4u + 3u + 3u &&
          c->vb[0].buffer.user == (const void *)a);
    b[1][0] = -1.0f; /* after the call that read it: the copy keeps 110 */
    hook(c);
    /* drawn from the copies, the caller's pointer bound again after */
    CHECK(got.draws == 1 && got.count[0] == 12 && !c->open.count && !c->open.user &&
          drawn_user[0] == c->open.row[0] && c->vb[0].buffer.user == (const void *)b);
    static const uint32_t merged[12] = {0, 1, 2, 2, 1, 3, 4, 5, 6, 7, 8, 9};
    CHECK(!memcmp(got.value, merged, sizeof(merged)));
    b[1][0] = 110.0f;
    static const uint32_t from_a[6] = {0, 1, 2, 2, 1, 3}, from_b[6] = {1, 2, 3, 5, 6, 7};
    rows_match(c, 0, 6, a, from_a);
    rows_match(c, 6, 6, b, from_b);

    /* an index bias moves the rows read: the copy starts at the lowest biased vertex */
    reset(c);
    user_vb(c, a);
    user_call(c, 2, tail, 0, 3, 2);
    hook(c);
    static const uint32_t biased_rows[3] = {3, 4, 5};
    CHECK(got.draws == 1 && got.count[0] == 3 && got.value[0] == 0 && got.value[2] == 2);
    rows_match(c, 0, 3, a, biased_rows);

    /* a buffer binding ends the open calls; so does another primitive class */
    reset(c);
    user_vb(c, a);
    user_call(c, 2, quad, 0, 6, 0);
    CHECK(!got.draws && c->open.user);
    bind_vb(c, 1, 0, 0, false);
    CHECK(got.draws == 1 && !c->open.count && !c->vb[0].is_user_buffer);
    user_vb(c, a);
    reset(c);
    user_call(c, 2, quad, 0, 6, 0);
    const struct pipe_draw_info lines = {.mode = MESA_PRIM_LINES, .instance_count = 1};
    const struct pipe_draw_start_count_bias two = {0, 2, 0};
    draw(&c->base, &lines, 0, NULL, &two, 1);
    CHECK(got.draws == 1 && c->open.count == 1 && c->open.user);
    hook(c);
    CHECK(got.draws == 2 && !c->open.count);

    /* rows 64 MiB apart, 65 of which span 4 GiB: drawn at once, each from its own place */
    c->bound[ELEMENTS]->u.ve.element[0].src_stride = 1u << 26;
    static const struct pipe_draw_info points = {.mode = MESA_PRIM_POINTS, .instance_count = 1};
    static struct pipe_draw_start_count_bias apart[65];
    for (unsigned i = 0; i < ARRAY_SIZE(apart); i++)
        apart[i].count = 1;
    reset(c);
    user_vb(c, a);
    draw(&c->base, &points, 0, NULL, apart, ARRAY_SIZE(apart));
    CHECK(got.draws && !c->open.count && !c->open.user && !c->error && !c->refusal);
    c->bound[ELEMENTS]->u.ve.element[0].src_stride = 16;

    /* rows past the u16 indices' reach draw the open calls first and open again */
    /* calls of 4,096 rows (64 KiB copies, the most one call copies) join up to the rows limit;
     * the next one opens again; a call of more rows is drawn at once from the user's rows */
    static float big[POULSBACK_OPEN_ROWS][4];
    const unsigned chunk = POULSBACK_OPEN_CALL_BYTES / 16u;
    reset(c);
    user_vb(c, big);
    for (unsigned i = 0; i < POULSBACK_OPEN_ROWS / chunk; i++)
        user_call(c, 0, NULL, 0, chunk, 0);
    CHECK(!got.draws && c->open.rows == POULSBACK_OPEN_ROWS);
    user_call(c, 0, NULL, 0, chunk, 0);
    /* the sixteen drawn (array sub-draws go alone: 4,095 vertices of triangles each) */
    uint32_t drawn = 0;
    for (uint32_t k = 0; k < got.draws; k++)
        drawn += got.count[k];
    CHECK(got.draws == POULSBACK_OPEN_ROWS / chunk && drawn == (chunk / 3u * 3u) * got.draws &&
          c->open.count == 1 && c->open.rows == chunk);
    const uint32_t before = got.draws;
    user_call(c, 0, NULL, 0, chunk + 1u, 0);
    CHECK(got.draws == before + 2u && !c->open.count && !c->open.user);

    /* a sparse call (two indices 1,000 rows apart) is drawn at once, not copied */
    static const uint16_t sparse[3] = {0, 1000, 500};
    reset(c);
    user_vb(c, big);
    user_call(c, 2, sparse, 0, 3, 0);
    CHECK(got.draws == 1 && !c->open.count && !c->open.user && c->open.rows == 0);

    /* elements spanning more than their stride (overlapping rows) are drawn at once */
    c->bound[ELEMENTS]->u.ve.bytes[0] = 20;
    reset(c);
    user_vb(c, a);
    user_call(c, 2, quad, 0, 6, 0);
    CHECK(got.draws == 1 && !c->open.count && !c->open.user);
    c->bound[ELEMENTS]->u.ve.bytes[0] = 16;

    /* indices that are no pointer (a no-error context) never open: nothing is read from them */
    const struct pipe_draw_info no_indices = {.mode = MESA_PRIM_TRIANGLES,
                                              .instance_count = 1,
                                              .index_size = 2,
                                              .has_user_indices = true};
    reset(c);
    user_vb(c, a);
    draw(&c->base, &no_indices, 0, NULL, &(const struct pipe_draw_start_count_bias){0, 6, 0}, 1);
    CHECK(!c->open.count && !c->open.user);
    c->error = 0, c->refusal = NULL;

    /* two buffers of their own strides, an element away from its row's start, a buffer offset,
     * and one call of two sub-draws with byte indices and a bias: each buffer's rows copied from
     * its own stride and offsets */
    {
        struct pipe_vertex_element *e1 = &c->bound[ELEMENTS]->u.ve.element[1];
        const struct pipe_vertex_element e1_was = *e1;
        const unsigned count_was = c->bound[ELEMENTS]->u.ve.count;
        const uint32_t bytes1_was = c->bound[ELEMENTS]->u.ve.bytes[1];
        *e = (struct pipe_vertex_element){
            .src_offset = 4, .src_stride = 12, .vertex_buffer_index = 0};
        *e1 = (struct pipe_vertex_element){.src_stride = 8, .vertex_buffer_index = 1};
        c->bound[ELEMENTS]->u.ve.bytes[0] = 8, c->bound[ELEMENTS]->u.ve.bytes[1] = 4;
        c->bound[ELEMENTS]->u.ve.count = 2;
        static uint8_t p0[24 + 6 * 12], p1[6 * 8];
        for (unsigned i = 0; i < sizeof(p0); i++)
            p0[i] = (uint8_t)(i * 7u + 1u);
        for (unsigned i = 0; i < sizeof(p1); i++)
            p1[i] = (uint8_t)(i * 13u + 5u);
        const struct pipe_vertex_buffer two[2] = {
            {.is_user_buffer = true, .buffer_offset = 24, .buffer.user = p0},
            {.is_user_buffer = true, .buffer.user = p1}};
        static const uint8_t bytes_ix[6] = {0, 1, 2, 2, 3, 4};
        const struct pipe_draw_info u8 = {.mode = MESA_PRIM_TRIANGLES,
                                          .instance_count = 1,
                                          .index_size = 1,
                                          .has_user_indices = true,
                                          .index.user = bytes_ix};
        const struct pipe_draw_start_count_bias pair[2] = {{0, 3, 0}, {3, 3, 1}};
        reset(c);
        vertex_buffers(&c->base, 2, two);
        draw(&c->base, &u8, 0, NULL, pair, 2);
        CHECK(!c->error && !got.draws && c->open.count == 2 && c->open.rows == 6);
        hook(c);
        static const uint32_t six_rows[6] = {0, 1, 2, 3, 4, 5};
        CHECK(got.draws == 1 && got.count[0] == 6 &&
              !memcmp(got.value, six_rows, sizeof(six_rows)) && drawn_user[0] == c->open.row[0] &&
              drawn_user[1] == c->open.row[1]);
        for (unsigned r = 0; r < 6; r++)
            CHECK(!memcmp(c->open.row[0] + r * 12u + 4u, p0 + 24u + r * 12u + 4u, 8u) &&
                  !memcmp(c->open.row[1] + r * 8u, p1 + r * 8u, 4u));
        *e1 = e1_was;
        c->bound[ELEMENTS]->u.ve.count = count_was;
        *e = (struct pipe_vertex_element){.src_stride = 16, .vertex_buffer_index = 0};
        c->bound[ELEMENTS]->u.ve.bytes[0] = 16, c->bound[ELEMENTS]->u.ve.bytes[1] = bytes1_was;
    }

    /* lone calls (poulscube: one call a frame): after POULSBACK_USER_LONE user open draws of one
     * call each, the next POULSBACK_USER_REST calls are drawn at once, not copied, then opening is
     * tried again; a draw that merged two calls clears the count */
    reset(c);
    user_vb(c, a);
    for (unsigned i = 0; i + 1u < POULSBACK_USER_LONE; i++) {
        memset(&got, 0, sizeof(got));
        user_call(c, 2, quad, 0, 6, 0);
        CHECK(c->open.count == 1);
        hook(c);
    }
    user_call(c, 2, quad, 0, 6, 0);
    user_call(c, 2, tail, 0, 3, 0); /* two calls merged: the count starts again */
    hook(c);
    CHECK(c->user_lone == 0 && !c->user_rest);
    for (unsigned i = 0; i < POULSBACK_USER_LONE; i++) {
        memset(&got, 0, sizeof(got));
        user_call(c, 2, quad, 0, 6, 0);
        CHECK(c->open.count == 1);
        hook(c);
    }
    CHECK(c->user_rest == POULSBACK_USER_REST);
    for (unsigned i = 0; i < POULSBACK_USER_REST; i++) {
        memset(&got, 0, sizeof(got));
        user_call(c, 2, quad, 0, 6, 0);
        CHECK(!c->open.count && !c->open.user && got.draws == 1);
        hook(c); /* poulscube: a state change or a frame between its calls */
        poulsback_context_frame_closed(c);
    }
    user_call(c, 2, quad, 0, 6, 0);
    CHECK(c->open.count == 1 && c->open.user && !c->user_rest);
    hook(c);
    /* a mergeable burst after lone calls: the second skipped call on the same state in one frame
     * ends the skip and opens, so the rest of the burst joins it (the retry above was lone 1) */
    for (unsigned i = 0; i + 1u < POULSBACK_USER_LONE; i++) {
        user_call(c, 2, quad, 0, 6, 0);
        hook(c);
    }
    CHECK(c->user_rest == POULSBACK_USER_REST);
    poulsback_context_frame_closed(c);
    {
        const uint32_t vb_before = (uint32_t)(uintptr_t)c->vb[0].buffer.user;
        memset(&got, 0, sizeof(got));
        user_call(c, 2, quad, 0, 6, 0); /* skipped: drawn at once, the binding unchanged */
        CHECK(!c->open.count && got.draws == 1 && c->user_rest == POULSBACK_USER_REST - 1u);
        CHECK((uint32_t)(uintptr_t)c->vb[0].buffer.user == vb_before);
        user_call(c, 2, quad, 0, 6, 0); /* same state, same frame: would have joined */
        CHECK(c->open.count == 1 && c->open.user && !c->user_rest && !c->user_lone);
        user_call(c, 2, tail, 0, 3, 0);
        CHECK(c->open.user && c->open.calls == 2);
        hook(c);
    }

    /* drawn at once: a robust context */
    c->robust_access = true;
    reset(c);
    user_call(c, 2, quad, 0, 6, 0);
    CHECK(got.draws == 1 && !c->open.count && !c->open.user);
    c->robust_access = false;

    bind_vb(c, 1, 0, 0, false);
    *e = element_was;
    c->bound[ELEMENTS]->u.ve.bytes[0] = 0;
    drawing = NULL;
}
/* Calls whose vertices are in buffers and whose indices are the application's own: the indices are
 * copied when a call is made, moved by its bias and by the vertices its binding moved, so the open
 * calls are drawn at the hook as one indexed call of the opening binding, each naming the vertices
 * it names alone. The rows the GPU reads in place may lie anywhere: calls far apart are one run,
 * unless the CPU would copy the span. */
static void open_indexed(struct poulsback_context *c)
{
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->bound[RASTER]->u.raster.line_width = 1.0f;
    struct state *ve = c->bound[ELEMENTS];
    const struct state elements_was = *ve;
    ve->u.ve.count = 1, ve->u.ve.bytes[0] = 12;
    ve->u.ve.element[0] = (struct pipe_vertex_element){.src_stride = 16};
    bind_vb(c, 1, 0, 0, false);
    static const uint8_t bytes[3] = {9, 7, 8};
    static const uint32_t words[4] = {77, 2, 1, 0};

    /* 16-bit, 8-bit and 32-bit indices, a start, a bias and a binding moved by 5 vertices, far
     * apart: one GPU draw; a write after a call returns is not drawn */
    uint16_t far[6] = {0, 1, 2, 2, 1, 3};
    reset(c);
    user_call(c, 2, far, 0, 6, 0);
    far[0] = 60;
    user_call(c, 1, bytes, 0, 3, 40000);
    bind_vb(c, 1, 0, 80, false);
    user_call(c, 4, words, 1, 3, 10);
    CHECK(!got.draws && c->open.count == 3 && c->open.indexed && !c->open.user &&
          c->open.shift == 5 && c->open.bounds[1].low == 40007 && c->open.bounds[1].high == 40009 &&
          c->open.hull[0][0] == 0 && c->open.hull[0][1] == 40009u * 16u + 12u &&
          c->open.indices == 12);
    hook(c);
    static const uint32_t named[12] = {0, 1, 2, 2, 1, 3, 40009, 40007, 40008, 17, 16, 15};
    CHECK(got.draws == 1 && got.count[0] == 12 && !memcmp(got.value, named, sizeof(named)) &&
          element_low == 0 && element_high == 40009 && !element_bias && !c->open.count &&
          !c->open.indexed && c->vb[0].buffer_offset == 80);
    bind_vb(c, 1, 0, 0, false);

    /* the same calls where the CPU copies the rows: the far one goes alone. A user pointer beside
     * the buffer keeps the calls from waiting at all. */
    static const struct {
        unsigned stride, offset, bytes;
    } copied[] = {{18, 0, 12}, {16, 2, 12}, {16, 0, 6}};
    for (unsigned i = 0; i < ARRAY_SIZE(copied); i++) {
        ve->u.ve.element[0].src_stride = copied[i].stride;
        ve->u.ve.element[0].src_offset = copied[i].offset;
        ve->u.ve.bytes[0] = copied[i].bytes;
        reset(c);
        user_call(c, 4, words, 1, 3, 0);
        user_call(c, 4, words, 1, 3, 3);
        user_call(c, 4, words, 1, 3, 500);
        hook(c);
        CHECK(got.draws == 2 && got.count[0] == 6 && got.value[3] == 5 && got.count[1] == 3 &&
              got.value[6] == 502);
    }
    ve->u.ve.element[0] = (struct pipe_vertex_element){.src_stride = 16};
    ve->u.ve.bytes[0] = 12;
    /* five strides: more than the vertex fetch holds, so the rows are copied */
    ve->u.ve.count = 5;
    for (unsigned i = 0; i < 5; i++) {
        ve->u.ve.element[i] = (struct pipe_vertex_element){.src_stride = (uint16_t)(16 + 4 * i)};
        ve->u.ve.bytes[i] = 12;
    }
    CHECK(!poulsback_vertex_rows_in_place(c));
    ve->u.ve.count = 4;
    CHECK(poulsback_vertex_rows_in_place(c));
    ve->u.ve.count = 1;

    /* one call's lists apart: short ones are a run, one that the GPU reads where it lies and that is
     * too long to copy stays alone, first or later; a bad one leaves those before it drawn */
    {
        const struct pipe_draw_info arrays = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
        const unsigned most = POULSBACK_OPEN_SEQUENCE / 3u * 3u;
        const struct pipe_draw_start_count_bias lists[4] = {
            {0, most, 0}, {5000, 3, 0}, {9000, most + 3u, 0}, {20000, 3, 0}};
        const struct pipe_draw_start_count_bias front[2] = {{0, most + 3u, 0}, {5000, 3, 0}};
        reset(c);
        CHECK(gpu_draw(c, &arrays, NULL, lists, 4, false) == 1);
        CHECK(got.draws == 3 && got.count[0] == most + 3u && got.count[1] == most + 3u &&
              got.count[2] == 3);
        reset(c);
        CHECK(gpu_draw(c, &arrays, NULL, front, 2, false) == 1 && got.draws == 2);
        const struct pipe_draw_start_count_bias bad[3] = {{0, 3, 0}, {300, 3, 0}, {600, 3, 0}};
        buffer_rows = 500;
        reset(c);
        CHECK(gpu_draw(c, &arrays, NULL, bad, 3, false) == -EOPNOTSUPP && got.draws == 2 &&
              got.value[3] == 300);
        buffer_rows = UINT32_MAX;
        c->refusal = NULL;
        /* the same of lists in an index buffer, which the GPU reads itself */
        for (unsigned i = 0; i < 2; i++) {
            struct poulsback_index_plan parts[POULSBACK_MERGE_PARTS],
                run = {.parts = parts, .spread = true},
                small = {.direct = true, .size = 2, .count = POULSBACK_OPEN_SEQUENCE, .high = 9},
                large = {.direct = true,
                         .size = 2,
                         .count = POULSBACK_OPEN_SEQUENCE + 1u,
                         .low = 900,
                         .high = 999};
            CHECK(poulsback_vertex_indices_join(&run, i ? &large : &small));
            CHECK(!poulsback_vertex_indices_join(&run, i ? &small : &large) && !run.apart);
            large.count--;
            CHECK(i || (poulsback_vertex_indices_join(&run, &large) && run.apart));
        }
    }

    /* a vertex past 16 bits or before the first is drawn at once, with its own bias; one that comes
     * later draws the open calls first */
    reset(c);
    user_call(c, 4, words, 1, 3, 65534);
    CHECK(got.draws == 1 && !c->open.count && !c->open.indexed && got.bias[0] == 65534);
    reset(c);
    user_call(c, 4, words, 1, 3, 65533);
    CHECK(!got.draws && c->open.count == 1 && c->open.bounds[0].high == 65535);
    user_call(c, 4, words, 1, 3, 65534);
    CHECK(got.draws == 2 && !c->open.count);

    /* copies that turn out not to fit rest, too, after as many */
    static const uint16_t rising[3] = {0, 1, 3};
    reset(c);
    for (unsigned i = 0; i < POULSBACK_USER_LONE; i++) {
        CHECK(!c->user_rest);
        user_call(c, 2, rising, 0, 3, 65533);
    }
    CHECK(c->user_rest == POULSBACK_USER_REST && got.draws == POULSBACK_USER_LONE);
    /* one whose first vertex is past the end is not even copied */
    reset(c);
    c->open.index[0] = 4711;
    static const uint32_t past[3] = {65536, 65537, 65538};
    user_call(c, 4, past, 0, 3, 0);
    user_call(c, 4, words, 1, 3, 65534);
    user_call(c, 4, words, 1, 3, -3);
    CHECK(got.draws == 3 && c->open.index[0] == 4711 && c->user_lone == 3);

    /* arrays do not join them nor they arrays: each opens anew */
    reset(c);
    user_call(c, 4, words, 1, 3, 0);
    user_call(c, 0, NULL, 0, 3, 0);
    CHECK(got.draws == 1 && c->open.count == 1 && !c->open.indexed);
    user_call(c, 4, words, 1, 3, 0);
    CHECK(got.draws == 2 && c->open.count == 1 && c->open.indexed);
    hook(c);
    CHECK(got.draws == 3);

    /* a transfer open on bytes only the joining call reads: it does not join */
    reset(c);
    user_call(c, 4, words, 1, 3, 0);
    transfer[0] = (struct fake_transfer){&vbo[0], PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED,
                                         100u * 16u, 101u * 16u};
    transfers = 1;
    CHECK(!open_widen(c, 100, 102) && c->open.hull[0][1] == 2u * 16u + 12u);
    transfers = 0;
    CHECK(open_widen(c, 100, 102) && c->open.hull[0][1] == 102u * 16u + 12u);
    hook(c);

    /* indices from a buffer, none at all, and a robust context: drawn at once */
    const struct pipe_draw_info none = {.mode = MESA_PRIM_TRIANGLES,
                                        .instance_count = 1,
                                        .index_size = 2,
                                        .has_user_indices = true};
    reset(c);
    draw(&c->base, &none, 0, NULL, &(const struct pipe_draw_start_count_bias){0, 6, 0}, 1);
    CHECK(!c->open.count && !c->open.indexed);
    c->error = 0, c->refusal = NULL;
    c->robust_access = true;
    reset(c);
    user_call(c, 4, words, 1, 3, 0);
    CHECK(got.draws == 1 && !c->open.count && !c->open.indexed);
    c->robust_access = false;

    /* lone calls rest as those of user pointers do */
    reset(c);
    for (unsigned i = 0; i < POULSBACK_USER_LONE; i++) {
        CHECK(!c->user_rest);
        user_call(c, 4, words, 1, 3, 0);
        CHECK(c->open.indexed);
        hook(c);
    }
    CHECK(c->user_rest == POULSBACK_USER_REST);
    user_call(c, 4, words, 1, 3, 0);
    CHECK(!c->open.count && c->user_rest == POULSBACK_USER_REST - 1u);
    user_call(c, 4, words, 1, 3, 0); /* would have joined it */
    CHECK(c->open.indexed && !c->user_rest);
    hook(c);

    *ve = elements_was;
    drawing = NULL;
}
/* index I of a list of SIZE-byte indices at AT, which has no alignment */
static uint32_t index_of(const uint8_t *at, unsigned size, unsigned i)
{
    uint32_t v = 0;
    for (unsigned b = 0; b < size; b++)
        v |= (uint32_t)at[(size_t)i * size + b] << 8u * b;
    return v;
}
/* poulsback_index_bounds and poulsback_index_take against a byte-wise scan: every size, lengths
 * around the compiler's vector steps and at every misalignment, each extreme at each place, values
 * from 2^31 on. */
static void index_scan(void)
{
    static uint8_t list[4u * 40u + 16u];
    static const uint32_t edge[] = {0,      1,          0x7f,       0x80,      0x7fff,
                                    0x8000, 0x7fffffff, 0x80000000, UINT32_MAX};
    uint32_t low, high, random = 1;
    for (unsigned size = 1; size <= 4u; size *= 2u)
        for (unsigned count = 1; count <= 40u; count++)
            for (unsigned at = 0; at < 16u; at++) {
                for (unsigned i = 0; i < sizeof(list); i++)
                    list[i] = (uint8_t)((random = random * 1103515245u + 12345u) >> 16u);
                for (unsigned place = 0; place <= count; place++) {
                    /* the list as it is, then one more extreme written into it each time */
                    if (place)
                        memcpy(list + at + (size_t)(place - 1u) * size,
                               &edge[(place + at) % ARRAY_SIZE(edge)], size);
                    uint32_t lo = UINT32_MAX, hi = 0;
                    for (unsigned i = 0; i < count; i++) {
                        const uint32_t v = index_of(list + at, size, i);
                        lo = v < lo ? v : lo, hi = v > hi ? v : hi;
                    }
                    poulsback_index_bounds(list + at, size, count, &low, &high);
                    CHECK(low == lo && high == hi);
                    /* the copy: the same bounds, and nothing written beside it */
                    uint16_t out[8 + 40 + 1];
                    const unsigned to = 1u + at / 2u % 8u;
                    out[to - 1u] = out[to + count] = 0xa55a;
                    poulsback_index_take(out + to, list + at, size, count, &low, &high);
                    CHECK(low == lo && high == hi);
                    CHECK(out[to - 1u] == 0xa55a && out[to + count] == 0xa55a);
                    for (unsigned i = 0; i < count; i++)
                        CHECK(out[to + i] == (uint16_t)index_of(list + at, size, i));
                }
            }
}
/* poulsback_index_take while another thread writes one index of the list: the range is that of the
 * value OUT has. One of the three values fits 16 bits; the low halves of the others differ. The
 * other indices are 20,000 to 20,010. */
static const uint32_t raced[3] = {30000, 70000, 80000};
static uint32_t race_list[37];
static bool race_over;
static void *race_writer(void *unused)
{
    for (unsigned i = 0; !__atomic_load_n(&race_over, __ATOMIC_RELAXED); i++)
        __atomic_store_n(&race_list[17], raced[i % ARRAY_SIZE(raced)], __ATOMIC_RELAXED);
    return unused;
}
static void index_race(void)
{
    for (unsigned i = 0; i < ARRAY_SIZE(race_list); i++)
        race_list[i] = 20000u + i % 11u;
    race_list[17] = raced[0];
    pthread_t writer;
    CHECK(!pthread_create(&writer, NULL, race_writer, NULL));
    for (unsigned round = 0; round < 200000; round++) {
        uint16_t out[ARRAY_SIZE(race_list)];
        uint32_t low, high;
        poulsback_index_take(out, race_list, 4, ARRAY_SIZE(race_list), &low, &high);
        unsigned k = 0;
        while (k < ARRAY_SIZE(raced) && out[17] != (uint16_t)raced[k])
            k++;
        CHECK(k < ARRAY_SIZE(raced));
        /* a wide index that the first loop did not see as one counts as its low half */
        const uint32_t whole = raced[k], half = (uint16_t)raced[k];
        CHECK((low == 20000u && high == whole) ||
              (low == MIN2(20000u, half) && high == MAX2(20010u, half)));
    }
    __atomic_store_n(&race_over, true, __ATOMIC_RELAXED);
    CHECK(!pthread_join(writer, NULL));
}
/* The bounds an open draw keeps of a call's indices reach the vertex plan and are those of the
 * indices drawn; the range an application states with its call is never taken. */
static void open_bounds(struct poulsback_context *c)
{
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    struct pipe_vertex_element *e = &c->bound[ELEMENTS]->u.ve.element[0];
    const struct pipe_vertex_element element_was = *e;
    *e = (struct pipe_vertex_element){.src_stride = 16, .vertex_buffer_index = 0};
    c->bound[ELEMENTS]->u.ve.bytes[0] = 16;
    static float rows[64][4];
    for (unsigned i = 0; i < 64; i++)
        for (unsigned k = 0; k < 4; k++)
            rows[i][k] = (float)(10 * i + k);
    static const uint8_t vertex[11] = {7, 5, 9, 6, 6, 8, 5, 7, 12, 30, 4};
    static uint8_t list[4 * 11 + 4];

    /* each size, unaligned, lengths of 0 to 11; 32-bit indices from 2^31 on whose bias brings them
     * back. A tail of no triangle is copied and not drawn: its indices (30 and 4) widen no draw. */
    for (unsigned size = 1; size <= 4u; size *= 2u)
        for (unsigned at = 0; at < size; at++)
            for (unsigned n = 0; n <= ARRAY_SIZE(vertex); n++) {
                const uint32_t base = size == 4u ? 0x80000000u : 0u;
                for (unsigned i = 0; i < ARRAY_SIZE(vertex); i++) {
                    const uint32_t v = base + vertex[i];
                    memcpy(list + at + (size_t)i * size, &v, size);
                }
                reset(c);
                user_vb(c, rows);
                element_low = element_high = UINT32_MAX;
                user_call(c, size, list + at, 0, n, size == 4u ? INT32_MIN : 0);
                CHECK(!got.draws && c->open.count == (n != 0));
                hook(c);
                CHECK(!c->error && !c->refusal && got.draws == (n >= 3u));
                if (n < 3u)
                    continue;
                uint32_t from[12], copied = UINT32_MAX, lo = UINT32_MAX, hi = 0;
                for (unsigned i = 0; i < n; i++)
                    copied = MIN2(copied, vertex[i]);
                for (unsigned i = 0; i < n / 3u * 3u; i++) {
                    from[i] = vertex[i];
                    lo = MIN2(lo, vertex[i] - copied), hi = MAX2(hi, vertex[i] - copied);
                }
                CHECK(got.count[0] == n / 3u * 3u);
                rows_match(c, 0, got.count[0], rows, from);
                CHECK(element_low == lo && element_high == hi);
            }

    /* a stated range that is wrong, or past every row: drawn at once and in an open draw */
    static const uint16_t words[6] = {3, 4, 5, 5, 4, 6};
    static const uint32_t stated[3][2] = {{0, 0}, {5, 4}, {1000000, UINT32_MAX}};
    static const uint32_t from_words[6] = {3, 4, 5, 5, 4, 6};
    const struct pipe_draw_start_count_bias six = {0, 6, 0};
    for (unsigned k = 0; k < ARRAY_SIZE(stated); k++) {
        const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                            .instance_count = 1,
                                            .index_size = 2,
                                            .has_user_indices = true,
                                            .index_bounds_valid = true,
                                            .min_index = stated[k][0],
                                            .max_index = stated[k][1],
                                            .index.user = words};
        reset(c);
        user_vb(c, rows);
        draw(&c->base, &info, 0, NULL, &six, 1);
        CHECK(!c->error && c->open.count == 1 && c->open.rows == 4u);
        hook(c);
        CHECK(got.draws == 1 && got.count[0] == 6 && element_low == 0 && element_high == 3);
        rows_match(c, 0, 6, rows, from_words);
        reset(c);
        draw_call(c, &info, &six, 1);
        CHECK(got.draws == 1 && element_low == 3 && element_high == 6);
    }

    /* two calls: each sub-draw has its own bounds, in the run's too */
    reset(c);
    user_vb(c, rows);
    user_call(c, 2, words, 0, 6, 0);
    user_call(c, 2, words, 0, 3, 7);
    CHECK(c->open.bounds[0].low == 0 && c->open.bounds[0].high == 3 && c->open.bounds[1].low == 4 &&
          c->open.bounds[1].high == 6);
    hook(c);
    CHECK(got.draws == 1 && got.count[0] == 9 && element_low == 0 && element_high == 6);

    /* bounds that are not those of the indices stop a self-check build */
    if (POULSBACK_SELFCHECK) {
        fflush(stdout);
        fflush(stderr);
        const pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            reset(c);
            user_call(c, 2, words, 0, 6, 0);
            c->open.bounds[0].high++;
            hook(c);
            _exit(0);
        }
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGABRT);
    }
    bind_vb(c, 1, 0, 0, false);
    *e = element_was;
    c->bound[ELEMENTS]->u.ve.bytes[0] = 0;
    drawing = NULL;
}
/* user_add against a plain reading of what it is to do: random calls of every index size whose list
 * ends at the last byte before an unmapped page, at every alignment. Counts of 0 and up, biases,
 * the values that restart a primitive (here they are indices), ranges past 16 bits, and calls that
 * are refused, which leave the open draw as it was. */
static void user_copies(struct poulsback_context *c)
{
    enum { ROWS = 1 << 17, LIST = 1 << 16 };
    static struct {
        int64_t low, high;
    } want[POULSBACK_OPEN_DRAWS];
    static uint16_t index[4096];
    const long page = sysconf(_SC_PAGESIZE);
    uint8_t *const list = mmap(NULL, (size_t)(LIST + page), PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint32_t (*const rows)[4] = malloc(ROWS * sizeof(*rows));
    CHECK(list != MAP_FAILED && rows && !mprotect(list + LIST, (size_t)page, PROT_NONE));
    for (unsigned i = 0; i < ROWS; i++)
        for (unsigned k = 0; k < 4; k++)
            rows[i][k] = 4u * i + k;
    struct pipe_vertex_element *e = &c->bound[ELEMENTS]->u.ve.element[0];
    const struct pipe_vertex_element element_was = *e;
    *e = (struct pipe_vertex_element){.src_stride = 16, .vertex_buffer_index = 0};
    c->bound[ELEMENTS]->u.ve.bytes[0] = 16;
    reset(c);
    user_vb(c, rows);
    struct poulsback_open_draw *o = &c->open;
    memcpy(o->latest, c->vb, sizeof(o->latest));
    unsigned taken = 0, refused = 0, wide = 0;
    uint32_t random = 1;
#define RANDOM(n) ((random = random * 1103515245u + 12345u) >> 12u) % (n)
    for (unsigned round = 0; round < 6000; round++) {
        o->count = o->rows = o->indices = 0;
        for (unsigned calls = 1u + RANDOM(3u); calls; calls--) {
            const unsigned size = 1u << RANDOM(3u), n = 1u + RANDOM(4u), slack = RANDOM(size);
            const uint32_t top = size == 1 ? 0xffu : size == 2 ? 0xffffu : 0x7ffffff0u;
            /* values from BASE on: at 0, in the middle, across 65,536 or up to the largest: of 32
             * bits, the largest that a bias brings back to the rows */
            const uint32_t reach = 1u + RANDOM(size == 1 ? 40u : 90u);
            const uint32_t place = RANDOM(4u);
            const uint32_t base = !place        ? 0
                                  : place == 1u ? top - reach + 1u
                                  : place == 2u ? top / 2u
                                  : size == 4u  ? 0xffffu - reach / 2u
                                                : top / 3u;
            struct pipe_draw_start_count_bias d[4];
            unsigned total = 0;
            for (unsigned i = 0; i < n; i++) {
                const unsigned gap = RANDOM(3u), count = RANDOM(5u) ? RANDOM(70u) : 0;
                /* the lowest vertex: from -2 on, so a few calls name one before the first */
                const int64_t before = RANDOM(20u) ? 0 : 2;
                const int64_t to = (int64_t)(RANDOM(1000u)) - before;
                d[i] = (struct pipe_draw_start_count_bias){total + gap, count,
                                                           (int)(uint32_t)(to - (int64_t)base)};
                total += gap + count;
            }
            uint8_t *const at = list + LIST - slack - (size_t)total * size;
            for (unsigned i = 0; i < total; i++) {
                /* one in 2,000 lies 65,536 on: a range that 16 bits do not hold */
                uint32_t v = base + RANDOM(reach);
                if (size == 4u && place != 1u && !(RANDOM(2000u)))
                    v += 65536u, wide++;
                memcpy(at + (size_t)i * size, &v, size);
            }
            const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                                .instance_count = 1,
                                                .index_size = (uint8_t)size,
                                                .has_user_indices = true,
                                                .index.user = at};
            unsigned count = o->count, vertices = o->rows, indices = o->indices;
            const unsigned was[3] = {count, vertices, indices};
            bool joins = true;
            for (unsigned i = 0; joins && i < n; i++) {
                if (!d[i].count)
                    continue;
                int64_t low = INT64_MAX, high = INT64_MIN;
                for (unsigned q = 0; q < d[i].count; q++) {
                    const int64_t v = (int64_t)index_of(at, size, d[i].start + q) + d[i].index_bias;
                    low = MIN2(low, v), high = MAX2(high, v);
                }
                const int64_t own = high - low + 1;
                joins = low >= 0 && own <= 4 * (int64_t)d[i].count + 32;
                if (!joins)
                    break;
                for (unsigned q = 0; q < d[i].count; q++)
                    index[indices + q] = (uint16_t)(vertices + index_of(at, size, d[i].start + q) +
                                                    d[i].index_bias - low);
                want[count].low = low, want[count].high = high;
                count++, vertices += (unsigned)own, indices += d[i].count;
            }
            CHECK(user_add(c, &info, d, n) == joins);
            if (!joins) {
                CHECK(o->count == was[0] && o->rows == was[1] && o->indices == was[2]);
                refused++;
                continue;
            }
            CHECK(o->count == count && o->rows == vertices && o->indices == indices);
            taken++;
        }
        CHECK(!memcmp(o->index, index, o->indices * sizeof(index[0])) || !o->indices);
        unsigned row = 0;
        for (unsigned i = 0; i < o->count; i++) {
            const unsigned own = (unsigned)(want[i].high - want[i].low + 1);
            CHECK(o->bounds[i].low == row && o->bounds[i].high == row + own - 1u);
            CHECK(!memcmp(o->row[0] + (size_t)row * 16u, rows[want[i].low], (size_t)own * 16u));
            row += own;
        }
    }
#undef RANDOM
    CHECK(taken > 5000u && refused > 200u && wide > 20u);
    /* as many indices as may wait, and one more */
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                        .instance_count = 1,
                                        .index_size = 1,
                                        .has_user_indices = true,
                                        .index.user = list};
    const struct pipe_draw_start_count_bias most = {0, LIST, 0}, one = {0, 1, 0};
    o->count = o->rows = o->indices = 0;
    memset(list, 1, LIST);
    for (unsigned i = LIST; i <= POULSBACK_OPEN_INDICES; i += LIST)
        CHECK(user_add(c, &info, &most, 1) && o->indices == i);
    CHECK(o->indices == POULSBACK_OPEN_INDICES && !user_add(c, &info, &one, 1) &&
          o->indices == POULSBACK_OPEN_INDICES);
    o->count = o->rows = o->indices = 0;
    bind_vb(c, 1, 0, 0, false);
    *e = element_was;
    c->bound[ELEMENTS]->u.ve.bytes[0] = 0;
    free(rows);
    CHECK(!munmap(list, (size_t)(LIST + page)));
}
static void open_refusals(struct poulsback_context *c)
{
    static uint32_t values[4096];
    const char *const fetch = "a vertex fetch beyond its buffer";
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->bound[RASTER]->u.raster.line_width = 1.0f;
    /* the second call fetches rows 60..67 of 64 and goes alone: the third is drawn after it */
    const struct pipe_draw_info polygon = {.mode = MESA_PRIM_POLYGON, .instance_count = 1},
                                fan = {.mode = MESA_PRIM_TRIANGLE_FAN, .instance_count = 1},
                                triangles = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias apart[3] = {{0, 4, 0}, {60, 8, 0}, {4, 4, 0}};
    buffer_rows = 64;
    reset(c);
    states[FS].u.fs.skipped.count = 0;
    for (unsigned i = 0; i < 3; i++)
        draw(&c->base, &polygon, 0, NULL, &apart[i], 1);
    CHECK(!got.draws && c->open.count == 3);
    hook(c);
    CHECK(got.draws == 2 && got.count[0] == 6 && got.count[1] == 6);
    CHECK(!c->error && !c->refusal && !c->open.count && skipped_for(fetch));
    memcpy(values, got.value, 12 * sizeof(*values));
    reset(c);
    draw_call(c, &polygon, &apart[0], 1);
    CHECK(gpu_draw(c, &polygon, NULL, &apart[1], 1, false) == -EOPNOTSUPP && !got.count[1]);
    c->refusal = NULL;
    draw_call(c, &polygon, &apart[2], 1);
    CHECK(got.draws == 2 && !memcmp(values, got.value, 12 * sizeof(*values)));

    /* three calls one index list takes (rows 0..11 of 10): the refused run goes as its
     * sub-draws, the first and third drawn, the second skipped */
    const struct pipe_draw_start_count_bias dense[3] = {{0, 4, 0}, {4, 8, 0}, {0, 4, 0}};
    buffer_rows = 10;
    reset(c);
    states[FS].u.fs.skipped.count = 0;
    draw(&c->base, &polygon, 0, NULL, &dense[0], 1);
    draw(&c->base, &polygon, 0, NULL, &dense[1], 1);
    draw(&c->base, &fan, 0, NULL, &dense[2], 1);
    CHECK(!got.draws && c->open.count == 3);
    hook(c);
    CHECK(got.draws == 2 && got.count[0] == 6 && got.count[1] == 6);
    CHECK(!c->error && !c->refusal && skipped_for(fetch));
    memcpy(values, got.value, 12 * sizeof(*values));
    reset(c);
    draw_call(c, &polygon, &dense[0], 1);
    draw_call(c, &fan, &dense[2], 1);
    CHECK(got.draws == 2 && !memcmp(values, got.value, 12 * sizeof(*values)));
    /* one call of the same sub-draws is one run, refused whole */
    reset(c);
    CHECK(gpu_draw(c, &polygon, NULL, dense, 3, false) == -EOPNOTSUPP && !got.draws);
    c->refusal = NULL;
    /* the same call through draw() opens: its sub-draws are three calls there (sub_draw_passed) */
    reset(c);
    states[FS].u.fs.skipped.count = 0;
    draw(&c->base, &polygon, 0, NULL, dense, 3);
    CHECK(!got.draws && c->open.count == 3);
    hook(c);
    CHECK(got.draws == 2 && got.count[0] == 6 && got.count[1] == 6 && !c->error && !c->refusal &&
          skipped_for(fetch));
    buffer_rows = UINT32_MAX;

    /* a polygon whose single triangles find no stream room, between two calls of triangles that
     * take the shared sequence: skipped and counted, the triangles drawn */
    const struct pipe_draw_start_count_bias room[3] = {{0, 6, 0}, {6, 5, 0}, {11, 6, 0}};
    const unsigned skips = c->capacity[CAPACITY_SKIP];
    stream_cap = 4;
    over_error = -ENOSPC;
    reset(c);
    states[FS].u.fs.skipped.count = 0;
    draw(&c->base, &triangles, 0, NULL, &room[0], 1);
    draw(&c->base, &polygon, 0, NULL, &room[1], 1);
    draw(&c->base, &triangles, 0, NULL, &room[2], 1);
    CHECK(!got.draws && c->open.count == 3);
    hook(c);
    stream_cap = UINT32_MAX;
    CHECK(got.draws == 2 && got.count[0] == 6 && got.count[1] == 6 && got.value[0] == 0 &&
          got.value[6] == 11);
    CHECK(!c->error && !c->refusal && c->capacity[CAPACITY_SKIP] == skips + 1u &&
          skipped_for("no room after reclaim and split"));
    states[FS].u.fs.skipped.count = 0;

    /* an error that stops the context is no refusal: the second call's fetch fails with -EIO,
     * the open draw ends there with the first call drawn and the third not */
    lost_row = 67;
    const uint32_t bytes_was = c->bound[ELEMENTS]->u.ve.bytes[0];
    c->bound[ELEMENTS]->u.ve.bytes[0] = 6; /* rows that are copied: calls apart are no run */
    reset(c);
    for (unsigned i = 0; i < 3; i++)
        draw(&c->base, &polygon, 0, NULL, &apart[i], 1);
    CHECK(!got.draws && c->open.count == 3 && !c->error);
    hook(c);
    CHECK(got.draws == 1 && got.count[0] == 6);
    for (unsigned i = 0; i < 6; i++) /* the first call's rows */
        CHECK(got.value[i] < 4);
    CHECK(c->error == -EIO && !c->open.count && !states[FS].u.fs.skipped.count);
    lost_row = UINT32_MAX;
    c->bound[ELEMENTS]->u.ve.bytes[0] = bytes_was;
    c->error = 0;
    c->refusal = NULL;
    drawing = NULL;
}

/* draw()'s answers to a call's arguments, each over an open call: an indirect call and one that
 * is instanced or of no list primitive are skipped and named after the open call is drawn, a
 * call of no vertex is nothing and leaves the open call open when it is plain arrays, and a
 * sub-draw that ends past 32 bits stops the context. */
/* A line loop whose closing line spans more rows than a frame's vertex bytes copy: the split
 * slices before it are drawn from the stream, the slice holding it gathers its own rows through
 * the sequence (single_draw), and nothing is skipped (piglit long-line-loop). */
static void gathered_slices(struct poulsback_context *c)
{
    const struct pipe_draw_info loop = {.mode = MESA_PRIM_LINE_LOOP};
    const struct pipe_draw_start_count_bias rows = {0, 40, 0};
    const unsigned skips = c->capacity[CAPACITY_SKIP];
    span_rows = 24;
    gathered = 0;
    reset(c);
    draw_call(c, &loop, &rows, 1);
    span_rows = UINT32_MAX;
    /* 80 line indices in two slices of 40: lines 0-19 (rows 0-20) and 20-39 with (39, 0) */
    CHECK(got.draws == 2 && got.count[0] == 40 && got.count[1] == 40 && gathered == 1);
    for (uint32_t i = 0; i < 40; i++)
        CHECK(got.value[i] == (i + 1u) / 2u && got.value[40u + i] == i);
    CHECK(gather_rows[0] == 20 && gather_rows[37] == 39 && gather_rows[38] == 39 &&
          gather_rows[39] == 0 && c->capacity[CAPACITY_SKIP] == skips);
}

static void argument_outcomes(struct poulsback_context *c)
{
    static const struct pipe_draw_indirect_info indirect;
    const char *const shape = "instancing, or a primitive other than points, lines or triangles";
    const struct pipe_draw_start_count_bias d = {4, 4, 0}, none = {8, 0, 0},
                                            past = {UINT_MAX, 2, 0};
    const struct pipe_draw_info polygon = {.mode = MESA_PRIM_POLYGON, .instance_count = 1};
    struct pipe_draw_info shapes[4] = {polygon, polygon, polygon, polygon};
    shapes[0].instance_count = 2;
    shapes[1].start_instance = 1;
    shapes[2].index_size = 3;
    shapes[3].mode = MESA_PRIM_LINES_ADJACENCY;
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->bound[RASTER]->u.raster.line_width = 1.0f;
    for (unsigned k = 0; k < 6; k++) {
        reset(c);
        states[FS].u.fs.skipped.count = 0;
        call(c, MESA_PRIM_POLYGON, 0, 4);
        CHECK(!got.draws && c->open.count == 1);
        if (k < 2)
            draw(&c->base, &polygon, 0, k ? NULL : &indirect, k ? NULL : &d, 1);
        else
            draw(&c->base, &shapes[k - 2], 0, NULL, &d, 1);
        CHECK(got.draws == 1 && got.count[0] == 6 && !c->open.count && !c->error &&
              skipped_for(k < 2 ? "an indirect draw" : shape));
    }
    /* no vertex: the open call stays open after plain arrays, and neither an instanced call
     * without vertices nor a call without instances is refused */
    reset(c);
    states[FS].u.fs.skipped.count = 0;
    call(c, MESA_PRIM_POLYGON, 0, 4);
    draw(&c->base, &polygon, 0, NULL, &none, 1);
    CHECK(!got.draws && c->open.count == 1);
    draw(&c->base, &shapes[0], 0, NULL, &none, 1);
    shapes[0].instance_count = 0;
    draw(&c->base, &shapes[0], 0, NULL, &d, 1);
    hook(c);
    CHECK(got.draws == 1 && got.count[0] == 6 && !states[FS].u.fs.skipped.count && !c->refusal &&
          !c->error);
    /* past 32 bits: the open call is drawn, then the context stops */
    reset(c);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    draw(&c->base, &polygon, 0, NULL, &past, 1);
    CHECK(got.draws == 1 && !c->open.count && c->error == -EINVAL);
    c->error = 0;
    drawing = NULL;
}

static struct {
    unsigned count;
    enum util_debug_type type;
    char text[160];
} message;
static void take_message(void *data, unsigned *id, enum util_debug_type type, const char *fmt,
                         va_list args)
{
    CHECK(data == &message && id);
    message.count++, message.type = type;
    vsnprintf(message.text, sizeof(message.text), fmt, args);
}
/* GL's debug output (set_debug_callback), whose type CONFORMANCE is no GL error to its reader: the
 * first skipped draw or blit of each reason sends one message naming it, however often it repeats
 * and whichever program draws; a drawn call sends none, nor does a context without a callback or
 * one whose callback is taken away; a callback set again hears only of new reasons; and a context
 * sends at most 16. */
static void debug_messages(struct poulsback_context *c)
{
    static const struct pipe_draw_indirect_info indirect;
    static struct poulsback_context hooks;
    const struct util_debug_callback cb = {.debug_message = take_message, .data = &message};
    const struct pipe_draw_start_count_bias d = {4, 4, 0};
    const struct pipe_draw_info polygon = {.mode = MESA_PRIM_POLYGON, .instance_count = 1};
    struct pipe_draw_info instanced = polygon;
    instanced.instance_count = 2;
    poulsback_context_state_init(&hooks);
    CHECK(hooks.base.set_debug_callback);
    if (!hooks.base.set_debug_callback)
        return;
    c->base.set_debug_callback = hooks.base.set_debug_callback;
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    reset(c);
    draw(&c->base, &polygon, 0, &indirect, NULL, 1);
    CHECK(!message.count);
    c->base.set_debug_callback(&c->base, &cb);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    hook(c);
    CHECK(got.draws == 1 && !message.count);
    for (unsigned k = 0; k < 3; k++) {
        states[FS].u.fs.skipped.count = 0; /* another program */
        draw(&c->base, &polygon, 0, &indirect, NULL, 1);
        CHECK(message.count == 1 && message.type == UTIL_DEBUG_TYPE_CONFORMANCE &&
              !strcmp(message.text, "draw skipped: an indirect draw"));
    }
    c->base.set_debug_callback(&c->base, NULL);
    draw(&c->base, &instanced, 0, NULL, &d, 1);
    CHECK(message.count == 1);
    c->base.set_debug_callback(&c->base, &cb);
    draw(&c->base, &polygon, 0, &indirect, NULL, 1);
    CHECK(message.count == 1);
    draw(&c->base, &instanced, 0, NULL, &d, 1);
    CHECK(message.count == 2 && strstr(message.text, "draw skipped: instancing"));
    for (unsigned k = 0; k < 2; k++) {
        hooks.base.blit(&c->base, NULL);
        CHECK(message.count == 3 && message.type == UTIL_DEBUG_TYPE_CONFORMANCE &&
              !strcmp(message.text, "blit skipped: a blit neither util_blitter nor the CPU takes"));
    }
    for (unsigned k = 0; k < 40; k++) {
        char why[16];
        snprintf(why, sizeof(why), "reason %u", k % 20);
        c->refusal = why;
        poulsback_context_outcome(c, -EOPNOTSUPP, POULSBACK_METRICS_DRAW);
    }
    CHECK(message.count == 16 && !strcmp(message.text, "draw skipped: reason 12") && !c->error);
    c->base.set_debug_callback(&c->base, NULL);
    c->refusal = NULL;
    states[FS].u.fs.skipped.count = 0;
    drawing = NULL;
}

/* The context flags poulsback_context_create takes: robust buffer access (the screen's reset
 * query lets dri pass it), alone and with debug and lose-context-on-reset, goes on to make the
 * render (the fake's refusal ends the creation there); a flag it does not know is refused
 * before anything is made, with robust access too. */
static void context_flags(void)
{
    struct pipe_screen s = {0};
    CHECK(!poulsback_fence_screen_init(&s));
    render_creates = 0;
    CHECK(!poulsback_context_create(&s, NULL, 0) && errno == ENOMEM && render_creates == 1);
    CHECK(!poulsback_context_create(&s, NULL, PIPE_CONTEXT_ROBUST_BUFFER_ACCESS) &&
          render_creates == 2);
    CHECK(!poulsback_context_create(&s, NULL,
                                    PIPE_CONTEXT_ROBUST_BUFFER_ACCESS | PIPE_CONTEXT_DEBUG |
                                        PIPE_CONTEXT_LOSE_CONTEXT_ON_RESET) &&
          render_creates == 3);
    CHECK(!poulsback_context_create(&s, NULL, PIPE_CONTEXT_COMPUTE_ONLY) &&
          !poulsback_context_create(&s, NULL,
                                    PIPE_CONTEXT_ROBUST_BUFFER_ACCESS | PIPE_CONTEXT_PROTECTED) &&
          !poulsback_context_create(&s, NULL, 1u << 31) && errno == EINVAL && render_creates == 3);
}

/* the buffer the hooks below map: a fake storage map */
static void *fake_buffer_map(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                             unsigned usage, const struct pipe_box *box, struct pipe_transfer **out)
{
    static uint8_t bytes[64];
    (void)p, (void)level;
    CHECK(transfers < ARRAY_SIZE(transfer));
    transfer[transfers++] =
        (struct fake_transfer){r, usage, (uint64_t)box->x, (uint64_t)box->x + (uint64_t)box->width};
    *out = NULL;
    return bytes;
}
static struct pipe_resource buffer = {.target = PIPE_BUFFER, .width0 = 64};
/* the storage may change here, so the open calls that read it are drawn by now */
static unsigned invalidates;
void fake_buffer_invalidate(struct pipe_context *p, struct pipe_resource *r)
{
    const struct poulsback_context *c = (const struct poulsback_context *)p;
    CHECK(r == &buffer && !c->open.count && got.draws == 1);
    invalidates++;
}
/* Two open calls, then one hook: whether the open draw is still open after it. */
static bool stays_open(struct poulsback_context *c, unsigned usage, int hook_kind)
{
    struct pipe_box box = {.width = 16, .height = 1, .depth = 1};
    struct pipe_transfer *transfer;
    reset(c);
    transfers = 0;
    call(c, MESA_PRIM_POLYGON, 0, 4);
    call(c, MESA_PRIM_POLYGON, 4, 4);
    CHECK(!got.draws && c->open.count == 2);
    switch (hook_kind) {
    case 0:
        c->base.buffer_map(&c->base, &buffer, 0, usage, &box, &transfer);
        break;
    case 1:
        c->base.invalidate_resource(&c->base, &buffer);
        break;
    default:
        c->base.flush_resource(&c->base, &buffer);
    }
    const bool open = c->open.count == 2 && !got.draws;
    if (!open)
        CHECK(!c->open.count && got.draws == 1 && got.count[0] == 12);
    else
        hook(c);
    return open;
}
/* The three map_buffer branches, invalidate_resource and flush_resource each
 * draw the open calls first, except the unsynchronized map that keeps the storage of a buffer
 * the open calls do not read. */
static void close_points(struct poulsback_context *c)
{
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->bound[RASTER]->u.raster.line_width = 1.0f;
    c->buffer_map = fake_buffer_map;
    c->base.buffer_map = map_buffer;
    c->base.invalidate_resource = invalidate_resource;
    c->base.flush_resource = flush_resource;
    CHECK(stays_open(c, PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED, 0));
    CHECK(!stays_open(c, PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_DISCARD_WHOLE_RESOURCE,
                      0));
    CHECK(!stays_open(c, PIPE_MAP_WRITE, 0));
    CHECK(!stays_open(c, PIPE_MAP_READ, 0));
    invalidates = 0;
    CHECK(!stays_open(c, 0, 1) && invalidates == 1);
    CHECK(!stays_open(c, 0, 2) && invalidates == 1);
    /* a depth texture is no buffer */
    struct pipe_resource depth = {.target = PIPE_TEXTURE_2D};
    c->base.invalidate_resource(&c->base, &depth);
    CHECK(invalidates == 1);
    /* a map of the bytes the open calls fetch from their vertex buffer: drawn first, before it
     * maps them (fake_elements_prepare) */
    struct pipe_vertex_element *e = &c->bound[ELEMENTS]->u.ve.element[0];
    e->src_stride = 16, c->bound[ELEMENTS]->u.ve.bytes[0] = 16;
    c->vb[0].buffer.resource = &buffer;
    CHECK(!stays_open(c, PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_DISCARD_RANGE, 0));
    e->src_stride = 0, c->bound[ELEMENTS]->u.ve.bytes[0] = 0;
    c->vb[0].buffer.resource = NULL;
    transfers = 0;
    drawing = NULL;
}

/* A program maps the tail of the vertex buffer it has just drawn from, unsynchronized and
 * write-only, from the first byte past the vertices it drew, before the next hook: the open calls
 * stay open (open_map_kept), are drawn beside that map (no byte they fetch is in it) and take the
 * calls of the vertices written there once it is unmapped. A call whose vertices reach into a map
 * still open does not join; a map that meets the bytes they fetch, may read, waits for the GPU
 * (synchronized) or discards the whole buffer ends them. Mesa's vbo keeps the whole buffer mapped and
 * names its writes with flushes: beside that map the calls stay open, and more join. The
 * bytes are fetched as the vertex elements do (16 per vertex, stride 16). */
static void open_maps(struct poulsback_context *c)
{
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->bound[RASTER]->u.raster.line_width = 1.0f;
    c->buffer_map = fake_buffer_map;
    c->base.buffer_map = map_buffer;
    struct pipe_vertex_element *e = &c->bound[ELEMENTS]->u.ve.element[0];
    const struct pipe_vertex_element element_was = *e;
    e->vertex_buffer_index = 0, e->src_stride = 16, c->bound[ELEMENTS]->u.ve.bytes[0] = 16;
    for (unsigned i = 0; i < 2; i++)
        pipe_reference_init(&vbo[i].reference, 100);
    bind_vb(c, 1, 0, 0, false);
    struct pipe_transfer *t = NULL;
    const unsigned tail = PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_DISCARD_RANGE;
#define MAP(resource, usage, from, bytes)                                                          \
    c->base.buffer_map(&c->base, (resource), 0, (usage),                                           \
                       &(struct pipe_box){.x = (from), .width = (bytes), .height = 1, .depth = 1}, \
                       &t)

    /* vertices 0..3 fetch [0, 64): the tail map from 64 keeps them; vertices 4..7 reach into it
     * and do not join; the open calls are drawn first, beside the map */
    transfers = 0;
    opened(c);
    CHECK(c->open.hull[0][0] == 0 && c->open.hull[0][1] == 64);
    MAP(&vbo[0], tail, 64, 1024);
    STILL_OPEN(c);
    call(c, MESA_PRIM_POLYGON, 4, 4);
    CHECK(got.draws == 1 && c->open.count == 1 && c->open.hull[0][0] == 64);
    transfers = 0;
    hook(c);
    CHECK(got.draws == 2 && !c->open.count);

    /* the next cycle: unmapped, the next vertices at the next offset join (16 bytes each), and the
     * next tail map from 128 keeps them; a hook draws both calls beside it */
    opened(c);
    MAP(&vbo[0], tail, 64, 1024);
    STILL_OPEN(c);
    transfers = 0; /* unmapped */
    bind_vb(c, 1, 0, 64, false);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    CHECK(!got.draws && c->open.count == 2 && c->open.shift == 4 && c->open.hull[0][1] == 128);
    MAP(&vbo[0], tail, 128, 1024);
    CHECK(!got.draws && c->open.count == 2);
    /* a map of another buffer, even one that reads, is no fetch of theirs */
    MAP(&vbo[1], PIPE_MAP_READ | PIPE_MAP_UNSYNCHRONIZED, 0, 64);
    CHECK(!got.draws && c->open.count == 2);
    hook(c);
    CHECK(got.draws == 1 && got.count[0] == 12 && !c->open.count && c->vb[0].buffer_offset == 64);
    transfers = 0;
    bind_vb(c, 1, 0, 0, false);

    /* two vertex buffers: a map of the second is held against the bytes fetched from it, those of
     * a joined call too */
    {
        struct state *ve = c->bound[ELEMENTS];
        const struct pipe_vertex_element second_was = ve->u.ve.element[1];
        const unsigned count_was = ve->u.ve.count;
        const uint8_t bytes_was = ve->u.ve.bytes[1], components_was = ve->u.ve.components[1];
        ve->u.ve.element[1] =
            (struct pipe_vertex_element){.src_stride = 8, .vertex_buffer_index = 1};
        ve->u.ve.count = 2, ve->u.ve.bytes[1] = 8, ve->u.ve.components[1] = 2;
        const struct pipe_vertex_buffer pair[2] = {{.buffer.resource = &vbo[0]},
                                                   {.buffer.resource = &vbo[1]}};
        vertex_buffers(&c->base, 2, pair);
        for (unsigned joined = 0; joined < 2; joined++)
            for (unsigned meets = 0; meets < 2; meets++) {
                const unsigned end = joined ? 64 : 32;
                transfers = 0;
                opened(c);
                if (joined)
                    call(c, MESA_PRIM_POLYGON, 4, 4);
                CHECK(c->open.count == 1 + joined && c->open.hull[0][1] == 2u * end &&
                      c->open.hull[1][0] == 0 && c->open.hull[1][1] == end);
                MAP(&vbo[1], tail, (int)(end - meets), 64);
                CHECK(got.draws == meets && c->open.count == (meets ? 0 : 1 + joined));
                hook(c);
            }
        transfers = 0;
        ve->u.ve.element[1] = second_was, ve->u.ve.count = count_was;
        ve->u.ve.bytes[1] = bytes_was, ve->u.ve.components[1] = components_was;
        bind_vb(c, 1, 0, 0, false);
    }

    /* a map of the whole buffer that flushes explicitly keeps them too, and they are drawn beside it */
    const unsigned flushed = PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_FLUSH_EXPLICIT;
    transfers = 0;
    opened(c);
    MAP(&vbo[0], flushed, 0, 1024);
    STILL_OPEN(c);
    hook(c);
    ENDED(c);
    /* a call joins while it is open: Mesa's vbo, whose next vertices lie at the next offset */
    opened(c);
    bind_vb(c, 1, 0, 64, false);
    call(c, MESA_PRIM_POLYGON, 0, 4);
    CHECK(transfers == 1 && !got.draws && c->open.count == 2 && c->open.hull[0][1] == 128);
    hook(c);
    CHECK(got.draws == 1 && got.count[0] == 12 && !c->open.count);
    bind_vb(c, 1, 0, 0, false);

    /* each of these ends them first: a box meeting [0, 64) (one byte), a map that may read, a
     * synchronized one, a whole discard, an explicitly flushed one that may read, waits or discards
     * its range; then a map of the same box after an unmap is checked again */
    static const struct {
        unsigned usage;
        int x;
    } ends[] = {{tail, 63},
                {PIPE_MAP_READ | PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED, 64},
                {PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, 64},
                {PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED | PIPE_MAP_DISCARD_WHOLE_RESOURCE, 64},
                {flushed | PIPE_MAP_READ, 0},
                {flushed & ~PIPE_MAP_UNSYNCHRONIZED, 0},
                {flushed | PIPE_MAP_DISCARD_RANGE, 0}};
    for (unsigned k = 0; k < ARRAY_SIZE(ends); k++) {
        transfers = 0;
        opened(c);
        MAP(&vbo[0], ends[k].usage, ends[k].x, 64);
        ENDED(c);
    }
    transfers = 0;
    opened(c);
    MAP(&vbo[0], tail, 64, 64);
    STILL_OPEN(c);
    transfers = 0; /* unmapped: the box is checked again at the next map */
    MAP(&vbo[0], tail, 0, 64);
    ENDED(c);
#undef MAP
    transfers = 0;
    vertex_buffers(&c->base, 0, NULL);
    CHECK(vbo[0].reference.count == 100);
    *e = element_was, c->bound[ELEMENTS]->u.ve.bytes[0] = 0;
    c->vb_count = 1;
    drawing = NULL;
}

/* A fragment program that gives the vertex colour. */
static struct poulsback_fragment *colour_fragment(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "colour");
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *v = nir_load_interpolated_input(
        &b, 4, 32, bary, nir_imm_int(&b, 0), .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
    nir_store_output(&b, v, nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(f && !refusal && poulsback_fragment_reads_color(f));
    return f;
}
struct list_call {
    enum mesa_prim mode;
    unsigned start, count;
};
/* The N calls with no hook between them are the DRAWS GPU draws of COUNT indices; the GPU reads
 * the indices, and gathers the rows, that it reads when each call is drawn at once. GOT and
 * STREAM_USED stay those of the open calls. */
static void list_calls(struct poulsback_context *c, const struct list_call *calls, unsigned n,
                       const uint32_t *count, unsigned draws)
{
    static uint32_t values[ARRAY_SIZE(got.value)];
    uint32_t total = 0, rows[ARRAY_SIZE(gather_rows)];
    for (unsigned pass = 0; pass < 2; pass++) {
        reset(c);
        gathered = 0;
        memset(gather_rows, 0, sizeof(gather_rows));
        for (unsigned i = 0; i < n; i++) {
            const struct pipe_draw_info info = {.mode = calls[i].mode, .instance_count = 1};
            const struct pipe_draw_start_count_bias d = {calls[i].start, calls[i].count, 0};
            if (pass)
                call(c, calls[i].mode, calls[i].start, calls[i].count);
            else
                draw_call(c, &info, &d, 1);
        }
        if (pass) {
            CHECK(!got.draws && c->open.count == n);
            hook(c);
        } else {
            for (uint32_t k = 0; k < got.draws; k++)
                total += got.count[k];
            memcpy(values, got.value, total * sizeof(*values));
            memcpy(rows, gather_rows, sizeof(rows));
        }
    }
    CHECK(got.draws == draws && !c->error && !c->refusal);
    for (unsigned k = 0; k < draws; k++) {
        CHECK(got.count[k] == count[k]);
        total -= count[k];
    }
    uint32_t drawn = 0;
    for (unsigned k = 0; k < draws; k++)
        drawn += count[k];
    CHECK(!total && !memcmp(values, got.value, drawn * sizeof(*values)) &&
          !memcmp(rows, gather_rows, sizeof(rows)));
}
#define LISTS(c, calls, ...)                                                                       \
    list_calls(c, calls, ARRAY_SIZE(calls), (const uint32_t[]){__VA_ARGS__},                       \
               ARRAY_SIZE(((const uint32_t[]){__VA_ARGS__})))
/* Unindexed lists (points, lines, triangles), which the shared sequence takes when each is drawn
 * alone, join a run of the open calls up to POULSBACK_OPEN_SEQUENCE indices. */
static void open_lists(struct poulsback_context *c)
{
    enum { P = MESA_PRIM_POINTS, L = MESA_PRIM_LINES, T = MESA_PRIM_TRIANGLES };
    struct pipe_rasterizer_state *const rs = &c->bound[RASTER]->u.raster;
    struct state *const ve = c->bound[ELEMENTS];
    const struct state ve_was = *ve;
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    rs->line_width = 1.0f;

    /* the calls' order is the list's, also where a call draws earlier vertices or the same ones
     * again */
    static const struct list_call order[] = {{T, 3, 3}, {T, 0, 3}, {T, 6, 6}, {T, 3, 3}};
    static const uint32_t ordered[15] = {3, 4, 5, 0, 1, 2, 6, 7, 8, 9, 10, 11, 3, 4, 5};
    LISTS(c, order, 15);
    CHECK(!memcmp(got.value, ordered, sizeof(ordered)) && stream_used == 30 && c->run_extra == 3);
    /* vertices that make no whole triangle draw nothing */
    static const struct list_call rest[] = {{T, 0, 5}, {T, 3, 2}, {T, 3, 4}};
    LISTS(c, rest, 6);
    /* a model of strips of three to six vertices, the shortest sent as triangles */
    static const struct list_call model[] = {{MESA_PRIM_TRIANGLE_STRIP, 0, 4},
                                             {T, 4, 3},
                                             {MESA_PRIM_TRIANGLE_STRIP, 7, 6},
                                             {T, 13, 3},
                                             {T, 16, 3},
                                             {MESA_PRIM_TRIANGLE_FAN, 19, 5}};
    LISTS(c, model, 6 + 3 + 12 + 3 + 3 + 9);
    static const struct list_call lines[] = {
        {L, 0, 2}, {L, 2, 4}, {MESA_PRIM_LINE_STRIP, 6, 3}, {L, 9, 3}};
    LISTS(c, lines, 2 + 4 + 4 + 2);
    static const struct list_call points[] = {{P, 0, 1}, {P, 1, 5}, {P, 6, 1}};
    LISTS(c, points, 7);
    /* a call alone keeps the sequence: no index in the stream */
    static const struct list_call one[] = {{T, 9, 6}};
    LISTS(c, one, 6);
    CHECK(!stream_used);

    /* the longest list that joins, and one primitive more: it goes alone with the sequence, and so
     * does the single call after it */
    static const struct list_call triangles[] = {
        {T, 0, 510}, {T, 510, 510}, {T, 1020, 513}, {T, 1533, 3}};
    LISTS(c, triangles, 1020, 513, 3);
    CHECK(stream_used == 2u * 1020u && c->run_extra == 1);
    static const struct list_call long_lines[] = {{L, 0, 512}, {L, 512, 2}, {L, 514, 514}};
    LISTS(c, long_lines, 514, 514);
    CHECK(stream_used == 2u * 514u);
    static const struct list_call long_points[] = {{P, 0, 512}, {P, 512, 2}, {P, 514, 513}};
    LISTS(c, long_points, 514, 513);
    CHECK(stream_used == 2u * 514u);
    /* the limit is the lists' of open calls: neither a strip's, whose indices the stream takes
     * anyway, nor a list's of one call with several sub-draws */
    static const struct list_call long_strips[] = {
        {MESA_PRIM_TRIANGLE_STRIP, 0, 200}, {T, 200, 3}, {MESA_PRIM_TRIANGLE_STRIP, 203, 200}};
    LISTS(c, long_strips, 594 + 3 + 594);
    const struct pipe_draw_info several = {.mode = T};
    const struct pipe_draw_start_count_bias lists[2] = {{0, 3}, {3, 513}};
    reset(c);
    draw_call(c, &several, lists, 2);
    CHECK(got.draws == 1 && got.count[0] == 516 && got.value[515] == 515);

    /* the end of the 16-bit indices: Mesa's generator makes 32-bit ones from vertex 65,534 on,
     * which are a run of their own; a call past 65,535 is rebased and goes alone */
    static const struct list_call wide[] = {{T, 65525, 6}, {T, 65531, 3}, {T, 65532, 3},
                                            {T, 65533, 3}, {T, 65536, 3}, {T, 65539, 3}};
    LISTS(c, wide, 9, 6, 3, 3);
    CHECK(got.value[8] == 65533 && got.value[14] == 65535 && got.value[15] == 0);
    /* more vertices than 16 bits count, between two short calls: whole triangles in two slices */
    static const struct list_call many[] = {{T, 0, 3}, {T, 0, 65538}, {T, 3, 3}, {T, 6, 3}};
    LISTS(c, many, 3, 65535, 3, 6);

    /* POULSBACK_MERGE_PARTS lists a run, POULSBACK_OPEN_DRAWS open: the next call draws them */
    reset(c);
    for (unsigned i = 0; i <= POULSBACK_OPEN_DRAWS; i++)
        call(c, T, 3u * i, 3);
    CHECK(got.draws == POULSBACK_OPEN_DRAWS / POULSBACK_MERGE_PARTS && c->open.count == 1);
    for (uint32_t i = 0; i < 3u * POULSBACK_OPEN_DRAWS; i++)
        CHECK(got.value[i] == i);
    hook(c);
    CHECK(got.draws == 5 && got.count[4] == 3 && got.value[384] == 384);

    /* a run without stream room after one reclaim goes as its lists, which need none */
    const uint32_t reclaims = c->capacity[CAPACITY_RECLAIM];
    stream_cap = 4, over_error = -ENOSPC;
    reset(c);
    for (unsigned i = 0; i < 3; i++)
        call(c, T, 3u * i, 3);
    hook(c);
    stream_cap = UINT32_MAX;
    CHECK(got.draws == 3 && got.value[8] == 8 && !stream_used && !c->run_extra &&
          c->capacity[CAPACITY_RECLAIM] == reclaims + 1u);
    /* the second call fetches past its buffer: it alone is skipped */
    buffer_rows = 9;
    reset(c);
    call(c, T, 3, 3);
    call(c, T, 6, 6);
    call(c, T, 0, 3);
    hook(c);
    buffer_rows = UINT32_MAX;
    CHECK(got.draws == 2 && got.value[0] == 3 && got.value[3] == 0 && !c->error &&
          skipped_for("a vertex fetch beyond its buffer"));
    states[FS].u.fs.skipped.count = 0;

    /* a state change between two calls: two draws, each with the state its call had */
    reset(c);
    const float blend = c->blend_color.color[0];
    call(c, T, 0, 3);
    hook(c);
    call(c, T, 3, 3);
    hook(c);
    CHECK(got.draws == 2 && got.blend[0] == blend && got.blend[1] == blend + 1.0f &&
          got.value[0] == 0 && got.value[3] == 3);

    /* a rewritten vertex buffer: the call of the old bytes is drawn before the map, the next one
     * after it; vertices written behind the open calls' own are no change of theirs */
    c->buffer_map = fake_buffer_map;
    c->base.buffer_map = map_buffer;
    ve->u.ve.element[0] = (struct pipe_vertex_element){.src_stride = 16};
    ve->u.ve.bytes[0] = 16;
    pipe_reference_init(&vbo[0].reference, 100);
    bind_vb(c, 1, 0, 0, false);
    c->supported.serial = c->state_serial;
    for (unsigned behind = 0; behind < 2; behind++) {
        struct pipe_transfer *t = NULL;
        const struct pipe_box box = {.x = behind ? 48 : 0, .width = 48, .height = 1, .depth = 1};
        transfers = 0;
        reset(c);
        call(c, T, 0, 3);
        c->base.buffer_map(&c->base, &vbo[0], 0, PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED, &box,
                           &t);
        CHECK(got.draws == !behind && c->open.count == behind);
        transfers = 0; /* unmapped */
        call(c, T, behind ? 3 : 0, 3);
        hook(c);
        CHECK(got.draws == 2u - behind && got.count[0] == (behind ? 6 : 3));
    }

    /* flat shading: each triangle keeps its corners' order, the provoking one last. A list whose
     * corners share their colour joins; one whose corners differ gathers the provoking vertex's
     * colour for each corner and goes alone (poulsback_vertex_indices_flat) */
    static uint32_t row[256][4]; /* a position and a colour */
    for (unsigned i = 0; i < ARRAY_SIZE(row); i++)
        row[i][3] = i < 12 ? i / 3u : i < 18 ? i : 7u;
    fetch_data = row;
    ve->u.ve.count = 2;
    ve->u.ve.element[0] =
        (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32_FLOAT, .src_stride = 16};
    ve->u.ve.element[1] = (struct pipe_vertex_element){
        .src_offset = 12, .src_format = PIPE_FORMAT_R8G8B8A8_UNORM, .src_stride = 16};
    ve->u.ve.bytes[0] = 12, ve->u.ve.bytes[1] = 4, ve->u.ve.components[1] = 4;
    struct poulsback_fragment *const plain = states[FS].u.fs.backend;
    states[FS].u.fs.backend = colour_fragment();
    vertex_flat_inputs = 2;
    rs->flatshade = 1;
    static const struct list_call flat[] = {{T, 3, 3},  {T, 0, 3},  {T, 6, 6},
                                            {T, 12, 3}, {T, 15, 3}, /* a colour each vertex */
                                            {T, 18, 3}, {T, 21, 3}};
    LISTS(c, flat, 12, 3, 3, 6);
    CHECK(gathered == 2 && gather_rows[0] == 15 && gather_rows[2] == 17);
    CHECK(!memcmp(got.value, ordered, 12 * sizeof(*ordered)) && got.value[18] == 18);
    /* the first vertex provokes: the lists are rotated, and none is the sequence's */
    rs->flatshade_first = 1;
    static const struct list_call first[] = {{T, 0, 3}, {T, 3, 3}};
    LISTS(c, first, 6);
    CHECK(got.value[2] == 0 && got.value[5] == 3);
    rs->flatshade = rs->flatshade_first = 0;
    vertex_flat_inputs = 0;
    poulsback_fragment_destroy(states[FS].u.fs.backend);
    states[FS].u.fs.backend = plain;
    fetch_data = NULL;
    vertex_buffers(&c->base, 0, NULL);
    CHECK(vbo[0].reference.count == 100);
    *ve = ve_was;
    c->vb_count = 1;
    drawing = NULL;
}
#undef LISTS

/* The box route's scan (docs/internals/mesa/resources.md#npot-repeat-inside-the-box): the s and t range of every
 * vertex a call's sub-draws can fetch (arrays, indices with a bias), its cap, the elements it does
 * not read and a NaN; and the texel-centre test on Quake's own coordinates (gl_mesh.c: (s + 0.5)
 * / w in float) at the first and last centres of 296, 200 and 264 texels, 1/256 texel past them
 * outside. */
static void box_scan(void)
{
    static float st[64][2];
    static uint16_t indices[6] = {3, 9, 4, 3, 4, 2};
    struct poulsback_context *c = calloc(1, sizeof(*c));
    struct state elements = {.kind = ELEMENTS};
    float low[2], high[2];
    uint32_t scanned = 0;
    CHECK(c);
    if (!c)
        return;
    for (unsigned v = 0; v < 64; v++)
        st[v][0] = (float)v / 64.0f, st[v][1] = 1.0f - (float)v / 128.0f;
    elements.u.ve.count = 2;
    elements.u.ve.element[1] = (struct pipe_vertex_element){
        .src_format = PIPE_FORMAT_R32G32_FLOAT, .src_stride = 8, .vertex_buffer_index = 0};
    c->bound[ELEMENTS] = &elements;
    c->vb_count = 1;
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = st};
    const struct pipe_draw_info arrays = {.mode = MESA_PRIM_TRIANGLES},
                                indexed = {.mode = MESA_PRIM_TRIANGLES,
                                           .index_size = 2,
                                           .has_user_indices = true,
                                           .index.user = indices};
    const struct pipe_draw_start_count_bias two[2] = {{4, 3}, {10, 6}}, biased[1] = {{0, 6, 20}};
    CHECK(!poulsback_vertex_input_bounds(c, &arrays, two, 2, 1, 64, low, high, &scanned) &&
          scanned == 9 && low[0] == st[4][0] && high[0] == st[15][0] && low[1] == st[15][1] &&
          high[1] == st[4][1]);
    CHECK(!poulsback_vertex_input_bounds(c, &indexed, biased, 1, 1, 64, low, high, &scanned) &&
          scanned == 8 && low[0] == st[22][0] && high[0] == st[29][0]);
    /* from a buffer: the scan asks for the rows it reads, [4 * 8, 15 * 8 + 8) */
    c->vb[0] = (struct pipe_vertex_buffer){.buffer.resource = &vbo[0]};
    fetch_data = st, fetch_first = UINT64_MAX, fetch_end = 0;
    CHECK(!poulsback_vertex_input_bounds(c, &arrays, two, 2, 1, 64, low, high, &scanned) &&
          scanned == 9 && low[0] == st[4][0] && high[0] == st[15][0] && fetch_first == 32 &&
          fetch_end == 128);
    fetch_data = NULL;
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = st};
    CHECK(poulsback_vertex_input_bounds(c, &arrays, two, 2, 1, 8, low, high, &scanned) == -E2BIG);
    st[12][1] = NAN;
    CHECK(!poulsback_vertex_input_bounds(c, &arrays, two, 2, 1, 64, low, high, &scanned) &&
          low[1] == -INFINITY && high[1] == INFINITY);
    elements.u.ve.element[1].src_format = PIPE_FORMAT_R16G16_FLOAT;
    CHECK(poulsback_vertex_input_bounds(c, &arrays, two, 2, 1, 64, low, high, &scanned) ==
          -EOPNOTSUPP);
    elements.u.ve.element[1].src_format = PIPE_FORMAT_R32G32_FLOAT;
    elements.u.ve.element[1].instance_divisor = 1;
    CHECK(poulsback_vertex_input_bounds(c, &arrays, two, 2, 1, 64, low, high, &scanned) ==
          -EOPNOTSUPP);
    free(c);
    static const uint32_t sides[3] = {296, 200, 264};
    for (unsigned k = 0; k < 3; k++) {
        const uint32_t w = sides[k];
        const float first = (0.0f + 0.5f) / (float)w, last = ((float)w - 1.0f + 0.5f) / (float)w,
                    past = 1.0f / (256.0f * (float)w);
        CHECK(centres_inside(first, last, w) && !centres_inside(first - past, last, w) &&
              !centres_inside(first, last + past, w) && !centres_inside(NAN, last, w));
    }
}

/* The covering first draw (docs/internals/mesa/frames.md#covering-first-draw) through the real
 * gpu_draw and gpu_operation: the first operation of a frame no clear began asks its load for no
 * colour (load_prepare then plans neither the load draw nor the sampled background) exactly when
 * its draw writes every pixel of the target. mpv's pass into an uncleared 64 x 64 FBO (two
 * triangles over [-1, 1]^2, from input 0) covers, as do its strip, fan and indexed forms, a
 * larger quad, a flipped viewport and an X8 target under an RGB mask; each condition that leaves a pixel to
 * the target keeps the load: blend, a scissor or viewport inside the target, discard, alpha test,
 * a colour mask without a stored channel, a depth or stencil attachment the draw tests or
 * writes (one it neither tests nor writes covers), culling, a half-target quad, two
 * triangles over the same half, a vertex off the corners, a position that is not an input's,
 * w = 0; and a cleared frame or one without a colour load asks for none. A capacity split after
 * a reclaim draws the quad a triangle per operation, and no slice covers. */
static int cover_call(struct poulsback_context *c, enum mesa_prim mode, unsigned count)
{
    const struct pipe_draw_info info = {.mode = mode, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, count, 0};
    reset(c);
    c->frame_cleared = false, c->color_load = true;
    load_cover = -1;
    draw_call(c, &info, &d, 1);
    return load_cover;
}
static void cover_draws(struct poulsback_context *c, nir_shader *nir)
{
    static const float quad[6][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}},
                       strip[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}},
                       fan[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    static float xy[12][2];
    const struct state elements_was = states[ELEMENTS];
    const struct pipe_vertex_buffer vb_was = c->vb[0];
    const bool cleared_was = c->frame_cleared, load_was = c->color_load;
    struct pipe_rasterizer_state *r = &c->bound[RASTER]->u.raster;
    struct pipe_blend_state *b = &c->bound[BLEND]->u.blend;
    states[FS].u.fs.nir = nir;
    states[ELEMENTS].u.ve.components[0] = 2;
    states[ELEMENTS].u.ve.element[0] = (struct pipe_vertex_element){
        .src_format = PIPE_FORMAT_R32G32_FLOAT, .src_stride = 8, .vertex_buffer_index = 0};
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = xy};
    c->viewport =
        (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
    position_input = 0;
    memcpy(xy, quad, sizeof(quad));

    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 1);
    memcpy(xy, strip, sizeof(strip));
    CHECK(cover_call(c, MESA_PRIM_TRIANGLE_STRIP, 4) == 1);
    memcpy(xy, fan, sizeof(fan));
    CHECK(cover_call(c, MESA_PRIM_TRIANGLE_FAN, 4) == 1);
    for (unsigned v = 0; v < 6; v++)
        xy[v][0] = quad[v][0] * 3.0f, xy[v][1] = quad[v][1] * 3.0f;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 1);
    /* two triangles whose off-target vertices (1.2, 5) and (5, 1.2) differ: a wedge from the
     * (-1, -1) corner, around (0.9, 0), is in neither, so the load stays (clamped to the
     * target both were its (1, 1) corner and the pair passed as one diagonal's halves) */
    static const float wedge[6][2] = {{-1, -1}, {1.2f, 5}, {-1, 1}, {-1, -1}, {1, -1}, {5, 1.2f}};
    memcpy(xy, wedge, sizeof(wedge));
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    memcpy(xy, quad, sizeof(quad));
    c->viewport.scale[1] = -32;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 1);
    c->viewport.scale[1] = 32;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 1);
    /* a viewport inside the target clips and masks the draw, however far its quad reaches
     * (window -16 to 80 around the 16 to 48 viewport): the border keeps its load */
    for (unsigned v = 0; v < 6; v++)
        xy[v][0] = quad[v][0] * 3.0f, xy[v][1] = quad[v][1] * 3.0f;
    c->viewport.scale[0] = c->viewport.scale[1] = 16;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    c->viewport.scale[0] = c->viewport.scale[1] = 32;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 1);
    memcpy(xy, quad, sizeof(quad));

    /* indexed: the fan's four corners as two triangles */
    static const uint16_t corners[6] = {0, 1, 2, 0, 2, 3};
    memcpy(xy, fan, sizeof(fan));
    reset(c);
    c->frame_cleared = false, c->color_load = true, load_cover = -1;
    draw_call(c,
              &(struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLES,
                                       .index_size = 2,
                                       .has_user_indices = true,
                                       .index.user = corners,
                                       .instance_count = 1},
              &(struct pipe_draw_start_count_bias){0, 6, 0}, 1);
    CHECK(load_cover == 1);

    /* an open draw of a two-vertex strip (no primitive) and four TRIANGLES vertices at the
     * strip's corners: its first drawn sub-draw is one triangle, read in its own mode, which
     * covers nothing (the open draw's first mode, a strip, would read two halves) */
    static const struct poulsback_open_draw open = {
        .mode = {MESA_PRIM_TRIANGLE_STRIP, MESA_PRIM_TRIANGLES}};
    const struct pipe_draw_start_count_bias open_parts[2] = {{0, 2, 0}, {0, 4, 0}};
    memcpy(xy, strip, sizeof(strip));
    reset(c);
    c->frame_cleared = false, c->color_load = true, load_cover = -1;
    CHECK(gpu_draw(c,
                   &(struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLE_STRIP, .instance_count = 1},
                   &open, open_parts, 2, false) == 1);
    CHECK(load_cover == 0);

    /* an open draw's run whose fetch of vertex 8 on is refused, drawn part by part: only what
     * begins at the first sub-draw may cover. That one is refused: the list and the run of strips
     * after it load the target. It is drawn, alone or as the first of a run: it covers */
    {
        enum { S = MESA_PRIM_TRIANGLE_STRIP, T = MESA_PRIM_TRIANGLES };
        static const struct {
            uint8_t mode[4];
            struct pipe_draw_start_count_bias part[4];
            unsigned parts, draws;
            uint32_t count[2];
            bool cover;
        } rows[] = {{{T, T, S, S}, {{6, 6}, {0, 6}, {0, 4}, {0, 4}}, 4, 2, {6, 12}, false},
                    {{T, T}, {{0, 6}, {6, 6}}, 2, 1, {6}, true},
                    {{S, S, T}, {{0, 4}, {0, 4}, {4, 6}}, 3, 1, {12}, true}};
        buffer_rows = 8;
        for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
            static struct poulsback_open_draw parts;
            memcpy(xy, quad, sizeof(quad));
            memcpy(xy[6], quad, sizeof(quad));
            if (i == 2)
                memcpy(xy, strip, sizeof(strip));
            memcpy(parts.mode, rows[i].mode, sizeof(rows[i].mode));
            reset(c);
            c->frame_cleared = false, c->color_load = true, load_cover = -1;
            CHECK(gpu_draw(c, &(struct pipe_draw_info){.mode = T, .instance_count = 1}, &parts,
                           rows[i].part, rows[i].parts, false) == 1);
            CHECK(got.draws == rows[i].draws && !c->error && states[FS].u.fs.skipped.count);
            for (unsigned k = 0; k < got.draws; k++)
                CHECK(got.count[k] == rows[i].count[k] && got.cover[k] == rows[i].cover);
            states[FS].u.fs.skipped.count = 0;
        }
        buffer_rows = UINT32_MAX;
    }
    memcpy(xy, quad, sizeof(quad));

    /* blend, logic op, alpha to coverage */
    b->rt[0].blend_enable = 1;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    b->rt[0].blend_enable = 0, b->logicop_enable = 1;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    b->logicop_enable = 0, b->alpha_to_coverage = 1;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    b->alpha_to_coverage = 0;
    /* a scissor inside the target; one over it */
    r->scissor = 1;
    c->scissor = (struct pipe_scissor_state){0, 0, 64, 63};
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    c->scissor.maxy = 64;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 1);
    r->scissor = 0;
    /* a viewport inside the target clips the quad */
    c->viewport.scale[0] = 31;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    c->viewport.scale[0] = 32;
    /* discard, alpha test */
    nir->info.fs.uses_discard = true;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    nir->info.fs.uses_discard = false;
    c->bound[DEPTH]->u.depth.alpha_enabled = 1;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    c->bound[DEPTH]->u.depth.alpha_enabled = 0;
    /* an RGB mask keeps BGRA's alpha, not BGRX's */
    b->rt[0].colormask = PIPE_MASK_RGB;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    c->fb.cbufs[0].format = PIPE_FORMAT_B8G8R8X8_UNORM;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 1);
    b->rt[0].colormask = PIPE_MASK_R | PIPE_MASK_G | PIPE_MASK_A;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    c->fb.cbufs[0].format = colour_image.format;
    b->rt[0].colormask = PIPE_MASK_RGBA;
    /* a depth attachment the draw tests or writes (depth or stencil); one it neither tests nor
     * writes (GstGL's convert pass into an FBO with its default depth) covers */
    c->fb.zsbuf.texture = &colour_image;
    struct pipe_depth_stencil_alpha_state *z = &c->bound[DEPTH]->u.depth;
    const struct pipe_depth_stencil_alpha_state z_was = *z;
    z->depth_enabled = 1;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    z->depth_enabled = 0, z->depth_writemask = 1;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    z->depth_writemask = 0, z->stencil[1].enabled = 1;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    *z = z_was;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 1);
    c->fb.zsbuf.texture = NULL;
    /* culling */
    r->cull_face = PIPE_FACE_BACK;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    r->cull_face = PIPE_FACE_NONE;
    /* half the target; both triangles over one half; a vertex off the corners */
    for (unsigned v = 0; v < 6; v++)
        xy[v][0] = quad[v][0] < 0 ? -1.0f : 0.0f;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    memcpy(xy, quad, sizeof(quad));
    xy[5][0] = 1, xy[5][1] = -1; /* the second triangle over the first's corners */
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    memcpy(xy, quad, sizeof(quad));
    xy[2][0] = 0.5f;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    memcpy(xy, quad, sizeof(quad));
    /* not an input's position; w = 0; z outside the clip volume */
    position_input = -1;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    position_input = 0;
    position_zw[1] = 0.0f;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    position_zw[0] = 2.0f, position_zw[1] = 1.0f;
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 0);
    position_zw[0] = 0.0f;
    /* another count, lines */
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 3) == 0);
    CHECK(cover_call(c, MESA_PRIM_LINES, 6) == 0);
    /* a cleared frame, a frame without a colour load */
    reset(c);
    c->frame_cleared = true, c->color_load = true, load_cover = -1;
    draw_call(c, &(struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLES, .instance_count = 1},
              &(struct pipe_draw_start_count_bias){0, 6, 0}, 1);
    CHECK(load_cover == 0);
    c->frame_cleared = false, c->color_load = false, load_cover = -1;
    draw_call(c, &(struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLES, .instance_count = 1},
              &(struct pipe_draw_start_count_bias){0, 6, 0}, 1);
    CHECK(load_cover == 0);

    /* a capacity split after a reclaim draws the quad a triangle per operation: no slice covers
     * the target, though the quad does (the quad, then its retry after the reclaim, find no room;
     * the triangles do) */
    const unsigned splits = c->capacity[CAPACITY_SPLIT], reclaims = c->capacity[CAPACITY_RECLAIM];
    prepare_misses = 2;
    cover_call(c, MESA_PRIM_TRIANGLES, 6);
    CHECK(got.draws == 2 && got.count[0] == 3 && got.count[1] == 3 && !prepare_misses);
    CHECK(c->capacity[CAPACITY_SPLIT] == splits + 1u &&
          c->capacity[CAPACITY_RECLAIM] == reclaims + 1u);
    CHECK(!got.cover[0] && !got.cover[1]);
    /* the same quad whole covers */
    CHECK(cover_call(c, MESA_PRIM_TRIANGLES, 6) == 1 && got.draws == 1 && got.cover[0]);

    /* the later cases' fragment states have no NIR for a first draw's check */
    c->frame_cleared = cleared_was, c->color_load = load_was;
    position_input = -1;
    states[FS].u.fs.nir = NULL;
    states[ELEMENTS] = elements_was;
    c->vb[0] = vb_was;
    c->viewport = (struct pipe_viewport_state){0};
}

/* The box route through the real gpu_draw (docs/internals/mesa/resources.md#npot-repeat-inside-the-box):
 * a unit is captured in the clamp form exactly when its coordinate carries the 1/128-texel bias.
 * Units 0 and 1 read TEX0 and TEX1, copies of inputs 1 and 2 (or both TEX0); the sampler binding,
 * the box texture test and the vertex program's link are fakes. Checked: in the box both units
 * take the clamp form and the biased program with 1/(128 w), 1/(128 h) on their own coordinates;
 * one vertex of input 2 out keeps unit 1 on the apron and its coordinate unbiased; two units on
 * TEX0 at different sizes keep both off; a biased link failure keeps both off with the unbiased
 * program; lines and GL_LINE polygons stay off, points and filled triangles qualify. */
/* twin_draws: the fragment backend refuses the bound program's twin variant */
static bool twin_bind_fails;
static uint32_t twin_bind_after; /* the draws before it fails */
/* fold_refused_draws: the fragment backend refuses the bound program itself */
static bool program_bind_fails;
/* the one bind of a fragment program that is refused (1 the first; 0: none), and the binds so far */
static uint32_t bind_fails_at, binds;
/* the instructions a bound fragment program says it has, for bands; 0: its own */
static uint32_t fragment_instructions;
/* The draws whose program asked for a truncation witness dword, and the programs the context
 * reported truncated (the last one's name). */
static unsigned witness_draws, truncated_reports;
static char truncated_name[64];
int fake_fragment_witness(struct poulsback_fragment *f, struct poulsback_ws_render *render)
{
    /* the real call without a render: -EINVAL exactly when the program has a witness dword */
    (void)render;
    witness_draws += poulsback_fragment_witness(f, NULL) == -EINVAL;
    return 0;
}
void fake_loop_truncated(const char *program)
{
    truncated_reports++;
    snprintf(truncated_name, sizeof(truncated_name), "%s", program);
}
const struct poulsback_frame_fragment *fake_fragment_draw(struct poulsback_fragment *f,
                                                          const struct poulsback_fragment_state *st,
                                                          const char **refusal)
{
    if (twin_bind_fails && got.draws >= twin_bind_after && f == states[FS].u.fs.twin_current) {
        *refusal = "the twin variant (test)";
        return NULL;
    }
    if (program_bind_fails && f == states[FS].u.fs.backend) {
        *refusal = "the program (test)";
        return NULL;
    }
    if (++binds == bind_fails_at) {
        *refusal = "a changed form (test)";
        return NULL;
    }
    drawn_unorm = st->unorm;
    bound_form = f;
    const struct poulsback_frame_fragment *program = poulsback_fragment_draw(f, st, refusal);
    drawn.count = program ? program->instruction_count : 0;
    if (program)
        memcpy(drawn.words, program->words, drawn.count * 8u);
    static struct poulsback_frame_fragment longer;
    if (!program || !fragment_instructions)
        return program;
    longer = *program;
    longer.instruction_count = fragment_instructions;
    return &longer;
}

/* An open call of strips around a list, or with the list first, in the state the caller set up: a
 * program that takes its reads another way (a container's within one period, a twin's), which the
 * bind may refuse. LIGHT: one run. Otherwise the code outside the loops is summed, and the run goes
 * as its list and the runs between (run_draw). REFUSED: the bind that is refused, the run's own the
 * first; before anything is drawn the whole call is drawn again, once, without that way; after it
 * the part is skipped and counted alone. The draws' program is WITH, or WITHOUT in a call drawn
 * again. */
static void split_run(struct poulsback_context *c, bool list_first, bool light, uint32_t refused,
                      uint32_t with, uint32_t without)
{
    enum { S = MESA_PRIM_TRIANGLE_STRIP, T = MESA_PRIM_TRIANGLES };
    static const struct pipe_draw_start_count_bias around[] = {
        {0, 4, 0}, {0, 4, 0}, {0, 6, 0}, {0, 4, 0}, {0, 4, 0}};
    static const struct poulsback_open_draw open[2] = {{.mode = {S, S, T, S, S}},
                                                       {.mode = {T, S, S}}};
    static const uint32_t count[2][3] = {{12, 6, 12}, {6, 12}};
    const struct pipe_draw_info info = {.mode = T, .instance_count = 1};
    const struct pipe_viewport_state viewport_was = c->viewport;
    const uint32_t parts = light ? 1u : list_first ? 2u : 3u;
    const bool again = refused && refused <= (light ? 1u : 2u), skips = refused && !again;
    c->viewport =
        (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
    fragment_instructions = light ? 0 : SGX535_LOOP_SUMMED / (64u * 64u) + 1u;
    reset(c);
    c->loop_job = 0;
    states[FS].u.fs.skipped.count = 0;
    box.captures = box.shared = box.biased_calls = 0;
    binds = 0, bind_fails_at = refused;
    CHECK(gpu_draw(c, &info, &open[list_first], around + (list_first ? 2 : 0), list_first ? 3 : 5,
                   false) == 1 &&
          !c->refusal && !c->error && !c->declined);
    bind_fails_at = 0;
    CHECK(got.draws == parts - skips && !states[FS].u.fs.skipped.count == !skips);
    for (uint32_t i = 0, part = 0; i < got.draws; i++, part++) {
        part += skips && part == refused - 2u;
        CHECK(got.count[i] == (light ? (list_first ? 18u : 30u) : count[list_first][part]));
        CHECK(got.program[i] == (again ? without : with));
    }
    /* the operations of one round: the run's, then each part's */
    const uint32_t round = light ? 1u : 1u + parts;
    CHECK(binds == round + (again ? refused : 0u));
    states[FS].u.fs.skipped.count = 0;
    fragment_instructions = 0;
    c->viewport = viewport_was;
    c->loop_job = 0;
    draw_end(c, 0);
}

/* Strips around a list, summed, in a stream that takes one strip's indices and not two's: the list's
 * bind is refused after two strips are drawn. It alone is skipped, and the strips after it are drawn
 * one by one as those before it. */
static void split_after_refused(struct poulsback_context *c)
{
    enum { S = MESA_PRIM_TRIANGLE_STRIP, T = MESA_PRIM_TRIANGLES };
    static const struct pipe_draw_start_count_bias around[] = {
        {0, 4, 0}, {0, 4, 0}, {0, 6, 0}, {0, 4, 0}, {0, 4, 0}};
    static const struct poulsback_open_draw open = {.mode = {S, S, T, S, S}};
    const struct pipe_draw_info info = {.mode = T, .instance_count = 1};
    const struct pipe_viewport_state viewport_was = c->viewport;
    c->viewport =
        (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
    fragment_instructions = SGX535_LOOP_SUMMED / (64u * 64u) + 1u;
    stream_cap = 20, over_error = -E2BIG;
    reset(c);
    c->loop_job = 0;
    states[FS].u.fs.skipped.count = 0;
    /* the run, the first two strips' run and each of them, the list */
    binds = 0, bind_fails_at = 5;
    CHECK(gpu_draw(c, &info, &open, around, ARRAY_SIZE(around), false) == 1 && !c->refusal &&
          !c->error);
    bind_fails_at = 0;
    CHECK(got.draws == 4 && binds == 8 && skipped_for("a changed form (test)"));
    for (uint32_t i = 0; i < got.draws; i++)
        CHECK(got.count[i] == 6u && got.program[i] == 2u);
    states[FS].u.fs.skipped.count = 0;
    fragment_instructions = 0;
    stream_cap = UINT32_MAX;
    c->viewport = viewport_was;
    c->loop_job = 0;
    draw_end(c, 0);
}

static nir_def *box_texel(nir_builder *b, nir_def *bary, unsigned unit, unsigned location,
                          unsigned component)
{
    nir_def *uv = nir_load_interpolated_input(
        b, 2, 32, bary, nir_imm_int(b, 0), .component = component, .dest_type = nir_type_float32,
        .io_semantics = {.location = location, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = unit;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}
/* SHARED: both units read TEX0's s and t; PACKED: unit 1 reads TEX0's p and q */
static struct poulsback_fragment *box_fragment(bool shared, bool packed)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "box");
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *c =
        nir_fmul(&b, box_texel(&b, bary, 0, VARYING_SLOT_TEX0, 0),
                 box_texel(&b, bary, 1, shared || packed ? VARYING_SLOT_TEX0 : VARYING_SLOT_TEX1,
                           packed ? 2u : 0u));
    nir_store_output(&b, c, nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(f && !refusal);
    return f;
}
/* UNITS units read TEX0; VARYINGS more varyings are read as they are. */
static struct poulsback_fragment *crowded_fragment(unsigned units, unsigned varyings)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "crowded");
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *c = box_texel(&b, bary, 0, VARYING_SLOT_TEX0, 0);
    for (unsigned u = 1; u < units; u++)
        c = nir_fadd(&b, c, box_texel(&b, bary, u, VARYING_SLOT_TEX0, 0));
    for (unsigned k = 0; k < varyings; k++)
        c = nir_fadd(&b, c,
                     nir_load_interpolated_input(
                         &b, 4, 32, bary, nir_imm_int(&b, 0), .dest_type = nir_type_float32,
                         .io_semantics = {.location = VARYING_SLOT_VAR0 + k, .num_slots = 1}));
    nir_store_output(&b, c, nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(f && !refusal);
    return f;
}
/* Unit 0 reads TEX0 and TEX1 (TWICE) or TEX0 * 0.5 (a computed coordinate), unit 1 reads TEX1. */
static struct poulsback_fragment *npot_fragment(bool twice)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "npot");
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *c = nir_fmul(&b, box_texel(&b, bary, 0, VARYING_SLOT_TEX0, 0),
                          box_texel(&b, bary, 1, VARYING_SLOT_TEX1, 0));
    if (twice)
        c = nir_fmul(&b, c, box_texel(&b, bary, 0, VARYING_SLOT_TEX1, 0));
    else {
        nir_def *uv = nir_load_interpolated_input(
            &b, 2, 32, bary, nir_imm_int(&b, 0), .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1});
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->texture_index = tex->sampler_index = 0;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_fmul_imm(&b, uv, 0.5));
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        c = nir_fmul(&b, c, &tex->def);
    }
    nir_store_output(&b, c, nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(f && !refusal);
    return f;
}
/* One call of MODE over vertices 0..5: the units captured in the clamp form. */
static uint32_t box_call(struct poulsback_context *c, enum mesa_prim mode)
{
    const struct pipe_draw_info info = {.mode = mode, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 6, 0};
    reset(c);
    memset(&box.bias, 0xff, sizeof(box.bias));
    box.capture_box = 0xffffffffu;
    box.biased_calls = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws >= 1 && box.capture_box != 0xffffffffu);
    CHECK(got.program[0] == (box.biased_calls && !box.link_fails ? 2u : 1u));
    return box.capture_box;
}
static uint32_t box_word(float x)
{
    uint32_t w;
    memcpy(&w, &x, 4);
    return w;
}
static void box_draws(struct poulsback_context *c)
{
    static float st[2][6][2];
    struct poulsback_fragment *const f32 = states[FS].u.fs.backend;
    struct poulsback_fragment *two = box_fragment(false, false),
                              *shared = box_fragment(true, false),
                              *packed = box_fragment(false, true);
    const struct state elements_was = states[ELEMENTS];
    const uint32_t vb_count = c->vb_count;
    drawing = c;
    /* texel centres of a 296 x 194 skin (unit 0) and a 200 x 194 one (unit 1) */
    for (unsigned k = 0; k < 2; k++)
        for (unsigned v = 0; v < 6; v++) {
            const float w = k ? 200.0f : 296.0f;
            st[k][v][0] = ((float)(v % 3 == 2 ? w - 1.0f : (float)v) + 0.5f) / w;
            st[k][v][1] = ((float)(v % 2 ? 193.0f : 0.0f) + 0.5f) / 194.0f;
        }
    states[ELEMENTS].u.ve.count = 3;
    for (unsigned k = 0; k < 3; k++) {
        states[ELEMENTS].u.ve.components[k] = k ? 2 : 4;
        states[ELEMENTS].u.ve.element[k] = (struct pipe_vertex_element){
            .src_format = k ? PIPE_FORMAT_R32G32_FLOAT : PIPE_FORMAT_R32G32B32A32_FLOAT,
            .src_stride = k ? 8u : 16u,
            .vertex_buffer_index = k};
    }
    static float position[6][4];
    c->vb_count = 3;
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = position};
    c->vb[1] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = st[0]};
    c->vb[2] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = st[1]};
    c->bound[RASTER]->u.raster.line_width = 1.0f;
    c->bound[RASTER]->u.raster.point_size = 1.0f;
    box.input[0] = 1, box.input[1] = 2;
    box.size[0][0] = 296, box.size[0][1] = 194, box.size[1][0] = 200, box.size[1][1] = 194;
    states[FS].u.fs.backend = two;

    /* in the box: both units, each coordinate biased by its own texture's size */
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 3u && box.biased_calls == 1);
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    const uint32_t tcs = poulsback_fragment_tcs(draw_fragment(c, MESA_PRIM_TRIANGLES), tc);
    CHECK(tcs == 2);
    for (uint32_t t = 0; t < tcs; t++) {
        const unsigned u = tc[t].location == VARYING_SLOT_TEX1;
        CHECK(box.bias.word[t][0] == box_word(1.0f / (128.0f * (float)box.size[u][0])) &&
              box.bias.word[t][1] == box_word(1.0f / (128.0f * (float)box.size[u][1])));
    }
    CHECK(box_call(c, MESA_PRIM_POINTS) == 3u);
    /* between two such draws one whose program reads no texture: the plain program, no unit in the
     * clamp form, and the next draw's words are its own again */
    for (unsigned k = 0; k < 3; k++) {
        states[FS].u.fs.backend = f32;
        CHECK(!box_call(c, MESA_PRIM_TRIANGLES) && !box.biased_calls && got.program[0] == 1u);
        states[FS].u.fs.backend = two;
        box.size[0][0] = 296 + k, st[0][2][0] = st[0][5][0] = 295.5f / (296.0f + (float)k);
        CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 3u && box.biased_calls == 1);
        unsigned words = 0;
        for (uint32_t t = 0; t < SGX535_VERTEX_TCS; t++)
            for (uint32_t w = 0; w < 4u; w++)
                words += box.bias.word[t][w] != 0;
        CHECK(words == 4 && !box.bias.scaled);
        for (uint32_t t = 0; t < tcs; t++)
            CHECK(tc[t].location == VARYING_SLOT_TEX1 ||
                  box.bias.word[t][0] == box_word(1.0f / (128.0f * (float)box.size[0][0])));
    }
    box.size[0][0] = 296, st[0][2][0] = st[0][5][0] = 295.5f / 296.0f;

    /* one vertex of unit 1's coordinate 1/256 texel past its last centre: unit 1 on the apron,
     * its coordinate unbiased; unit 0 keeps the clamp form and its bias */
    const float keep = st[1][2][0];
    st[1][2][0] = (199.5f + 1.0f / 256.0f) / 200.0f;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 1u && box.biased_calls == 1);
    for (uint32_t t = 0; t < tcs; t++)
        CHECK(tc[t].location == VARYING_SLOT_TEX1
                  ? !box.bias.word[t][0] && !box.bias.word[t][1]
                  : box.bias.word[t][0] == box_word(1.0f / (128.0f * 296.0f)));
    st[1][2][0] = keep;

    /* a biased link that fails: the unbiased program and both units on the apron */
    box.link_fails = true;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 1);
    box.link_fails = false;

    /* lines and polygons outlined (GL_LINE) end up to half a pixel past their vertices */
    CHECK(box_call(c, MESA_PRIM_LINES) == 0 && !box.biased_calls);
    c->bound[RASTER]->u.raster.fill_front = c->bound[RASTER]->u.raster.fill_back =
        PIPE_POLYGON_MODE_LINE;
    edges_ok = true;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && !box.biased_calls);
    edges_ok = false;
    c->bound[RASTER]->u.raster.fill_front = c->bound[RASTER]->u.raster.fill_back =
        PIPE_POLYGON_MODE_FILL;

    /* two units on TEX0 at different sizes: neither; at one size: both */
    states[FS].u.fs.backend = shared;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && !box.biased_calls);
    box.size[1][0] = 296;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 3u && box.biased_calls == 1);

    /* the bias route (docs/internals/mesa/resources.md#linear-coordinate-bias): NPOT stride images under
     * CLAMP_TO_EDGE take no words (USE maps their reads); POT ones take 1/128 texel on every axis
     * of s, t, p and q, on lines too; TEX0 shared at two sizes takes none */
    memset(box.size, 0, sizeof(box.size));
    box.stride[0][0] = box.stride[0][1] = 160;
    box.stride[1][0] = 100, box.stride[1][1] = 64;
    states[FS].u.fs.backend = two;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && !box.biased_calls);
    box.stride[0][0] = box.stride[0][1] = 128;
    box.stride[1][0] = 256, box.stride[1][1] = 64;
    for (unsigned lines = 0; lines < 2; lines++) {
        CHECK(box_call(c, lines ? MESA_PRIM_LINES : MESA_PRIM_TRIANGLES) == 0 &&
              box.biased_calls == 1);
        for (uint32_t t = 0; t < tcs; t++) {
            const bool tex1 = tc[t].location == VARYING_SLOT_TEX1;
            CHECK(box.bias.word[t][0] == box_word(1.0f / (128.0f * (tex1 ? 256.0f : 128.0f))) &&
                  box.bias.word[t][1] == box_word(1.0f / (128.0f * (tex1 ? 64.0f : 128.0f))));
        }
    }
    states[FS].u.fs.backend = shared;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && !box.biased_calls);
    /* a POT stride image on both units of the packed varying, split into two slots of TEX0
     * (s, t, then p, q from its z): each slot's s and t */
    box.stride[0][0] = box.stride[0][1] = box.stride[1][0] = box.stride[1][1] = 64;
    states[FS].u.fs.backend = packed;
    {
        struct sgx535_vertex_tc ptc[SGX535_VERTEX_TCS];
        CHECK(poulsback_fragment_tcs(packed, ptc) == 2 && ptc[0].components == 2 &&
              ptc[1].components == 2 && ptc[0].location == VARYING_SLOT_TEX0 &&
              ptc[1].location == (VARYING_SLOT_TEX0 | SGX535_VERTEX_FROM_Z));
        const uint32_t w64 = box_word(1.0f / (128.0f * 64.0f));
        CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 1);
        CHECK(box.bias.word[0][0] == w64 && box.bias.word[0][1] == w64 &&
              box.bias.word[1][0] == w64 && box.bias.word[1][1] == w64 && !box.bias.word[0][2] &&
              !box.bias.word[0][3] && !box.bias.word[1][2] && !box.bias.word[1][3]);
    }
    /* NPOT textures under CLAMP_TO_EDGE (poulsback_context_bias_texture) whose every read is the
     * direct read of a slot the route biases: the USE map's bias as vertex words,
     * sgx535_fs_npot_bias_steps(n) / (1024 n) on each NPOT axis and 0 on a POT one, and their
     * reads drop the map and stay the PDS's (wlroots' tex_rgbx on a 1280 x 800 surface) */
    memset(box.stride, 0, sizeof(box.stride));
    box.npot[0][0] = 1280, box.npot[0][1] = 800;
    box.npot[1][0] = 100, box.npot[1][1] = 64;
    states[FS].u.fs.backend = two;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 1);
    CHECK(sgx535_fs_npot_bias_steps(1280) == 15u && sgx535_fs_npot_bias_steps(800) == 14u &&
          sgx535_fs_npot_bias_steps(100) == 14u);
    for (uint32_t t = 0; t < tcs; t++) {
        const bool tex1 = tc[t].location == VARYING_SLOT_TEX1;
        CHECK(box.bias.word[t][0] ==
                  box_word(tex1 ? 14.0f / (1024.0f * 100.0f) : 15.0f / (1024.0f * 1280.0f)) &&
              box.bias.word[t][1] == (tex1 ? 0u : box_word(14.0f / (1024.0f * 800.0f))));
    }
    CHECK(util_bitcount(got.texture_mask[0]) == 2u);
    const uint32_t direct_instructions = got.instructions[0];
    /* the biased link fails: the reads keep the map, which no PDS read has */
    box.link_fails = true;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 1 && !got.texture_mask[0] &&
          got.instructions[0] > direct_instructions);
    box.link_fails = false;
    /* TEX0 shared at two sizes: no words, both units keep the map; at one size both take it */
    states[FS].u.fs.backend = shared;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && !box.biased_calls && !got.texture_mask[0]);
    box.npot[1][0] = 1280, box.npot[1][1] = 800;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 1 &&
          util_bitcount(got.texture_mask[0]) == 2u);
    /* unit 0 also reads TEX1, which unit 1 reads at another size: unit 0 keeps the map, so
     * neither slot takes words (TEX0's would add to the map) */
    box.npot[1][0] = 100, box.npot[1][1] = 64;
    {
        struct poulsback_fragment *twice = npot_fragment(true), *computed = npot_fragment(false);
        states[FS].u.fs.backend = twice;
        CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && !box.biased_calls && !got.texture_mask[0]);
        /* unit 0 at a coordinate the program computes keeps the map and TEX0 no words; unit 1's
         * TEX1 still takes them and its read stays the PDS's */
        states[FS].u.fs.backend = computed;
        CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 1);
        struct sgx535_vertex_tc ctc[SGX535_VERTEX_TCS];
        const uint32_t ctcs = poulsback_fragment_tcs(computed, ctc);
        CHECK(ctcs == 2);
        for (uint32_t t = 0; t < ctcs; t++)
            CHECK(ctc[t].location == VARYING_SLOT_TEX1
                      ? box.bias.word[t][0] == box_word(14.0f / (1024.0f * 100.0f)) &&
                            !box.bias.word[t][1]
                      : !box.bias.word[t][0] && !box.bias.word[t][1]);
        CHECK(util_bitcount(got.texture_mask[0]) == 1u);
        states[FS].u.fs.backend = two;
        poulsback_fragment_destroy(twice);
        poulsback_fragment_destroy(computed);
    }
    /* mpv's NV12 pass: luma and chroma packed into one varying, split into two slots of TEX0, an
     * R8 1920 x 1080 and an R8G8 960 x 540 plane (poulsback_context_bias_texture admits both):
     * each slot takes its own plane's words and both reads stay the PDS's */
    box.npot[0][0] = 1920, box.npot[0][1] = 1080;
    box.npot[1][0] = 960, box.npot[1][1] = 540;
    states[FS].u.fs.backend = packed;
    CHECK(sgx535_fs_npot_bias_steps(1920) == 15u && sgx535_fs_npot_bias_steps(1080) == 15u &&
          sgx535_fs_npot_bias_steps(960) == 16u && sgx535_fs_npot_bias_steps(540) == 14u);
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 1 &&
          util_bitcount(got.texture_mask[0]) == 2u);
    CHECK(box.bias.word[0][0] == box_word(15.0f / (1024.0f * 1920.0f)) &&
          box.bias.word[0][1] == box_word(15.0f / (1024.0f * 1080.0f)) &&
          box.bias.word[1][0] == box_word(16.0f / (1024.0f * 960.0f)) &&
          box.bias.word[1][1] == box_word(14.0f / (1024.0f * 540.0f)) && !box.bias.word[0][2] &&
          !box.bias.word[0][3] && !box.bias.word[1][2] && !box.bias.word[1][3]);
    states[FS].u.fs.backend = two;
    memset(box.npot, 0, sizeof(box.npot));

    /* a box unit beside a bias unit: both biased in one link; when it fails, the box's alone */
    states[FS].u.fs.backend = two;
    box.size[0][0] = 296, box.size[0][1] = 194;
    box.stride[0][0] = box.stride[0][1] = 0;
    box.stride[1][0] = 256, box.stride[1][1] = 64;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 1u && box.biased_calls == 1);
    for (uint32_t t = 0; t < tcs; t++)
        CHECK(box.bias.word[t][0] ==
              box_word(1.0f / (128.0f * (tc[t].location == VARYING_SLOT_TEX1 ? 256.0f : 296.0f))));
    box.link_fails = true;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 2);
    for (uint32_t t = 0; t < tcs; t++)
        CHECK(tc[t].location == VARYING_SLOT_TEX1
                  ? !box.bias.word[t][0] && !box.bias.word[t][1]
                  : box.bias.word[t][0] == box_word(1.0f / (128.0f * 296.0f)));
    box.link_fails = false;
    memset(box.size, 0, sizeof(box.size));
    memset(box.stride, 0, sizeof(box.stride));

    /* a mip-filtered padded volume on unit 0: three sub-draws still merge into one run, which
     * is charged the volume read once per part (each covers the target as a draw alone does) */
    box.volume_mip = 1u;
    /* the charge counts the draw mask's pixels: the 64 x 64 target's viewport */
    const struct pipe_viewport_state viewport_was = c->viewport;
    c->viewport =
        (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
    const struct pipe_draw_info volume_info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias one_part = {0, 3, 0};
    const struct pipe_draw_start_count_bias three_parts[3] = {{0, 3, 0}, {3, 3, 0}, {6, 3, 0}};
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &volume_info, NULL, &one_part, 1, false) == 1 && !c->refusal && !c->error);
    const uint64_t volume_one = c->loop_job;
    CHECK(volume_one);
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &volume_info, NULL, three_parts, 3, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 1 && c->loop_job == 3u * volume_one);
    /* beside loops, whose charge is twice their time: 0.42 s of the read and 0.22 s of vertex loops
     * fit one draw's 0.75 s, though the charges together pass it */
    fragment_instructions = 17800u;
    vertex_loop_k = 20u, vertex_rounds = 100000u;
    const uint64_t vertex_charge = 100001u * sgx535_loop_vertex_price(20u) * SGX535_LOOP_N_OCC;
    const uint64_t volume_charge = 64u * 64u * 17800u * 11u / 4u;
    CHECK(vertex_charge + volume_charge > SGX535_LOOP_BUDGET);
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &volume_info, NULL, &one_part, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 1 && c->loop_job >= vertex_charge + volume_charge);
    /* nor do few vertices refuse it whose loops take more than that by themselves */
    vertex_loop_k = 400u, vertex_rounds = 28000u;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &volume_info, NULL, &one_part, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 1 && c->loop_job - volume_charge > 2u * (uint64_t)SGX535_LOOP_BUDGET);
    /* in two bands of 32 rows: the read is priced by a band's pixels, which fit where the whole
     * target's do not */
    vertex_loop_k = vertex_rounds = 0;
    fragment_instructions = 33000u;
    CHECK(64u * 64u * 33000u / 4u * 11u > SGX535_LOOP_BUDGET);
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &volume_info, NULL, &one_part, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 2 && got.mask_y0[0] == 0 && got.mask_y1[0] == 32 && got.mask_y0[1] == 32 &&
          got.mask_y1[1] == 64);
    /* in bands of 32 rows that each pass it: refused before the first one, which the scissor cuts
     * to 8 rows and which would fit */
    vertex_loop_k = 20u;
    fragment_instructions = 43000u;
    vertex_rounds = 114800u;
    states[RASTER].u.raster.scissor = 1;
    c->scissor = (struct pipe_scissor_state){.minx = 0, .miny = 24, .maxx = 64, .maxy = 64};
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &volume_info, NULL, &one_part, 1, false) != 1 && !c->error && !got.draws &&
          c->refusal && strstr(c->refusal, "padded volume"));
    c->refusal = NULL;
    c->skipped = 0;
    states[RASTER].u.raster.scissor = 0;
    fragment_instructions = vertex_loop_k = vertex_rounds = 0;
    box.volume_mip = 0;
    c->viewport = viewport_was;
    c->loop_job = 0;

    states[FS].u.fs.backend = f32;
    states[ELEMENTS] = elements_was;
    c->vb_count = vb_count;
    memset(c->vb, 0, sizeof(c->vb));
    poulsback_fragment_destroy(two);
    poulsback_fragment_destroy(shared);
    poulsback_fragment_destroy(packed);
    drawing = NULL;
}

/* The kept container of a W x H chain: the unit wraps a power-of-two axis, USE the others. */
static uint32_t period_pot(uint32_t n)
{
    uint32_t p = 1;
    while (p < n)
        p <<= 1;
    return p;
}
static struct poulsback_fragment_texture container_of_size(uint32_t w, uint32_t h)
{
    struct poulsback_fragment_texture t = {.width = w, .height = h, .handle = 5};
    t.stored_size[0] = period_pot(w), t.stored_size[1] = period_pot(h);
    t.form.apron = SGX535_FS_APRON_CONTAINER;
    t.form.container_unit_lod = 3;
    t.form.wrap[0] = w == period_pot(w) ? SGX535_FS_WRAP_HW : SGX535_FS_WRAP_REPEAT;
    t.form.wrap[1] = h == period_pot(h) ? SGX535_FS_WRAP_HW : SGX535_FS_WRAP_REPEAT;
    return t;
}

/* Whether a primitive of MODE over COUNT vertices has all its corners in MASK: each triangle that GL
 * makes of the mode, a quad by either diagonal. */
static bool level_corners(enum mesa_prim mode, unsigned count, uint32_t mask)
{
    const unsigned step = mode == MESA_PRIM_TRIANGLES    ? 3u
                          : mode == MESA_PRIM_QUADS      ? 4u
                          : mode == MESA_PRIM_QUAD_STRIP ? 2u
                                                         : 1u,
                   size = mode == MESA_PRIM_POINTS                                  ? 1u
                          : mode == MESA_PRIM_QUADS || mode == MESA_PRIM_QUAD_STRIP ? 4u
                                                                                    : 3u;
    const bool fan = mode == MESA_PRIM_TRIANGLE_FAN || mode == MESA_PRIM_POLYGON;
    for (unsigned k = 0; k + size <= count; k += step) {
        const uint32_t corners = fan ? 1u | 6u << k : ((1u << size) - 1u) << k;
        if (util_bitcount(mask & corners) >= (int)MIN2(size, 3u))
            return true;
    }
    return false;
}
/* A primitive on the period's upper end reads the period's lower one: every mode, by every set of
 * eight vertices that lie there, in order, by an index list and as an open draw's second call. */
static void period_level(struct poulsback_context *c, float (*st)[2])
{
    static const uint16_t backwards[8] = {7, 6, 5, 4, 3, 2, 1, 0};
    const struct pipe_draw_start_count_bias one = {0, 8, 0}, moved = {0, 8, 40},
                                            two[2] = {{100, 4, 0}, {0, 8, 0}};
    unsigned level = 0, calls = 0;
    for (unsigned mode = 0; mode <= MESA_PRIM_POLYGON; mode++) {
        if (mode && mode < MESA_PRIM_TRIANGLES)
            continue;
        const uint8_t modes[2] = {MESA_PRIM_TRIANGLES, (uint8_t)mode};
        const struct pipe_draw_info arrays = {.mode = (enum mesa_prim)mode, .instance_count = 1},
                                    first = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1},
                                    indexed = {.mode = (enum mesa_prim)mode,
                                               .instance_count = 1,
                                               .index_size = 2,
                                               .has_user_indices = true,
                                               .index.user = backwards};
        for (uint32_t mask = 0; mask < 256u; mask++) {
            const unsigned axis = mask & 1u;
            const bool want = level_corners((enum mesa_prim)mode, 8, mask);
            for (unsigned v = 0; v < 8u; v++) {
                const float at = mask >> v & 1u ? 3.0f : nextafterf(3.0f, 0.0f);
                st[v][axis] = st[47u - v][axis] = at;
                st[v][axis ^ 1u] = st[47u - v][axis ^ 1u] = 3.0f;
                st[100u + v % 4u][axis] = 2.5f;
            }
            CHECK(poulsback_vertex_input_level(c, &arrays, NULL, &one, 1, 1, axis, 3.0f) == want);
            CHECK(poulsback_vertex_input_level(c, &indexed, NULL, &moved, 1, 1, axis, 3.0f) ==
                  want);
            CHECK(poulsback_vertex_input_level(c, &first, modes, two, 2, 1, axis, 3.0f) == want);
            level += want, calls++;
        }
    }
    CHECK(calls == 7u * 256u && level > 256u && level < calls - 256u);
}

/* What a period read meets in one program: a texel at VAR4 times VAR2, plain (COLOUR), with VAR3's
 * derivative added (SLOPE) or VAR4's own (OWN). */
enum meeting { COLOUR, SLOPE, OWN, MEETINGS };
static struct poulsback_fragment *meeting_fragment(enum meeting kind)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "meeting");
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *colour = nir_load_interpolated_input(
        &b, 4, 32, bary, nir_imm_int(&b, 0), .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR2, .num_slots = 1});
    nir_def *c = nir_fmul(&b, box_texel(&b, bary, 0, VARYING_SLOT_VAR4, 0), colour);
    if (kind != COLOUR) {
        nir_def *slope = nir_load_interpolated_input(
            &b, 2, 32, bary, nir_imm_int(&b, 0), .dest_type = nir_type_float32,
            .io_semantics = {.location = kind == OWN ? VARYING_SLOT_VAR4 : VARYING_SLOT_VAR3,
                             .num_slots = 1});
        c = nir_fadd(&b, c, nir_replicate(&b, nir_ddx(&b, nir_channel(&b, slope, 0)), 4));
    }
    nir_store_output(&b, c, nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(f && !refusal);
    return f;
}
/* One call whose coordinates lie WITHIN one period or not and whose VAR2 is an attribute of BYTES or
 * floats: whether it drew, its program into DRAWN. */
static bool meeting_call(struct poulsback_context *c, float (*st)[2], bool within, bool bytes)
{
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 6, 0};
    for (unsigned v = 0; v < 6; v++)
        st[v][0] = (float)(v % 2u), st[v][1] = v % 2u ? within ? 1.0f : 1.5f : 0.0f;
    byte_elements(c, bytes ? 1u << 2 : 0);
    reset(c);
    drawn.count = 0; /* a draw that makes no program leaves none */
    box.biased_calls = 0;
    states[FS].u.fs.skipped.count = 0;
    const int ret = gpu_draw(c, &info, NULL, &d, 1, false);
    CHECK(ret == (drawn.count ? 1 : -EOPNOTSUPP) && !c->error);
    draw_end(c, 0);
    states[FS].u.fs.skipped.count = 0;
    c->refusal = NULL;
    byte_elements(c, 0);
    CHECK(got.draws == (drawn.count != 0));
    return got.draws;
}
/* A program drawn within and beyond one period, from bytes and from floats, in any order, draws each
 * time with the program that a new one gets. A derivative is taken only of a varying that the period
 * read does not scale. */
static void period_meetings(struct poulsback_context *c, float (*st)[2])
{
    static struct drawn_program want[4];
    for (enum meeting kind = COLOUR; kind < MEETINGS; kind++) {
        box.container[0] = container_of_size(128, 112);
        for (unsigned s = 0; s < 4u; s++) {
            struct poulsback_fragment *fresh = states[FS].u.fs.backend = meeting_fragment(kind);
            const bool within = s & 1u, bytes = s & 2u;
            CHECK(meeting_call(c, st, within, bytes));
            CHECK(box.biased_calls == (kind != OWN && within));
            want[s] = drawn;
            poulsback_fragment_destroy(fresh);
        }
        for (unsigned s = 0; s < 4u; s++)
            for (unsigned o = 0; kind == COLOUR && o < s; o++)
                CHECK(want[s].count != want[o].count ||
                      memcmp(want[s].words, want[o].words, want[s].count * 8u));
        struct poulsback_fragment *f = states[FS].u.fs.backend = meeting_fragment(kind);
        for (uint32_t n = 0, r = 1; n < 400u; n++) {
            r = r * 1103515245u + 12345u;
            const unsigned s = r >> 16 & 3u;
            meeting_call(c, st, s & 1u, s & 2u);
            CHECK(drawn.count == want[s].count &&
                  !memcmp(drawn.words, want[s].words, drawn.count * 8u));
        }
        poulsback_fragment_destroy(f);
    }
}

/* Containers within one period (docs/internals/mesa/resources.md#npot-chain-within-one-period): the
 * vertex program maps the coordinate and the PDS reads exactly when each axis that USE would wrap
 * stays within one period over every row the call can fetch; else the plain program and USE. */
static void period_draws(struct poulsback_context *c)
{
    static float st[400][2], position[400][4];
    static uint16_t indices[PERIOD_INDICES + 6u];
    struct poulsback_fragment *const f32 = states[FS].u.fs.backend;
    struct poulsback_fragment *two = box_fragment(false, false),
                              *shared = box_fragment(true, false);
    const struct state elements_was = states[ELEMENTS];
    const uint32_t vb_count = c->vb_count;
    const float up = nextafterf(1.0f, 2.0f), down = nextafterf(0.0f, -1.0f);
    enum { OUTSIDE = -1000 };
    const struct {
        float low, high;
        int periods;
    } walls[] = {
        {0.0f, 1.0f, 0},
        {0.0f, 72.0f / 112.0f, 0},
        {40.0f / 112.0f, 1.0f, 0},
        {0.0f, 0.0f, 0},
        {1.0f, 1.0f, 1},
        {3.0f, 4.0f, 3},
        {3.25f, 3.5f, 3},
        {-1.0f, 0.0f, -1},
        {-0.5f, -0.25f, -1},
        {down, 0.0f, -1},
        {-64.0f, -63.0f, -64},
        {64.0f, 65.0f, 64},
        /* past an end by the least there is */
        {down, 0.5f, OUTSIDE},
        {0.0f, up, OUTSIDE},
        {nextafterf(3.0f, 0.0f), 3.5f, OUTSIDE},
        {3.0f, nextafterf(4.0f, 5.0f), OUTSIDE},
        {0.5f, 1.5f, OUTSIDE},
        {0.0f, 2.0f, OUTSIDE},
        /* too far for the F32 sum */
        {-65.0f, -64.0f, OUTSIDE},
        {65.0f, 66.0f, OUTSIDE},
        {0.0f, INFINITY, OUTSIDE},
        {-INFINITY, 0.0f, OUTSIDE},
        {NAN, NAN, OUTSIDE},
    };
    drawing = c;
    states[ELEMENTS].u.ve.count = 3;
    for (unsigned k = 0; k < 3; k++) {
        states[ELEMENTS].u.ve.components[k] = k ? 2 : 4;
        states[ELEMENTS].u.ve.element[k] = (struct pipe_vertex_element){
            .src_format = k ? PIPE_FORMAT_R32G32_FLOAT : PIPE_FORMAT_R32G32B32A32_FLOAT,
            .src_stride = k ? 8u : 16u,
            .vertex_buffer_index = k ? 1u : 0u};
    }
    c->vb_count = 2;
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = position};
    c->vb[1] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = st};
    c->bound[RASTER]->u.raster.line_width = c->bound[RASTER]->u.raster.point_size = 1.0f;
    box.input[0] = 1, box.input[1] = 2;
    box.container[0] = container_of_size(128, 112);
    states[FS].u.fs.backend = two;
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    CHECK(poulsback_fragment_tcs(draw_fragment(c, MESA_PRIM_TRIANGLES), tc) == 2);
    const unsigned t0 = tc[0].location == VARYING_SLOT_TEX0 ? 0u : 1u;
#define FILL(low, high)                                                                            \
    for (unsigned v = 0; v < ARRAY_SIZE(st); v++)                                                  \
    st[v][0] = (float)(v % 2u), st[v][1] = v % 2u ? (high) : (low)
#define TAKEN() (box.biased_calls == 1 && box.bias.scaled == 1u << t0 && got.program[0] == 2u)
#define KEPT() (!box.biased_calls && got.program[0] == 1u)
    FILL(0.5f, 1.5f);
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && KEPT());
    const uint32_t use_reads = util_bitcount(got.texture_mask[0]),
                   use_instructions = got.instructions[0];
    for (unsigned k = 0; k < ARRAY_SIZE(walls); k++) {
        FILL(walls[k].low, walls[k].high);
        CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0);
        if (walls[k].periods == OUTSIDE) {
            CHECK(KEPT());
            continue;
        }
        const double scale = 112.0 / 128.0;
        CHECK(TAKEN() && box.bias.scale[t0][0] == box_word(1.0f) && !(box.bias.word[t0][0] << 1) &&
              box.bias.scale[t0][1] == box_word((float)scale) &&
              box.bias.word[t0][1] ==
                  box_word((float)(1.0 / (128.0 * 128.0) - walls[k].periods * scale)) &&
              !box.bias.word[t0 ^ 1u][0] && !box.bias.word[t0 ^ 1u][1]);
        CHECK(util_bitcount(got.texture_mask[0]) == use_reads + 1u &&
              got.instructions[0] < use_instructions);
    }
    FILL(0.0f, 1.0f);
    CHECK(box_call(c, MESA_PRIM_LINES) == 0 && KEPT());
    FILL(0.0f, nextafterf(1.0f, 0.0f));
    CHECK(box_call(c, MESA_PRIM_POINTS) == 0 && TAKEN());
    FILL(0.0f, 1.0f);

    /* an axis that the unit wraps loses whole periods, too, the ones about its middle, and one that
     * clamps none; neither reaches farther than 256 texels from zero */
    static const struct {
        float low, high;
        unsigned wrap;
        int periods;
    } spans[] = {
        {0.0f, 1.0f, PIPE_TEX_WRAP_REPEAT, 0},
        {40.0f, 41.0f, PIPE_TEX_WRAP_REPEAT, 40},
        {40.25f, 40.5f, PIPE_TEX_WRAP_REPEAT, 40},
        {-7.0f, -6.0f, PIPE_TEX_WRAP_REPEAT, -7},
        {-0.25f, 0.25f, PIPE_TEX_WRAP_REPEAT, 0},
        {0.0f, 2.0f, PIPE_TEX_WRAP_REPEAT, 1},
        {5.0f, 9.0f, PIPE_TEX_WRAP_REPEAT, 7},
        {63.0f, 65.0f, PIPE_TEX_WRAP_REPEAT, 64},
        {5.0f, 10.0f, PIPE_TEX_WRAP_REPEAT, OUTSIDE},
        {65.0f, 66.0f, PIPE_TEX_WRAP_REPEAT, OUTSIDE},
        {-INFINITY, INFINITY, PIPE_TEX_WRAP_REPEAT, OUTSIDE},
        {-1.0f, 2.0f, PIPE_TEX_WRAP_CLAMP_TO_EDGE, 0},
        {0.0f, 2.25f, PIPE_TEX_WRAP_CLAMP_TO_EDGE, OUTSIDE},
        {40.0f, 41.0f, PIPE_TEX_WRAP_CLAMP_TO_EDGE, OUTSIDE},
        {40.0f, 41.0f, PIPE_TEX_WRAP_MIRROR_REPEAT, OUTSIDE},
    };
    for (unsigned k = 0; k < ARRAY_SIZE(spans); k++) {
        const float low[2] = {spans[k].low}, high[2] = {spans[k].high, 1.0f};
        const unsigned wrap[2] = {spans[k].wrap, PIPE_TEX_WRAP_REPEAT};
        struct unit_map map;
        const bool taken = period_map(&box.container[0], wrap, low, high, &map);
        CHECK(taken == (spans[k].periods != OUTSIDE));
        float word;
        memcpy(&word, &map.word[0], 4);
        CHECK(!taken || (map.scale[0] == box_word(1.0f) && word == (float)-spans[k].periods));
        /* and in a call, whose sampler repeats */
        for (unsigned v = 0; v < 6; v++)
            st[v][0] = v % 2u ? high[0] : low[0];
        if (spans[k].wrap == PIPE_TEX_WRAP_REPEAT)
            CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 &&
                  (taken ? TAKEN() && box.bias.word[t0][0] == map.word[0] : KEPT()));
    }
    /* the texels that are read count, not the image's */
    box.container[0] = container_of_size(128, 300);
    FILL(3.0f, 3.0f + 256.0f / 300.0f - 1e-6f);
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && TAKEN());
    FILL(3.0f, 4.0f);
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && KEPT());

    /* both axes REPEAT: both count */
    box.container[0] = container_of_size(100, 112);
    FILL(0.0f, 1.0f);
    st[4][0] = 1.5f;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && KEPT());
    for (unsigned v = 0; v < 6; v++)
        st[v][0] = 2.0f + (float)v / 5.0f;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && TAKEN() &&
          box.bias.word[t0][0] == box_word((float)(1.0 / (128.0 * 128.0) - 200.0 / 128.0)));
    /* an axis that clamps has neither period nor bias */
    box.container[0].form.wrap[0] = box.container[0].form.wrap[1] = SGX535_FS_WRAP_HW;
    FILL(NAN, NAN);
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && KEPT());
    FILL(0.0f, 1.0f);
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && TAKEN() && !(box.bias.word[t0][0] << 1) &&
          !(box.bias.word[t0][1] << 1) && box.bias.scale[t0][0] == box_word(100.0f / 128.0f));
    box.container[0] = container_of_size(128, 112);
    FILL(0.0f, 1.0f);

    /* a coordinate the vertex program computes, as by a texture matrix, is no copy of an input */
    box.input[0] = -1;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && KEPT());
    box.input[0] = 1;
    /* two units at one coordinate: one map for both, or none */
    states[FS].u.fs.backend = shared;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && KEPT());
    box.container[1] = container_of_size(128, 96);
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && KEPT());
    box.container[1] = container_of_size(128, 112);
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 1 && box.bias.scaled == 1u);
    memset(&box.container[1], 0, sizeof(box.container[1]));
    states[FS].u.fs.backend = two;
    /* the mapped program does not link: USE keeps the read */
    box.link_fails = true;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && box.biased_calls == 1 &&
          got.instructions[0] == use_instructions);
    box.link_fails = false;
    /* the texture has lost its container: the call is drawn again without the map, once, and the
     * next call asks anew */
    const struct pipe_draw_info arrays = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1},
                                indexed = {.mode = MESA_PRIM_TRIANGLES,
                                           .instance_count = 1,
                                           .index_size = 2,
                                           .has_user_indices = true,
                                           .index.user = indices};
#define CALL(info, ...)                                                                            \
    (reset(c), box.biased_calls = 0, memset(box.metric, 0, sizeof(box.metric)),                    \
     gpu_draw(c, &(info), NULL, (const struct pipe_draw_start_count_bias[]){__VA_ARGS__},          \
              ARRAY_SIZE(((const struct pipe_draw_start_count_bias[]){__VA_ARGS__})), false) == 1)
#define ONE(start, count, bias) ((struct pipe_draw_start_count_bias){start, count, bias})
    box.captures = 0, box.lost_at = 1;
    CHECK(CALL(arrays, ONE(0, 6, 0)) && box.biased_calls == 1 && got.draws == 1 &&
          got.program[0] == 1u && c->period_off && !c->refusal);
    CHECK(box.metric[POULSBACK_METRICS_BOX_TAKEN] == 1u &&
          box.metric[POULSBACK_METRICS_BOX_DECLINED] == 1u);
    box.lost_at = 0;
    draw_end(c, 0);
    CHECK(!c->period_off && box_call(c, MESA_PRIM_TRIANGLES) == 0 && TAKEN());

    /* a primitive wholly on the period's upper end is read from its lower one, by USE */
    st[0][1] = st[1][1] = st[2][1] = 1.0f;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && KEPT());
    CHECK(box_call(c, MESA_PRIM_QUADS) == 0 && KEPT());
    st[0][1] = 0.0f;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && TAKEN());
    CHECK(box_call(c, MESA_PRIM_TRIANGLE_FAN) == 0 && TAKEN());
    CHECK(box_call(c, MESA_PRIM_POINTS) == 0 && KEPT());
    /* the axis that the unit wraps has no such end */
    FILL(0.0f, 1.0f);
    for (unsigned v = 0; v < 6; v++)
        st[v][0] = 1.0f;
    CHECK(box_call(c, MESA_PRIM_TRIANGLES) == 0 && TAKEN());
    period_level(c, st);
    FILL(0.0f, 1.0f);

    /* one capture holds the container for every operation of the call, whoever takes it from the
     * texture between two of them: sub-draws that do not merge, slices, the parts of a run without
     * room, bands, the sub-draws of an open draw */
    for (unsigned i = 0; i < 12u; i++)
        indices[i] = (uint16_t)(i % 6u);
    for (unsigned k = 0; k < 5u; k++) {
        static struct poulsback_open_draw open = {
            .mode = {MESA_PRIM_TRIANGLES, MESA_PRIM_TRIANGLES}};
        const struct pipe_draw_start_count_bias one = {0, 12, 0},
                                                two_draws[2] = {
                                                    {0, 6, 0}, {k == 4u ? 12u : 6u, 6, k ? 0 : 12}};
        const bool whole = k == 1u || k == 3u;
        const uint32_t cap_was = stream_cap;
        const struct pipe_viewport_state viewport_was = c->viewport;
        uint32_t draws = 0;
        c->viewport =
            (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
        over_error = -ENOSPC;
        stream_cap = k == 1u || k == 2u ? 24 : cap_was;
        fragment_instructions = k == 3u ? SGX535_LOOP_BAND / (64u * 64u) * 3u / 2u : 0;
        for (uint32_t lost_at = 0; lost_at < 5u; lost_at++) {
            reset(c);
            box.biased_calls = box.captures = box.shared = 0, box.lost_at = lost_at;
            CHECK(gpu_draw(c, k == 4u ? &arrays : &indexed, k == 4u ? &open : NULL,
                           whole ? &one : two_draws, whole ? 1 : 2, false) == 1 &&
                  !c->refusal && !c->error);
            const bool mapped = lost_at != 1u;
            CHECK(c->period_off == !mapped && box.biased_calls == 1u);
            CHECK(!mapped || (box.captures == 1u && box.shared >= 2u));
            CHECK(got.draws >= 2u && (!lost_at || got.draws == draws));
            draws = got.draws;
            uint32_t drawn = 0;
            for (uint32_t i = 0; i < got.draws; i++) {
                CHECK(got.program[i] == (mapped ? 2u : 1u));
                CHECK(k != 3u || got.count[i] == 12u);
                drawn += got.count[i];
            }
            CHECK(drawn == 12u * (k == 3u ? got.draws : 1u));
            draw_end(c, 0);
        }
        box.lost_at = 0;
        stream_cap = cap_was;
        fragment_instructions = 0;
        c->viewport = viewport_was;
    }

    /* lists that join the runs of open calls: the run, and the parts it is split into, share the
     * one capture; a refused bind draws the call again by USE */
    for (unsigned list_first = 0; list_first < 2u; list_first++)
        for (unsigned light = 0; light < 2u; light++) {
            const uint32_t operations = light ? 1u : list_first ? 3u : 4u;
            for (uint32_t refused = 0; refused < operations || refused == light; refused++) {
                split_run(c, list_first, light, refused, 2u, 1u);
                CHECK(box.biased_calls == 1u);
                CHECK(refused == 1u || refused == 2u ||
                      (box.captures == 1u && box.shared == operations));
            }
            box.lost_at = 1;
            split_run(c, list_first, light, 0, 1u, 1u);
            box.lost_at = 0;
        }
    split_after_refused(c);

    /* each of the unit's own reads takes an iteration of the pixel PDS, USE's of one varying take
     * one together: those past the limit are plain reads by USE, still without its map */
    for (unsigned units = 3; units <= 8u; units++)
        for (unsigned varyings = 0; varyings <= 9u; varyings++) {
            struct poulsback_fragment *f = crowded_fragment(units, varyings);
            for (unsigned u = 1; u < units; u++)
                box.container[u] = container_of_size(128, 112);
            states[FS].u.fs.backend = f;
            c->period_off = true;
            CHECK(CALL(arrays, ONE(0, 6, 0)) && !box.biased_calls && got.program[0] == 1u);
            const uint32_t instructions = got.instructions[0];
            draw_end(c, 0);
            CHECK(CALL(arrays, ONE(0, 6, 0)) && box.biased_calls == 1 && got.draws == 1);
            CHECK(!c->refusal && !c->error && !c->period_off && got.program[0] == 2u);
            CHECK(got.instructions[0] < instructions);
            CHECK(box.metric[POULSBACK_METRICS_BOX_TAKEN] == units &&
                  !box.metric[POULSBACK_METRICS_BOX_DECLINED]);
            draw_end(c, 0);
            poulsback_fragment_destroy(f);
        }
    memset(&box.container[1], 0, sizeof(box.container) - sizeof(box.container[0]));
    states[FS].u.fs.backend = two;

    /* every row the call can fetch counts, also one that its index list spans and does not name,
     * and no other */
    st[20][1] = 1.25f;
    CHECK(CALL(arrays, ONE(0, 6, 0), ONE(12, 6, 0)) && box.biased_calls == 1);
    CHECK(CALL(arrays, ONE(0, 6, 0), ONE(18, 6, 0)) && !box.biased_calls);
    CHECK(CALL(arrays, ONE(21, 6, 0)) && box.biased_calls == 1);
    for (unsigned i = 0; i < ARRAY_SIZE(indices); i++)
        indices[i] = (uint16_t)(i % 3u + (i / 3u % 2u) * 27u); /* rows 0..2 and 27..29 */
    CHECK(CALL(indexed, ONE(0, 6, 0)) && !box.biased_calls);
    CHECK(CALL(indexed, ONE(0, 6, 21)) && box.biased_calls == 1);
    CHECK(CALL(indexed, ONE(0, 3, 18)) && !box.biased_calls);
    /* rows and indices that change between two calls are read again */
    st[20][1] = 0.25f;
    CHECK(CALL(indexed, ONE(0, 6, 0)) && box.biased_calls == 1);
    st[1][1] = -0.25f;
    CHECK(CALL(indexed, ONE(0, 6, 0)) && !box.biased_calls);
    CHECK(CALL(indexed, ONE(3, 3, 0)) && box.biased_calls == 1);
    indices[3] = 1;
    CHECK(CALL(indexed, ONE(3, 3, 0)) && !box.biased_calls);
    st[1][1] = 1.0f;
    /* the limits */
    CHECK(CALL(arrays, ONE(0, 255, 0)) && box.biased_calls == 1);
    CHECK(CALL(arrays, ONE(0, 258, 0)) && !box.biased_calls);
    CHECK(CALL(indexed, ONE(0, PERIOD_INDICES, 0)) && box.biased_calls == 1);
    CHECK(CALL(indexed, ONE(0, PERIOD_INDICES + 3u, 0)) && !box.biased_calls);
#undef ONE
#undef CALL
#undef KEPT
#undef TAKEN
#undef FILL
    period_meetings(c, st);
    memset(box.container, 0, sizeof(box.container));
    drawing = NULL;
    states[FS].u.fs.backend = f32;
    poulsback_fragment_destroy(two);
    poulsback_fragment_destroy(shared);
    states[ELEMENTS] = elements_was;
    c->vb_count = vb_count;
}

/* The map's pixels: random walls over part of one period of t, in perspective and cut by the near
 * plane, each attribute iterated in F32 as a plane over w, read nearest from levels 0 to 3. Every
 * pixel must read the texel that GL names, or its neighbour where the position is as near to their
 * edge as USE's own read errs. */
enum period_fault {
    PERIOD_RIGHT,
    PERIOD_LOW_WRAPS,  /* the unit wraps at the container's edge instead of clamping */
    PERIOD_HIGH_BARE,  /* nothing repeats the level's last texel */
    PERIOD_ONE_LONGER, /* the wall reaches one texel past what the scan saw */
};
struct wall_corner {
    double x, y, z; /* the eye's, then the window's x and y */
    float t, map;
};
struct wall_plane {
    float a, b, c;
};
static struct wall_plane wall_plane(const struct wall_corner v[3], float p, float q, float r)
{
    const double x1 = v[1].x - v[0].x, y1 = v[1].y - v[0].y, x2 = v[2].x - v[0].x,
                 y2 = v[2].y - v[0].y, d = x1 * y2 - x2 * y1, dq = (double)q - (double)p,
                 dr = (double)r - (double)p, a = (dq * y2 - dr * y1) / d,
                 b = (dr * x1 - dq * x2) / d;
    return (struct wall_plane){(float)a, (float)b, (float)((double)p - a * v[0].x - b * v[0].y)};
}
static float wall_at(const struct wall_plane *p, unsigned x, unsigned y)
{
    return p->a * ((float)x + 0.5f) + p->b * ((float)y + 0.5f) + p->c;
}
static double wall_random(uint32_t *seed)
{
    *seed = *seed * 1664525u + 1013904223u;
    return (double)(*seed >> 8) / 16777216.0;
}
/* The nearest texel at AT of a level of P texels, N of them the image's, for a unit that reads LOW
 * texels below its coordinate. */
static int wall_texel(float at, uint32_t p, uint32_t n, float low, enum period_fault fault)
{
    const int texel = (int)floorf(at * (float)p - low);
    if (texel < 0)
        return fault == PERIOD_LOW_WRAPS ? (int)p - 1 : 0;
    return texel >= (int)n && fault != PERIOD_HIGH_BARE ? (int)n - 1 : texel;
}
struct wall_count {
    unsigned pixels, wrong;
};
static struct wall_count period_walls(enum period_fault fault, float low)
{
    static const uint32_t sizes[] = {112, 72, 56, 24, 96, 100, 3, 250};
    struct wall_count count = {0};
    uint32_t seed = 535;
    for (unsigned k = 0; k < 800; k++) {
        const uint32_t n = sizes[k % ARRAY_SIZE(sizes)], p = period_pot(n),
                       nk = MAX2(n >> (k / 8u % 4u), 1u), pk = MAX2(p >> (k / 8u % 4u), 1u);
        const struct poulsback_fragment_texture texture = container_of_size(128, n);
        /* near zero, or as far as the map goes */
        const int most = k % 2u ? 4 : (int)(8192u / p) - 1,
                  periods = (int)(wall_random(&seed) * (2.0 * most + 1.0)) - most;
        const double a = floor(wall_random(&seed) * n) / n, b = wall_random(&seed);
        const unsigned kind = (unsigned)(wall_random(&seed) * 4.0);
        /* the whole period, from either end to a texel's edge, or anything */
        double from = kind == 3u ? b : kind == 2u ? a : 0.0, to = kind == 1u ? a : 1.0;
        if (wall_random(&seed) < 0.5) {
            const double t = from;
            from = to, to = t;
        }
        if (from == to)
            continue;
        float t[2] = {(float)(from + periods), (float)(to + periods)};
        struct unit_map map;
        CHECK(period_map(&texture, (unsigned[2]){PIPE_TEX_WRAP_REPEAT},
                         (float[]){0.0f, MIN2(t[0], t[1])}, (float[]){1.0f, MAX2(t[0], t[1])},
                         &map));
        if (fault == PERIOD_ONE_LONGER)
            t[t[1] > t[0]] += 1.0f / (float)n;
        float scale, word;
        memcpy(&scale, &map.scale[1], 4), memcpy(&word, &map.word[1], 4);
        /* an upright wall between two points of the floor plan, part of it behind the eye */
        const double ex[2] = {wall_random(&seed) * 6.0 - 3.0, wall_random(&seed) * 6.0 - 3.0},
                     ez[2] = {wall_random(&seed) * 6.0 - 1.0, wall_random(&seed) * 6.0 + 0.2},
                     ey[2] = {-0.2 - wall_random(&seed) * 2.0, 0.2 + wall_random(&seed) * 2.0};
        struct wall_corner corner[4], cut[8];
        for (unsigned i = 0; i < 4u; i++) {
            const unsigned right = i == 1u || i == 2u, top = i >= 2u;
            corner[i] =
                (struct wall_corner){ex[right], ey[top], ez[right], t[top], t[top] * scale + word};
        }
        unsigned corners = 0;
        for (unsigned i = 0; i < 4u; i++) {
            const struct wall_corner *u = &corner[i], *v = &corner[(i + 1u) % 4u];
            if (u->z >= 0.1)
                cut[corners++] = *u;
            if ((u->z >= 0.1) != (v->z >= 0.1)) {
                const double f = (0.1 - u->z) / (v->z - u->z);
                cut[corners++] = (struct wall_corner){
                    u->x + f * (v->x - u->x), u->y + f * (v->y - u->y), 0.1,
                    u->t + (float)f * (v->t - u->t), u->map + (float)f * (v->map - u->map)};
            }
        }
        for (unsigned i = 0; i < corners; i++)
            cut[i].x = 24.0 + 24.0 * cut[i].x / cut[i].z,
            cut[i].y = 24.0 + 24.0 * cut[i].y / cut[i].z;
        for (unsigned i = 2; i < corners; i++) {
            const struct wall_corner v[3] = {cut[0], cut[i - 1u], cut[i]};
            const double area =
                (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y);
            if (fabs(area) < 0.01)
                continue;
            const float w[3] = {1.0f / (float)v[0].z, 1.0f / (float)v[1].z, 1.0f / (float)v[2].z};
            const struct wall_plane over = wall_plane(v, w[0], w[1], w[2]),
                                    plain =
                                        wall_plane(v, v[0].t * w[0], v[1].t * w[1], v[2].t * w[2]),
                                    mapped = wall_plane(v, v[0].map * w[0], v[1].map * w[1],
                                                        v[2].map * w[2]);
            for (unsigned at = 0; at < 48u * 48u; at++) {
                const unsigned x = at % 48u, y = at / 48u;
                bool in = true;
                for (unsigned j = 0; j < 3u; j++) {
                    const struct wall_corner *q = &v[j], *s = &v[(j + 1u) % 3u];
                    const double side =
                        (s->x - q->x) * (y + 0.5 - q->y) - (s->y - q->y) * (x + 0.5 - q->x);
                    in &= area > 0.0 ? side >= 0.0 : side <= 0.0;
                }
                if (!in)
                    continue;
                /* GL's position: where the pixel's ray meets the wall */
                const double rx = (x + 0.5 - 24.0) / 24.0, ry = (y + 0.5 - 24.0) / 24.0,
                             dx = ex[1] - ex[0], dz = ez[1] - ez[0],
                             z = (ex[0] * dz - ez[0] * dx) / (rx * dz - dx),
                             part = CLAMP((ry * z - ey[0]) / (ey[1] - ey[0]), 0.0, 1.0),
                             exact = (double)t[0] + part * ((double)t[1] - (double)t[0]) - periods,
                             texels = (double)n / p * pk;
                const float inverse = 1.0f / wall_at(&over, x, y),
                            use = wall_at(&plain, x, y) * inverse,
                            direct = wall_at(&mapped, x, y) * inverse;
                const int read = wall_texel(direct, pk, nk, low, fault),
                          use_read = wall_texel((use - floorf(use)) * (float)((double)n / p) +
                                                    1.0f / (128.0f * (float)p),
                                                pk, nk, low, PERIOD_RIGHT),
                          want = MIN2((int)floor((exact > 1.0 ? exact - 1.0 : exact) * texels),
                                      (int)nk - 1);
                /* the unit's step, the bias, and the coordinate's own error twice */
                const double error = fabs((double)use - periods - exact) * texels,
                             near = 1.0 / 64.0 + 1.0 / 128.0 + 2.0 * error, texel = exact * texels,
                             edge = fabs(texel - floor(texel + 0.5));
                count.pixels++;
                CHECK(error < 0.1);
                if (read < 0 || read >= (int)nk)
                    count.wrong++; /* no texel of the level */
                else if (edge > near && fabs(exact - 1.0) * texels > near)
                    count.wrong += read != want || (fault == PERIOD_RIGHT && read != use_read);
                else
                    count.wrong += abs(read - want) > 1;
            }
        }
    }
    return count;
}
static void period_pixels(void)
{
    for (unsigned k = 0; k < 2u; k++) {
        struct wall_count count[4];
        for (unsigned fault = 0; fault < 4u; fault++)
            count[fault] = period_walls((enum period_fault)fault, k ? 1.0f / 64.0f : 0.0f);
        printf("period: %u pixels, %u wrong; planted faults: %u, %u and %u wrong\n",
               count[0].pixels, count[0].wrong, count[1].wrong, count[2].wrong, count[3].wrong);
        CHECK(count[0].pixels > 100000u && !count[PERIOD_RIGHT].wrong);
        CHECK((!k || count[PERIOD_LOW_WRAPS].wrong) && count[PERIOD_HIGH_BARE].wrong &&
              count[PERIOD_ONE_LONGER].wrong);
    }
}

/* Coordinates of their own (docs/internals/mesa/resources.md#coordinates-of-their-own), through
 * twin_prepare and the real gpu_draw: Mesa's external-image lowering of an NV12 read (GstGL's
 * glimagesink on samplerExternalOES) reads TEX0 at unit 0 (the R8 1920 x 1080 luma plane) and
 * unit 1 (the R8G8 960 x 540 chroma plane). The program alone biases neither and both keep the
 * USE map; the variant gives unit 1 a slot of its own (TEX0, SGX535_VERTEX_TWIN), each slot its
 * plane's words, and both reads stay the PDS's. GstGL's 2D convert (TEX0 times tex_scale0 at
 * unit 0, times tex_scale1 at unit 1): both reads move, the first into TEX0's place (no other
 * read keeps it), and the vertex program scales each by its uniforms. One size keeps the
 * program; a scaled variant that does not link draws the program from then on. */
static struct poulsback_fragment *scaled_fragment(bool boxed) /* BOXED: times unit 2 at TEX1 */
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "convert");
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, bary, nir_imm_int(&b, 0), .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_def *texel[2];
    for (unsigned u = 0; u < 2u; u++) {
        nir_def *scale = nir_load_uniform(&b, 2, 32, nir_imm_int(&b, 0), .base = 2u * u, .range = 2,
                                          .dest_type = nir_type_float32);
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->texture_index = tex->sampler_index = u;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_fmul(&b, uv, scale));
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        texel[u] = &tex->def;
    }
    nir_def *product = nir_fmul(&b, texel[0], texel[1]);
    if (boxed)
        product = nir_fmul(&b, product, box_texel(&b, bary, 2, VARYING_SLOT_TEX1, 0));
    nir_store_output(&b, product, nir_imm_int(&b, 0), .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(f && !refusal);
    return f;
}
/* Units 0 and 1 read LOCATION's s and t; with WIDE, nine more varyings (VAR0..VAR8) add into the
 * colour, which leaves no TC slot free. */
static struct poulsback_fragment *pair_fragment(unsigned location, bool wide)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "pair");
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *c =
        nir_fmul(&b, box_texel(&b, bary, 0, location, 0), box_texel(&b, bary, 1, location, 0));
    for (unsigned k = 0; wide && k < 9u; k++)
        c = nir_fadd(&b, c,
                     nir_load_interpolated_input(
                         &b, 4, 32, bary, nir_imm_int(&b, 0), .dest_type = nir_type_float32,
                         .io_semantics = {.location = VARYING_SLOT_VAR0 + k, .num_slots = 1}));
    nir_store_output(&b, c, nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(f && !refusal);
    return f;
}
/* The bound program's twin variants gone, the next frame open (a new variant spends fold_admit's
 * token, one a frame). */
static void twin_reset(struct poulsback_context *c)
{
    for (unsigned k = 0; k < 2u; k++) {
        poulsback_fragment_destroy(states[FS].u.fs.twin[k].fragment);
        states[FS].u.fs.twin[k].fragment = NULL;
        states[FS].u.fs.twin[k].refused_vs = NULL;
        states[FS].u.fs.twin[k].used = false;
    }
    states[FS].u.fs.twin_next = 0;
    c->frames++;
}
static uint32_t twin_call(struct poulsback_context *c)
{
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 6, 0};
    reset(c);
    memset(&box.bias, 0xff, sizeof(box.bias));
    box.biased_calls = 0;
    twin_prepare(c, MESA_PRIM_TRIANGLES);
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    states[FS].u.fs.twin_current = NULL;
    return util_bitcount(got.texture_mask[0]);
}
static void twin_draws(struct poulsback_context *c)
{
    static float st[6][4];
    static const float scale[4] = {1.0f, 1080.0f / 1088.0f, 0.5f, 0.25f};
    struct poulsback_fragment *const f32 = states[FS].u.fs.backend;
    struct poulsback_fragment *shared = box_fragment(true, false),
                              *convert = scaled_fragment(false);
    const struct state elements_was = states[ELEMENTS];
    const uint32_t vb_count = c->vb_count;
    drawing = c;
    states[ELEMENTS].u.ve.count = 2;
    for (unsigned k = 0; k < 2; k++) {
        states[ELEMENTS].u.ve.components[k] = 4;
        states[ELEMENTS].u.ve.element[k] =
            (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                         .src_stride = 16,
                                         .vertex_buffer_index = k};
    }
    static float position[6][4];
    c->vb_count = 2;
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = position};
    c->vb[1] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = st};
    box.npot[0][0] = 1920, box.npot[0][1] = 1080;
    box.npot[1][0] = 960, box.npot[1][1] = 540;
    const uint32_t luma[2] = {box_word(15.0f / (1024.0f * 1920.0f)),
                              box_word(15.0f / (1024.0f * 1080.0f))},
                   chroma[2] = {box_word(16.0f / (1024.0f * 960.0f)),
                                box_word(14.0f / (1024.0f * 540.0f))};
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];

    twin_reset(c);
    /* the external read: the program alone keeps both maps, the variant takes both PDS reads */
    states[FS].u.fs.backend = shared;
    reset(c);
    CHECK(gpu_draw(c, &(struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLES, .instance_count = 1},
                   NULL, &(struct pipe_draw_start_count_bias){0, 6, 0}, 1, false) == 1);
    CHECK(!got.texture_mask[0]);
    CHECK(twin_call(c) == 2u && box.biased_calls == 1 && !box.bias.scaled);
    struct poulsback_fragment *twin = states[FS].u.fs.twin[0].fragment;
    CHECK(twin && poulsback_fragment_tcs(twin, tc) == 2u && tc[0].location == VARYING_SLOT_TEX0 &&
          tc[1].location == (VARYING_SLOT_TEX0 | SGX535_VERTEX_TWIN));
    CHECK(box.bias.word[0][0] == luma[0] && box.bias.word[0][1] == luma[1] &&
          box.bias.word[1][0] == chroma[0] && box.bias.word[1][1] == chroma[1]);
    /* the next draw finds the variant; one size keeps the program */
    CHECK(twin_call(c) == 2u && states[FS].u.fs.twin[0].fragment == twin &&
          !states[FS].u.fs.twin[1].used);
    box.npot[1][0] = 1920, box.npot[1][1] = 1080;
    reset(c);
    twin_prepare(c, MESA_PRIM_TRIANGLES);
    CHECK(!states[FS].u.fs.twin_current);
    box.npot[1][0] = 960, box.npot[1][1] = 540;

    /* the 2D convert: without the variant neither read is the PDS's */
    states[FS].u.fs.backend = convert;
    c->constant[1].data = (uint8_t *)scale, c->constant[1].bytes = sizeof(scale);
    /* one new variant a frame (fold_admit's token): in the frame of the last one the program
     * draws and nothing is cached */
    reset(c);
    twin_prepare(c, MESA_PRIM_TRIANGLES);
    CHECK(!states[FS].u.fs.twin_current && !states[FS].u.fs.twin[1].used);
    c->frames++;
    reset(c);
    CHECK(gpu_draw(c, &(struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLES, .instance_count = 1},
                   NULL, &(struct pipe_draw_start_count_bias){0, 6, 0}, 1, false) == 1);
    CHECK(!got.texture_mask[0]);
    const uint32_t program_instructions = got.instructions[0];
    CHECK(twin_call(c) == 2u && box.biased_calls == 2 && box.bias.scaled == 3u);
    twin = states[FS].u.fs.twin[1].fragment;
    CHECK(twin && poulsback_fragment_tcs(twin, tc) == 2u && tc[0].location == VARYING_SLOT_VAR0 &&
          tc[1].location == (VARYING_SLOT_VAR0 | SGX535_VERTEX_TWIN));
    CHECK(got.instructions[0] < program_instructions);
    for (unsigned t = 0; t < 2u; t++)
        CHECK(box.bias.scale[t][0] == box_word(scale[2u * t]) &&
              box.bias.scale[t][1] == box_word(scale[2u * t + 1u]) &&
              box.bias.word[t][0] == (t ? chroma : luma)[0] &&
              box.bias.word[t][1] == (t ? chroma : luma)[1]);
    /* other tex_scale values: the same variant, the draw's words */
    static float rescale[4];
    memcpy(rescale, scale, sizeof(rescale));
    rescale[0] = 0.75f, rescale[3] = 0.125f;
    c->constant[1].data = (uint8_t *)rescale;
    CHECK(twin_call(c) == 2u && states[FS].u.fs.twin[1].fragment == twin &&
          box.bias.scale[0][0] == box_word(0.75f) && box.bias.scale[1][1] == box_word(0.125f));
    c->constant[1].data = (uint8_t *)scale;
    /* the scaled link fails with the bound vertex program: the program draws, now and at its next
     * draw; another vertex program takes the variant again */
    box.link_fails = true;
    twin_call(c);
    CHECK(!got.texture_mask[0] && states[FS].u.fs.twin[1].fragment == twin &&
          states[FS].u.fs.twin[1].refused_vs == states[VS].u.vs.gpu);
    box.link_fails = false;
    CHECK(twin_call(c) == 0u && !box.biased_calls);
    struct poulsback_vertex_shader *const vs_was = states[VS].u.vs.gpu;
    states[VS].u.vs.gpu = (struct poulsback_vertex_shader *)&states[FS];
    CHECK(twin_call(c) == 2u);
    /* a program made for one draw does not link with it: that draw alone goes without, and the
     * program that it stands for takes the variant */
    states[VS].u.vs.origin = vs_was;
    states[FS].u.fs.twin[1].refused_vs = NULL;
    box.link_fails = true;
    CHECK(twin_call(c) == 0u && got.draws == 1 && states[FS].u.fs.twin[1].fragment == twin);
    box.link_fails = false;
    states[VS].u.vs.origin = NULL;
    states[VS].u.vs.gpu = vs_was;
    CHECK(twin_call(c) == 2u);

    /* beside the scaled reads one inside its box, and the link with all their words fails: the box
     * words alone are linked, with the scale of both coordinates */
    {
        struct poulsback_fragment *f = scaled_fragment(true);
        static float centre[6][4];
        for (unsigned v = 0; v < 6; v++)
            centre[v][0] = (v % 2 ? 295.5f : 0.5f) / 296.0f,
            centre[v][1] = (v % 3 ? 193.5f : 0.5f) / 194.0f;
        twin_reset(c);
        states[FS].u.fs.backend = f;
        states[ELEMENTS].u.ve.count = 3;
        states[ELEMENTS].u.ve.components[2] = 4;
        states[ELEMENTS].u.ve.element[2] =
            (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                         .src_stride = 16,
                                         .vertex_buffer_index = 2};
        c->vb_count = 3;
        c->vb[2] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = centre};
        box.size[2][0] = 296, box.size[2][1] = 194;
        box.fail_call = 2; /* the first asks whether the variant links at all */
        twin_call(c);
        CHECK(box.biased_calls == 3 && got.program[0] == 2u && box.capture_box == 4u);
        box.fail_call = 0;
        const uint32_t tcs = poulsback_fragment_tcs(states[FS].u.fs.twin[0].fragment, tc);
        CHECK(tcs == 3u && util_bitcount(box.bias.scaled) == 2u);
        for (uint32_t t = 0; t < tcs; t++) {
            const bool boxed = tc[t].location == VARYING_SLOT_TEX1;
            const unsigned u = tc[t].location & SGX535_VERTEX_TWIN ? 1u : 0u;
            CHECK(boxed == !(box.bias.scaled >> t & 1u));
            CHECK(box.bias.word[t][0] == (boxed ? box_word(1.0f / (128.0f * 296.0f)) : 0u) &&
                  box.bias.word[t][1] == (boxed ? box_word(1.0f / (128.0f * 194.0f)) : 0u));
            CHECK(boxed || (box.bias.scale[t][0] == box_word(scale[2u * u]) &&
                            box.bias.scale[t][1] == box_word(scale[2u * u + 1u])));
        }
        box.size[2][0] = box.size[2][1] = 0;
        c->vb_count = 2, states[ELEMENTS].u.ve.count = 2;
        twin_reset(c);
        states[FS].u.fs.backend = convert;
        poulsback_fragment_destroy(f);
    }

    /* POT stride images (256 x 256 and 128 x 128): the scaled reads move, 1/128 texel each */
    twin_reset(c);
    memset(box.npot, 0, sizeof(box.npot));
    box.stride[0][0] = box.stride[0][1] = 256;
    box.stride[1][0] = box.stride[1][1] = 128;
    CHECK(twin_call(c) == 2u && box.bias.scaled == 3u &&
          box.bias.word[0][0] == box_word(1.0f / (128.0f * 256.0f)) &&
          box.bias.word[1][1] == box_word(1.0f / (128.0f * 128.0f)));
    memset(box.stride, 0, sizeof(box.stride));
    box.npot[0][0] = 1920, box.npot[0][1] = 1080;
    box.npot[1][0] = 960, box.npot[1][1] = 540;

    /* the fragment backend refuses the variant: the program draws (nothing skipped), and the
     * grouping stays refused */
    twin_reset(c);
    states[FS].u.fs.backend = shared;
    twin_bind_fails = true;
    CHECK(twin_call(c) == 0u && got.draws == 1 && !states[FS].u.fs.twin[0].fragment &&
          states[FS].u.fs.twin[0].used);
    twin_bind_fails = false;
    CHECK(twin_call(c) == 0u);
    /* it refuses the variant after a part of the call is drawn, as a texture's changed form may
     * make it: nothing is drawn twice, the rest is refused. The parts: slices of one sub-draw, the
     * two of a run without room, bands (their first operation draws nothing) */
    for (unsigned k = 0; k < 3u; k++) {
        static const uint16_t indices[12] = {0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5};
        const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                            .instance_count = 1,
                                            .index_size = 2,
                                            .has_user_indices = true,
                                            .index.user = indices};
        const struct pipe_draw_start_count_bias whole = {0, 12, 0},
                                                half[2] = {{0, 6, 0}, {6, 6, 0}};
        const uint32_t cap_was = stream_cap;
        const struct pipe_viewport_state viewport_was = c->viewport;
        c->viewport =
            (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
        twin_reset(c);
        reset(c);
        twin_prepare(c, MESA_PRIM_TRIANGLES);
        CHECK(states[FS].u.fs.twin_current);
        twin_bind_fails = true, twin_bind_after = 1;
        over_error = -ENOSPC;
        if (k < 2u)
            stream_cap = 24;
        else
            fragment_instructions = SGX535_LOOP_BAND / (64u * 64u) * 3u / 2u;
        const int refused =
            gpu_draw(c, &info, NULL, k == 1u ? half : &whole, k == 1u ? 2 : 1, false);
        CHECK(refused < 0 && c->refusal && !c->error);
        CHECK(got.draws == 1 && (got.count[0] == 12u) == (k == 2u));
        stream_cap = cap_was;
        c->viewport = viewport_was;
        fragment_instructions = 0;
        twin_bind_fails = false, twin_bind_after = 0;
        c->refusal = NULL;
        states[FS].u.fs.twin_current = NULL;
    }

    /* open calls whose run is split (split_run) */
    for (unsigned list_first = 0; list_first < 2u; list_first++)
        for (uint32_t refused = 0; refused < (list_first ? 3u : 4u); refused++) {
            twin_reset(c);
            reset(c);
            twin_prepare(c, MESA_PRIM_TRIANGLES);
            CHECK(states[FS].u.fs.twin_current);
            split_run(c, list_first, false, refused, 2u, 1u);
            CHECK(!states[FS].u.fs.twin[0].fragment == (refused == 1u || refused == 2u));
            if (refused)
                continue;
            twin_prepare(c, MESA_PRIM_TRIANGLES);
            CHECK(states[FS].u.fs.twin_current);
            split_after_refused(c);
        }

    /* gl_PointCoord and the colour are no coordinates of their own: read at two sizes they keep
     * the program (and its maps), on points too */
    for (unsigned k = 0; k < 2u; k++) {
        struct poulsback_fragment *f =
            pair_fragment(k ? VARYING_SLOT_COL0 : VARYING_SLOT_PNTC, false);
        CHECK(f && !poulsback_fragment_twin_candidates(f));
        twin_reset(c);
        states[FS].u.fs.backend = f;
        reset(c);
        twin_prepare(c, MESA_PRIM_POINTS);
        CHECK(!states[FS].u.fs.twin_current && !states[FS].u.fs.twin[0].used);
        poulsback_fragment_destroy(f);
    }
    /* no TC slot left (TEX0 and VAR0..VAR8): no variant, the program draws */
    {
        struct poulsback_fragment *f = pair_fragment(VARYING_SLOT_TEX0, true);
        twin_reset(c);
        states[FS].u.fs.backend = f;
        CHECK(f && poulsback_fragment_tcs(f, tc) == 10u &&
              poulsback_fragment_twin_candidates(f) == 3u);
        CHECK(twin_call(c) == 0u && states[FS].u.fs.twin[0].used &&
              !states[FS].u.fs.twin[0].fragment);
        twin_reset(c);
        states[FS].u.fs.backend = f32;
        poulsback_fragment_destroy(f);
    }

    c->constant[1].data = NULL, c->constant[1].bytes = 0;
    memset(box.npot, 0, sizeof(box.npot));
    twin_reset(c);
    states[FS].u.fs.backend = f32;
    states[ELEMENTS] = elements_was;
    c->vb_count = vb_count;
    memset(c->vb, 0, sizeof(c->vb));
    poulsback_fragment_destroy(shared);
    poulsback_fragment_destroy(convert);
    drawing = NULL;
}

/* ---- uniform-value variants (docs/internals/mesa/draw-state.md#uniform-value-variants) ---- */
/* COL0, discarded where a bool (dword 0) holds and its alpha is below 1/2, then halved unless
 * an int (dword 1) is 3. */
static nir_shader *fold_program(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "fold");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *colour = nir_load_interpolated_input(
        &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
    nir_def *test = nir_b2b1(
        &b, nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_bool32));
    nir_if *nif =
        nir_push_if(&b, nir_iand(&b, test, nir_flt_imm(&b, nir_channel(&b, colour, 3), 0.5)));
    nir_demote(&b);
    nir_pop_if(&b, nif);
    nir_def *three = nir_ieq_imm(
        &b, nir_load_uniform(&b, 1, 32, zero, .base = 1, .range = 1, .dest_type = nir_type_int32),
        3);
    nir_store_output(&b, nir_bcsel(&b, three, colour, nir_fmul_imm(&b, colour, 0.5)), zero,
                     .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "fold");
    return b.shader;
}
static void fold_slots_free(struct state *fs)
{
    for (unsigned k = 0; k < POULSBACK_FOLD_SLOTS; k++) {
        poulsback_fragment_destroy(fs->u.fs.fold_slot[k].fragment);
        poulsback_fragment_destroy(fs->u.fs.fold_slot[k].room.other);
    }
    memset(fs->u.fs.fold_slot, 0, sizeof(fs->u.fs.fold_slot));
    fs->u.fs.fold_held = fs->u.fs.fold_last = fs->u.fs.fold_spent = 0;
    fs->u.fs.fold_uses = fs->u.fs.fold_refill = fs->u.fs.fold_frame = 0;
}
static uint32_t fold_cb[2];
/* One draw of a triangle from a user pointer (no open draw) in frame FRAME with the constants
 * BOOL_WORD and INT_WORD: whether a variant was compiled for it. */
static bool fold_draw(struct poulsback_context *c, uint64_t frame, uint32_t bool_word,
                      uint32_t int_word)
{
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 3, 0};
    const uint64_t compiled = states[FS].u.fs.fold_frame;
    c->frames = frame;
    fold_cb[0] = bool_word, fold_cb[1] = int_word;
    draw(&c->base, &info, 0, NULL, &d, 1);
    CHECK(!c->error && !states[FS].u.fs.fold_current);
    return states[FS].u.fs.fold_frame != compiled;
}
/* A program whose guards test a bool and an int: the draws alternate variants with and without the
 * discard (pass types 0 and 4) and every draw is drawn; a folded int is no SA word; ~0 and 1 are
 * one key; the program's first key compiles at once, a later one in its second frame; two keys
 * more than variants in turn compile once a frame at most, 16 times from a full budget, then two
 * of them run the program, and one compile per 64 frames after that; ten map changes (two keys
 * each, twenty in all) each end on variants; a dword past the constant buffer leaves the draw to
 * the program, refused as without folds. */
static void fold_draws(struct poulsback_context *c)
{
    nir_shader *nir = fold_program();
    const char *refusal = NULL;
    const struct state saved = states[FS];
    struct state *fs = &states[FS];
    memset(&fs->u.fs, 0, sizeof(fs->u.fs));
    fs->u.fs.nir = nir;
    fs->u.fs.backend = poulsback_fragment_create(SGX_USE_SGX535, nir, &refusal);
    CHECK(fs->u.fs.backend && !refusal);
    fs->u.fs.folds =
        (uint8_t)poulsback_fragment_folds(fs->u.fs.backend, fs->u.fs.nir, fs->u.fs.fold);
    CHECK(fs->u.fs.folds == 2 && fs->u.fs.fold[0].dword == 0 && fs->u.fs.fold[0].kind == 2 &&
          fs->u.fs.fold[1].dword == 1 && fs->u.fs.fold[1].kind == 1);
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->vb[0].is_user_buffer = true;
    c->constant[1].data = (uint8_t *)fold_cb, c->constant[1].bytes = sizeof(fold_cb);

    /* the first key: its variant at once */
    reset(c);
    CHECK(fold_draw(c, 1, 0, 9) && got.draws == 1 && got.pass[0] == 0);
    /* two new keys, each twice: the program */
    reset(c);
    CHECK(!fold_draw(c, 1, 0, 3) && !fold_draw(c, 1, ~0u, 3));
    CHECK(!fold_draw(c, 1, 0, 3) && !fold_draw(c, 1, 1, 3) && got.draws == 4);
    for (unsigned k = 0; k < 4; k++)
        CHECK(got.pass[k] == 4 && got.fragment[k] == got.fragment[0]);
    /* the guard off, on (~0), off, on (1): two compiles in two frames, then hits in one */
    reset(c);
    CHECK(fold_draw(c, 2, 0, 3) && fold_draw(c, 3, ~0u, 3));
    CHECK(!fold_draw(c, 3, 0, 3) && !fold_draw(c, 3, 1, 3) && !fold_draw(c, 3, 0, 7));
    CHECK(got.draws == 5 && got.pass[0] == 0 && got.pass[1] == 4 && got.pass[2] == 0 &&
          got.pass[3] == 4 && got.fragment[0] == got.fragment[2] &&
          got.fragment[1] == got.fragment[3] && got.fragment[0] != got.fragment[1]);
    /* the fifth draw's key is new in frame 3: the program; then in frame 4 it compiles,
     * and the other two keys still hit */
    CHECK(got.pass[4] == 4 && got.fragment[4] != got.fragment[1]);
    const uint64_t off = got.fragment[0], on = got.fragment[1], program = got.fragment[4];
    reset(c);
    CHECK(!fold_draw(c, 3, 0, 3) && fold_draw(c, 4, 0, 7) && !fold_draw(c, 4, 1, 3));
    CHECK(got.draws == 3 && got.fragment[0] == off && got.fragment[2] == on && got.pass[1] == 0 &&
          got.fragment[1] != program && got.fragment[1] != off);
    /* the folded int makes no SA word; for the program the draw compares it with 3 (1.0) */
    CHECK(!got.three[0] && !got.three[2]);
    reset(c);
    fs->u.fs.folds = 0;
    fold_draw(c, 4, 0, 3);
    fs->u.fs.folds = 2;
    CHECK(got.draws == 1 && got.fragment[0] == program && got.three[0]);

    /* an int that changes on every draw (two values more than slots): at most one compile a
     * frame, the first for the program's first key, sixteen from the full budget, then the
     * program; one per 64 frames after */
    enum { TURNS = POULSBACK_FOLD_SLOTS + 2u };
    fold_slots_free(fs);
    unsigned compiles = 0;
    for (uint64_t frame = 100; frame < 120; frame++) {
        unsigned in_frame = 0, program_draws = 0;
        reset(c);
        for (unsigned k = 0; k < TURNS; k++)
            in_frame += fold_draw(c, frame, 0, 10u + k);
        CHECK(in_frame == (frame < 116 ? 1u : 0u) && got.draws == TURNS);
        compiles += in_frame;
        for (unsigned k = 0; k < TURNS; k++)
            program_draws += got.pass[k] == 4; /* the program, discard and all */
        CHECK(frame < 116 || program_draws == 2);
    }
    CHECK(compiles == 16);
    /* the bucket empty: one token back per 64 frames, 640 frames ten compiles */
    compiles = 0;
    for (uint64_t frame = 120; frame < 120 + 640; frame++) {
        reset(c);
        for (unsigned k = 0; k < TURNS; k++)
            compiles += fold_draw(c, frame, 0, 10u + k);
    }
    CHECK(compiles == 10);

    /* ten maps of 300 frames, each with two keys of its own: every map ends on its variants */
    for (unsigned map = 0; map < 10; map++) {
        const uint64_t first = 1000 + 300u * map;
        for (uint64_t frame = first; frame < first + 300; frame++) {
            reset(c);
            fold_draw(c, frame, 0, 100u + 2u * map);
            fold_draw(c, frame, 0, 101u + 2u * map);
        }
        CHECK(got.draws == 2 && got.pass[0] == 0 && got.pass[1] == 0 &&
              got.fragment[0] != got.fragment[1]);
    }

    /* the int's dword past the buffer: the program's own refusal, as without folds */
    reset(c);
    c->constant[1].bytes = 4;
    fold_draw(c, 5000, 0, 3);
    const char *folded = c->refusal;
    const uint32_t drawn = got.draws;
    fs->u.fs.folds = 0;
    fold_draw(c, 5001, 0, 3);
    CHECK(c->refusal && folded && !strcmp(folded, c->refusal) && drawn == got.draws && !drawn);

    c->constant[1].data = NULL, c->constant[1].bytes = 0;
    c->vb[0].is_user_buffer = false;
    drawing = NULL;
    fold_slots_free(fs);
    poulsback_fragment_destroy(fs->u.fs.backend);
    ralloc_free(nir);
    states[FS] = saved;
}

/* Unit 0's texel, blended over the target, through a loop that an int (dword 0) ends: each round
 * multiplies by one vec4 of an array (from dword 4) and adds two more. A clip to boxes has this
 * shape. */
static nir_shader *fold_loop_program(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "fold-loop");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *count =
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
    nir_variable *round = nir_local_variable_create(b.impl, glsl_int_type(), "round");
    nir_variable *sum = nir_local_variable_create(b.impl, glsl_vec4_type(), "sum");
    nir_store_var(&b, round, zero, 1);
    nir_store_var(&b, sum, box_texel(&b, bary, 0, VARYING_SLOT_TEX0, 0), 15);
    nir_push_loop(&b);
    {
        nir_def *i = nir_load_var(&b, round), *value = nir_load_var(&b, sum);
        nir_break_if(&b, nir_ige(&b, i, count));
        for (unsigned k = 0; k < 3; k++) {
            nir_def *box =
                nir_load_uniform(&b, 4, 32, nir_iadd_imm(&b, nir_imul_imm(&b, i, 12), 4u * k),
                                 .base = 4, .range = 16 * 12, .dest_type = nir_type_float32);
            value = k ? nir_fadd(&b, value, box) : nir_fmul(&b, value, box);
        }
        nir_store_var(&b, sum, value, 15);
        nir_store_var(&b, round, nir_iadd_imm(&b, i, 1), 1);
    }
    nir_pop_loop(&b, NULL);
    nir_store_output(&b, nir_load_var(&b, sum), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "fold-loop");
    return b.shader;
}
/* A variant that compiles alone and is refused at its draw: unrolled for 12 rounds it fills SA, and
 * the draw's texture (filtered in USE) and blend need more words. The program draws the call, each
 * sub-draw once and with no reason left, and the variant stands aside; the variant for 2 rounds
 * draws throughout. Where the program is refused as well, the variant is made again with more room
 * and draws from then on. One refused for another reason is dropped. */
static void fold_refused_draws(struct poulsback_context *c)
{
    static uint32_t cb[4 + 16 * 12];
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias three[3] = {{0, 3, 0}, {3, 3, 0}, {6, 3, 0}};
    nir_shader *nir = fold_loop_program();
    const char *refusal = NULL;
    const struct state saved = states[FS], blend = states[BLEND];
    struct state *fs = &states[FS];
    memset(&fs->u.fs, 0, sizeof(fs->u.fs));
    fs->u.fs.nir = nir;
    fs->u.fs.backend = poulsback_fragment_create(SGX_USE_SGX535, nir, &refusal);
    CHECK(fs->u.fs.backend && !refusal);
    fs->u.fs.folds =
        (uint8_t)poulsback_fragment_folds(fs->u.fs.backend, fs->u.fs.nir, fs->u.fs.fold);
    CHECK(fs->u.fs.folds == 1 && fs->u.fs.fold[0].dword == 0 && fs->u.fs.fold[0].kind == 1);
    states[BLEND].u.blend.rt[0] =
        (struct pipe_rt_blend_state){.blend_enable = 1,
                                     .rgb_func = PIPE_BLEND_ADD,
                                     .rgb_src_factor = PIPE_BLENDFACTOR_ONE,
                                     .rgb_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
                                     .alpha_func = PIPE_BLEND_ADD,
                                     .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
                                     .alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
                                     .colormask = PIPE_MASK_RGBA};
    c->state_serial++; /* the packed fragment state is cached per serial */
    memset(&box, 0, sizeof(box));
    box.container[0] = (struct poulsback_fragment_texture){
        .width = 64, .height = 64, .handle = 5, .form.linear = 1};
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->vb[0].is_user_buffer = true;
    c->constant[1].data = (uint8_t *)cb, c->constant[1].bytes = sizeof(cb);
    for (unsigned k = 4; k < 4 + 16 * 12; k++)
        cb[k] = UINT32_C(0x3f000000); /* a factor of 0.0 would leave the texel unread */

    /* the program's own identity */
    reset(c);
    c->refusal = NULL;
    fs->u.fs.folds = 0;
    cb[0] = 12, c->frames = 1;
    draw(&c->base, &info, 0, NULL, three, 1);
    CHECK(!c->error && !c->refusal && got.draws == 1);
    const uint64_t program = got.fragment[0];
    fs->u.fs.folds = 1;

    /* 2 rounds: the variant at once, as the program's first value */
    reset(c);
    cb[0] = 2, c->frames = 3;
    draw(&c->base, &info, 0, NULL, three, 1);
    CHECK(!c->error && !c->refusal && got.draws == 1 && got.fragment[0] != program);
    const uint64_t variant = got.fragment[0];

    /* 12 rounds: compiled as the value comes again, and drawn by the program, in one call of three
     * sub-draws */
    reset(c);
    cb[0] = 12, c->frames = 4;
    draw(&c->base, &info, 0, NULL, three, 1);
    CHECK(!c->error && !c->refusal && got.draws == 1 && got.fragment[0] == program);
    CHECK(!fs->u.fs.fold_slot[1].fragment);
    reset(c);
    c->frames = 5;
    binds = 0;
    draw(&c->base, &info, 0, NULL, three, 3);
    CHECK(!c->error && !c->refusal && got.draws == 3 && binds == 4);
    for (unsigned k = 0; k < 3; k++)
        CHECK(got.fragment[k] == program && got.count[k] == 3);
    CHECK(!fs->u.fs.fold_slot[0].aside && fs->u.fs.fold_slot[1].aside);

    /* from then on at once, without a compile in any later frame; 2 rounds keep their variant */
    const uint64_t compiled = fs->u.fs.fold_frame;
    reset(c);
    binds = 0;
    for (unsigned k = 0; k < 8; k++) {
        cb[0] = k & 1 ? 2 : 12, c->frames = 6 + k;
        draw(&c->base, &info, 0, NULL, three, 1);
    }
    CHECK(!c->error && !c->refusal && got.draws == 8 && binds == 8);
    CHECK(fs->u.fs.fold_frame == compiled);
    for (unsigned k = 0; k < 8; k++)
        CHECK(got.fragment[k] == (k & 1 ? variant : program));

    /* the program refused too: the variant with more room, and at once in the next draw */
    reset(c);
    cb[0] = 12, c->frames = 14;
    program_bind_fails = true;
    draw(&c->base, &info, 0, NULL, three, 1);
    program_bind_fails = false;
    CHECK(!c->error && !c->refusal && got.draws == 1);
    const uint64_t roomy = got.fragment[0];
    CHECK(roomy != program && roomy != variant && fs->u.fs.fold_slot[1].room.tries &&
          !fs->u.fs.fold_slot[1].aside);
    reset(c);
    binds = 0;
    draw(&c->base, &info, 0, NULL, three, 1);
    CHECK(!c->error && !c->refusal && got.draws == 1 && binds == 1 && got.fragment[0] == roomy);

    /* 1 round as a later new value, a loop that ends within the budget: the program */
    reset(c);
    cb[0] = 1, c->frames = 19;
    draw(&c->base, &info, 0, NULL, three, 1);
    CHECK(!c->error && !c->refusal && got.draws == 1 && got.fragment[0] == program);
    CHECK(fs->u.fs.fold_frame == compiled);

    /* 13 rounds as a later new value, which the loop budget cuts on a target of 4096 x 4096: the
     * variant at once instead of the program, refused at its draw, so the program after all, in
     * bands, and one report */
    const struct pipe_framebuffer_state fb = c->fb;
    const struct pipe_viewport_state viewport = c->viewport;
    c->fb.width = c->fb.height = 4096;
    c->viewport =
        (struct pipe_viewport_state){.scale = {2048, 2048, 1}, .translate = {2048, 2048, 0}};
    reset(c);
    cb[0] = 13, c->frames = 20, c->loop_job = 0;
    draw(&c->base, &info, 0, NULL, three, 1);
    c->fb = fb, c->viewport = viewport, c->loop_job = 0;
    CHECK(!c->error && !c->refusal && got.draws > 1 && fs->u.fs.fold_frame == 20);
    for (uint32_t k = 0; k < got.draws; k++)
        CHECK(got.fragment[k] == program && got.count[k] == 3);
    CHECK(fs->u.fs.fold_slot[fs->u.fs.fold_last].used &&
          fs->u.fs.fold_slot[fs->u.fs.fold_last].aside);
    CHECK(truncated_reports == 1); /* the program's own draw, at the end */
    truncated_reports = 0;

    /* 3 rounds as a later new value, the program without a vertex link: the variant at once */
    reset(c);
    cb[0] = 3, c->frames = 30;
    links_refused = 1;
    draw(&c->base, &info, 0, NULL, three, 1);
    CHECK(!c->error && !c->refusal && got.draws == 1 && got.fragment[0] != program);
    CHECK(!links_refused && fs->u.fs.fold_slot[fs->u.fs.fold_last].fragment);

    /* 4 rounds, the variant refused for no want of constants: the program, and no variant is kept */
    reset(c);
    cb[0] = 4, c->frames = 40;
    draw(&c->base, &info, 0, NULL, three, 1);
    CHECK(got.draws == 1 && got.fragment[0] == program);
    reset(c);
    c->frames = 41;
    binds = 0, bind_fails_at = 1;
    draw(&c->base, &info, 0, NULL, three, 1);
    bind_fails_at = 0;
    CHECK(!c->error && !c->refusal && got.draws == 1 && got.fragment[0] == program);
    CHECK(fs->u.fs.fold_slot[fs->u.fs.fold_last].used &&
          !fs->u.fs.fold_slot[fs->u.fs.fold_last].fragment);

    c->constant[1].data = NULL, c->constant[1].bytes = 0;
    c->vb[0].is_user_buffer = false;
    drawing = NULL;
    memset(&box, 0, sizeof(box));
    fold_slots_free(fs);
    poulsback_fragment_destroy(fs->u.fs.backend);
    ralloc_free(nir);
    states[FS] = saved, states[BLEND] = blend;
    c->state_serial++;
}

/* QuakeSpasm 0.96.3's world guards on COL0 (test_blitter_fs.c quake_world has the textures):
 * UseLightmapOnly (dword 6) replaces the colour, UseAlphaTest (2) discards below 0.666,
 * UseLightmapWide (5) and UseOverbright (1) scale by 4 and 2, UseFullbrightTex (0) adds the
 * colour's swizzle, then the fog of gl_Fog.density (4) towards the colour at 8-11; alpha at 3. */
enum { FW_FULL, FW_OVER, FW_TEST, FW_ALPHA, FW_DENSITY, FW_WIDE, FW_ONLY, FW_FOG = 8 };
static nir_def *fw_bool(nir_builder *b, unsigned dword)
{
    return nir_b2b1(b, nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = (int)dword, .range = 1,
                                        .dest_type = nir_type_bool32));
}
static nir_def *fw_guard(nir_builder *b, unsigned dword, nir_def *colour)
{
    nir_if *nif = nir_push_if(b, fw_bool(b, dword));
    nir_def *then;
    if (dword == FW_ONLY)
        then = nir_imm_vec4(b, 0.5f, 0.5f, 0.5f, 1.0f);
    else if (dword == FW_FULL)
        then = nir_fadd(b, colour, nir_swizzle(b, colour, (unsigned[]){2, 1, 0, 3}, 4));
    else {
        const float k = dword == FW_WIDE ? 4.0f : 2.0f;
        then = nir_fmul(b, colour, nir_imm_vec4(b, k, k, k, 1.0f));
    }
    nir_push_else(b, nif);
    nir_pop_if(b, nif);
    return nir_if_phi(b, then, colour);
}
static nir_shader *fold_world_program(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "fold-world");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *colour = nir_load_interpolated_input(
        &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
    colour = fw_guard(&b, FW_ONLY, colour);
    nir_if *nif = nir_push_if(
        &b, nir_iand(&b, fw_bool(&b, FW_TEST), nir_flt_imm(&b, nir_channel(&b, colour, 3), 0.666)));
    nir_demote(&b);
    nir_pop_if(&b, nif);
    colour = fw_guard(&b, FW_WIDE, colour);
    colour = fw_guard(&b, FW_OVER, colour);
    colour = fw_guard(&b, FW_FULL, colour);
    colour = nir_fsat(&b, colour);
    nir_def *density = nir_load_uniform(&b, 1, 32, zero, .base = FW_DENSITY, .range = 1,
                                        .dest_type = nir_type_float32);
    nir_def *x =
        nir_fmul(&b, nir_fmul(&b, nir_fneg(&b, density), density), nir_channel(&b, colour, 2));
    nir_def *fog = nir_fsat(&b, nir_fexp2(&b, nir_fmul_imm(&b, x, M_LOG2E)));
    colour = nir_flrp(&b,
                      nir_load_uniform(&b, 4, 32, zero, .base = FW_FOG, .range = 4,
                                       .dest_type = nir_type_float32),
                      colour, nir_replicate(&b, fog, 4));
    colour = nir_vector_insert_imm(&b, colour,
                                   nir_load_uniform(&b, 1, 32, zero, .base = FW_ALPHA, .range = 1,
                                                    .dest_type = nir_type_float32),
                                   3);
    nir_store_output(&b, colour, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "fold-world");
    return b.shader;
}
/* A world frame's key mix (alpha test and fullbright on and off; lightmap, overbright and fog
 * fixed), eight draws a frame: its four keys compile in its first four frames, one a frame, and
 * then have their variants: no compile, no draw of the program and no variant replaced over the
 * next 200 frames; each draw is opaque unless its alpha test is on. All six dwords are candidates.
 */
static void fold_world_draws(struct poulsback_context *c)
{
    nir_shader *nir = fold_world_program();
    const char *refusal = NULL;
    const struct state saved = states[FS];
    struct state *fs = &states[FS];
    static uint32_t cb[12];
    static const uint8_t mix[8][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1},
                                      {1, 1}, {0, 0}, {0, 1}, {1, 0}};
    memset(&fs->u.fs, 0, sizeof(fs->u.fs));
    fs->u.fs.nir = nir;
    fs->u.fs.backend = poulsback_fragment_create(SGX_USE_SGX535, nir, &refusal);
    CHECK(fs->u.fs.backend && !refusal);
    fs->u.fs.folds =
        (uint8_t)poulsback_fragment_folds(fs->u.fs.backend, fs->u.fs.nir, fs->u.fs.fold);
    CHECK(fs->u.fs.folds == 6 && fs->u.fs.fold[0].dword == FW_TEST);
    drawing = c;
    c->supported =
        (struct poulsback_supported){.serial = c->state_serial, .valid = true, .ok = true};
    c->vb[0].is_user_buffer = true;
    c->constant[1].data = (uint8_t *)cb, c->constant[1].bytes = sizeof(cb);
    memset(cb, 0, sizeof(cb));
    cb[FW_OVER] = 1, cb[FW_ALPHA] = 0x3f800000u, cb[FW_DENSITY] = 0x3e800000u; /* 1.0, 0.25 */
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 3, 0};
    uint64_t variant[4] = {0};
    unsigned compiles = 0;
    for (uint64_t frame = 200; frame < 404; frame++) {
        unsigned in_frame = 0;
        reset(c);
        c->frames = frame;
        for (unsigned k = 0; k < 8; k++) {
            const uint64_t compiled = fs->u.fs.fold_frame;
            cb[FW_TEST] = mix[k][0], cb[FW_FULL] = mix[k][1] ? ~0u : 0u;
            draw(&c->base, &info, 0, NULL, &d, 1);
            CHECK(!c->error && !fs->u.fs.fold_current);
            in_frame += fs->u.fs.fold_frame != compiled;
        }
        CHECK(in_frame == (frame < 204 ? 1u : 0u) && got.draws == 8);
        compiles += in_frame;
        if (frame < 204)
            continue;
        for (unsigned k = 0; k < 8; k++) {
            const unsigned key = mix[k][0] | mix[k][1] << 1;
            if (!variant[key])
                variant[key] = got.fragment[k];
            CHECK(got.fragment[k] == variant[key] && got.pass[k] == (mix[k][0] ? 4u : 0u));
        }
    }
    /* the program itself, for its identity */
    reset(c);
    fs->u.fs.folds = 0;
    draw(&c->base, &info, 0, NULL, &d, 1);
    CHECK(!c->error && got.draws == 1 && got.pass[0] == 4);
    CHECK(compiles == 4);
    for (unsigned k = 0; k < 4; k++) {
        CHECK(variant[k] && variant[k] != got.fragment[0]);
        for (unsigned j = 0; j < k; j++)
            CHECK(variant[j] != variant[k]);
    }
    for (unsigned k = 0; k < POULSBACK_FOLD_SLOTS; k++)
        CHECK(!fs->u.fs.fold_slot[k].fragment == (k >= 4));

    c->constant[1].data = NULL, c->constant[1].bytes = 0;
    c->vb[0].is_user_buffer = false;
    drawing = NULL;
    fold_slots_free(fs);
    poulsback_fragment_destroy(fs->u.fs.backend);
    ralloc_free(nir);
    states[FS] = saved;
}

/* A call's straight-line vertex code is charged to its job at SGX535_LOOP_JOB's rate, once per
 * vertex invocation (gpu_draw): with the job SLACK short of full, a 6-vertex call of a program
 * at the code cap passes it and starts another job; a short program's does not. */
static void straight_line_split(struct poulsback_context *c)
{
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 6, 0};
    const uint64_t slack = 6u * 1000u;
    for (unsigned long_program = 0; long_program < 2u; long_program++) {
        reset(c);
        frame_draws = 1; /* the job holds a draw */
        plain_instructions = long_program ? SGX535_VERTEX_MAX_CODE : 16u;
        c->loop_job = SGX535_LOOP_JOB - slack;
        const uint32_t splits = c->capacity[CAPACITY_LOOP], waited = idle_waits;
        CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
        /* without a loop it does not wait for the job before it */
        CHECK(c->capacity[CAPACITY_LOOP] == splits + long_program && idle_waits == waited);
        /* the call's charge, 6 x the program's instructions, joins the job (this fixture's frame
         * boundary keeps the sum; the real frame start clears it) */
        CHECK(c->loop_job == SGX535_LOOP_JOB - slack + 6u * plain_instructions);
    }
    plain_instructions = 0;
    c->loop_job = 0;
}
/* A gradient after a loop of at most 20 rounds with a per-pixel exit: per-pixel flow refuses it, so
 * it is unrolled (poulsback_fragment_unrolled). Its draw charges its whole program per target
 * pixel to the job's loop sum (no loop cap stops it), its sub-draws never merge into one run, and
 * a target where it passes SGX535_LOOP_BAND draws in bands of its rows. */
static void unrolled_charge(struct poulsback_context *c)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "unrolled");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *exit_at = nir_load_interpolated_input(
        &b, 1, 32, nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH), zero,
        .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_variable *round = nir_local_variable_create(b.impl, glsl_int_type(), "round");
    nir_variable *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
    nir_store_var(&b, round, zero, 1);
    nir_store_var(&b, sum, nir_imm_float(&b, 0.0f), 1);
    nir_push_loop(&b);
    {
        nir_def *i = nir_load_var(&b, round);
        nir_break_if(&b, nir_ige_imm(&b, i, 20));
        nir_break_if(&b, nir_fge(&b, nir_i2f32(&b, i), exit_at));
        nir_store_var(&b, sum, nir_fadd_imm(&b, nir_load_var(&b, sum), 0.0625f), 1);
        nir_store_var(&b, round, nir_iadd_imm(&b, i, 1), 1);
    }
    nir_pop_loop(&b, NULL);
    nir_def *total = nir_load_var(&b, sum);
    nir_store_output(&b, nir_vec4(&b, total, nir_ddx(&b, total), total, nir_imm_float(&b, 1.0f)),
                     zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal && poulsback_fragment_unrolled(f));
    struct poulsback_fragment *saved = states[FS].u.fs.backend;
    states[FS].u.fs.backend = f;
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 3, 0};
    c->viewport =
        (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    /* 64 x 64 pixels times the program's (unrolled: at least one instruction a round) */
    CHECK(c->loop_job && c->loop_job % (64u * 64u) == 0 && c->loop_job / (64u * 64u) >= 20u);
    /* three sub-draws stay three operations, each charged the whole target (a run would charge
     * it once for all of them) */
    const uint64_t one = c->loop_job;
    const struct pipe_draw_start_count_bias three[3] = {{0, 3, 0}, {3, 3, 0}, {6, 3, 0}};
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, three, 3, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 3 && c->loop_job == 3u * one);
    /* a 4096 x 4096 target, where the program passes SGX535_LOOP_BAND: drawn in bands of
     * even rows */
    reset(c);
    c->loop_job = 0;
    c->fb.width = c->fb.height = 4096;
    c->viewport =
        (struct pipe_viewport_state){.scale = {2048, 2048, 0.5f}, .translate = {2048, 2048, 0.5f}};
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws > 1 && got.mask_y0[0] == 0 && got.mask_y1[got.draws - 1] == 4096);
    for (uint32_t k = 0; k < got.draws; k++)
        CHECK(!(got.mask_y1[k] & 1) && (!k || got.mask_y0[k] == got.mask_y1[k - 1]) &&
              (uint64_t)(got.mask_y1[k] - got.mask_y0[k]) * 4096u * got.instructions[k] <=
                  SGX535_LOOP_BAND);
    c->fb.width = c->fb.height = 64;
    c->viewport =
        (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
    c->refusal = NULL;
    states[FS].u.fs.backend = saved;
    poulsback_fragment_destroy(f);
    ralloc_free(b.shader);
}

/* A fragment program with ROUNDS chained multiply-adds of a varying outside any loop, and one
 * loop (capped: no static bound, no per-pixel discard) of BODY more whose rounds a varying ends
 * (LOOP BUDGET_VARYING: no known bound, per-pixel flow), the float uniform at dword 0
 * (BUDGET_UNIFORM: a known bound) or a counter doubled up to that uniform (BUDGET_DOUBLING: no
 * known bound, uniform flow). */
enum { BUDGET_STRAIGHT, BUDGET_VARYING, BUDGET_UNIFORM, BUDGET_DOUBLING };
static struct poulsback_fragment *budget_program(unsigned rounds, unsigned loop, unsigned body,
                                                 nir_shader **out)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "budget");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *in = nir_load_interpolated_input(
        &b, 1, 32, nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH), zero,
        .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_def *total = in;
    if (loop) {
        nir_def *limit = loop == BUDGET_VARYING
                             ? in
                             : nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 4,
                                                .dest_type = nir_type_float32);
        nir_variable *x = nir_local_variable_create(b.impl, glsl_float_type(), "x");
        nir_store_var(&b, x, nir_imm_float(&b, 1.0f), 1);
        nir_variable *round = nir_local_variable_create(b.impl, glsl_int_type(), "round");
        nir_variable *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
        nir_store_var(&b, round, zero, 1);
        nir_store_var(&b, sum, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        {
            nir_def *i = nir_load_var(&b, round);
            nir_def *counter = loop == BUDGET_DOUBLING ? nir_load_var(&b, x) : nir_i2f32(&b, i);
            nir_break_if(&b, nir_fge(&b, counter, limit));
            nir_store_var(&b, x, nir_fmul_imm(&b, nir_load_var(&b, x), 2.0f), 1);
            nir_def *t = nir_fadd_imm(&b, nir_load_var(&b, sum), 0.0625f);
            for (unsigned k = 0; k < body; k++)
                t = nir_fadd(&b, nir_fmul(&b, t, in), in);
            nir_store_var(&b, sum, t, 1);
            nir_store_var(&b, round, nir_iadd_imm(&b, i, 1), 1);
        }
        nir_pop_loop(&b, NULL);
        total = nir_load_var(&b, sum);
    }
    for (unsigned k = 0; k < rounds; k++)
        total = nir_fadd(&b, nir_fmul(&b, total, in), in);
    nir_store_output(&b, nir_vec4(&b, total, total, total, nir_imm_float(&b, 1.0f)), zero,
                     .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal && !poulsback_fragment_unrolled(f));
    *out = b.shader;
    return f;
}
/* A straight-line fragment program's code is charged per pixel of the draw mask; past
 * SGX535_LOOP_BAND a full-target draw goes in bands of whole tiles, each its own operation within
 * the band, which together cover the target once (as one uncharged operation it would run past
 * 2 s at 1280 x 800 from about 933 instructions). A scissored draw's loop cap counts the
 * scissor's pixels, not the target's, at least SGX535_LOOP_N_OCC, and keeps the narrowest band
 * within SGX535_LOOP_LEAST. A loop's draw past its cap is reported
 * (docs/internals/compiler/index.md#truncation-reports): a known bound by the context, an unknown
 * one through the witness dword. */
static uint32_t cap_word(uint64_t cap)
{
    const float f = (float)cap;
    uint32_t word;
    memcpy(&word, &f, sizeof(word));
    return word;
}
/* The bands of the last draw cover the rows [Y0, Y1) once, in order, and each one's loops, PIXEL a
 * pixel, fit LIMIT. */
static void loop_bands_cover(int32_t y0, int32_t y1, uint64_t pixel, uint64_t limit)
{
    CHECK(got.draws && got.mask_y0[0] == y0 && got.mask_y1[got.draws - 1] == y1);
    for (uint32_t k = 0; k < got.draws; k++) {
        const uint64_t rows = (uint64_t)(got.mask_y1[k] - got.mask_y0[k]);
        CHECK(!k || got.mask_y0[k] == got.mask_y1[k - 1]);
        CHECK(rows * (uint64_t)(got.mask_x1[k] - got.mask_x0[k]) * pixel <= limit);
    }
}
static void fragment_budget(struct poulsback_context *c)
{
    struct poulsback_fragment *saved = states[FS].u.fs.backend;
    const struct pipe_viewport_state full = {.scale = {640, 400, 0.5f},
                                             .translate = {640, 400, 0.5f}};
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 3, 0};
    nir_shader *nir;
    struct poulsback_fragment *heavy = budget_program(400, BUDGET_STRAIGHT, 0, &nir);
    states[FS].u.fs.backend = heavy;
    c->fb.width = 1280, c->fb.height = 800;
    c->viewport = full;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    const uint32_t s = got.instructions[0];
    CHECK(s >= 400u && (uint64_t)s * 1280u * 800u > SGX535_LOOP_BAND);
    const uint32_t rows = (uint32_t)(SGX535_LOOP_BAND / ((uint64_t)s * 1280u) / 16u * 16u);
    CHECK(got.draws == (800u + rows - 1u) / rows && got.mask_y0[0] == 0 &&
          got.mask_y1[got.draws - 1] == 800);
    uint64_t charged = 0;
    for (uint32_t k = 0; k < got.draws; k++) {
        CHECK(got.instructions[k] == s && (!k || got.mask_y0[k] == got.mask_y1[k - 1]) &&
              (k + 1 == got.draws || got.mask_y1[k] == (int32_t)((k + 1) * rows)));
        charged += (uint64_t)(got.mask_y1[k] - got.mask_y0[k]) * 1280u * s;
    }
    /* each band past SGX535_LOOP_SUMMED joins the sum (no split in this one-job fixture) */
    CHECK(c->loop_job == charged);
    poulsback_fragment_destroy(heavy);
    ralloc_free(nir);

    struct poulsback_fragment *looped = budget_program(0, BUDGET_VARYING, 0, &nir);
    states[FS].u.fs.backend = looped;
    reset(c);
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    const uint32_t k = poulsback_fragment_loop_instructions(looped); /* its bound variant's */
    CHECK(k);
    states[RASTER].u.raster.scissor = 1;
    c->scissor = (struct pipe_scissor_state){.minx = 100, .miny = 200, .maxx = 164, .maxy = 264};
    const uint32_t scissored = sgx535_loop_cap(64u * 64u, k);
    want_word = cap_word(scissored);
    CHECK(scissored != sgx535_loop_cap(1280u * 800u, k));
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    /* what its cap lets it take is one job of a loop of unknown rounds: no bands */
    loop_bands_cover(200, 264, (scissored + 1u) * sgx535_loop_pixel_price(k, 0), SGX535_LOOP_LEAST);
    CHECK(got.draws == 1u && got.want[0]);
    want_word = 0;
    states[RASTER].u.raster.scissor = 0;
    poulsback_fragment_destroy(looped);
    ralloc_free(nir);

    /* beside 300 instructions outside the loop the whole target goes in bands anyway, and an
     * unknown bound has its budget in each: more rounds than one budget gives the whole target */
    looped = budget_program(300, BUDGET_VARYING, 0, &nir);
    states[FS].u.fs.backend = looped;
    reset(c);
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    const uint32_t beside_k = poulsback_fragment_loop_instructions(looped);
    const uint32_t beside =
        sgx535_loop_pixel_cap(1280u * 800u, 2560u, got.instructions[0] - beside_k, beside_k);
    CHECK(beside >= 3u * sgx535_loop_cap(1280u * 800u, beside_k));
    want_word = cap_word(beside);
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    loop_bands_cover(0, 800, (beside + 1u) * sgx535_loop_pixel_price(beside_k, 0),
                     SGX535_LOOP_LEAST);
    for (uint32_t i = 0; i < got.draws; i++)
        CHECK(got.want[i]);
    want_word = 0;
    poulsback_fragment_destroy(looped);
    ralloc_free(nir);

    /* A 2 x 2 scissor cannot be split. The cap of its 1400-instruction loop body is what
     * SGX535_LOOP_LEAST holds of SGX535_LOOP_PRICE_OCC = 32 instances, not of its 4 pixels: so few
     * instances run each round slower than a full USE
     * (docs/internals/compiler/index.md#loop-budget). The count is asserted, not a model of the
     * job's time. */
    looped = budget_program(0, BUDGET_VARYING, 1400, &nir);
    states[FS].u.fs.backend = looped;
    reset(c);
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    const uint32_t body_k = poulsback_fragment_loop_instructions(looped);
    const uint64_t held =
        SGX535_LOOP_LEAST / (SGX535_LOOP_PRICE_OCC * sgx535_loop_pixel_price(body_k, 0)) - 1u;
    CHECK(body_k >= 1400u && held < sgx535_loop_cap(16u, body_k));
    want_word = cap_word(held);
    states[RASTER].u.raster.scissor = 1;
    c->scissor = (struct pipe_scissor_state){.minx = 100, .miny = 200, .maxx = 102, .maxy = 202};
    reset(c);
    witness_draws = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 1 && got.want[0]);
    /* its varying bound is unknown, but its flow per-pixel: no witness dword, nothing reported */
    CHECK(!witness_draws && !truncated_reports);
    want_word = 0;
    /* an empty scissor has no pixel whose loops could cost anything, beside many vertices too */
    const struct pipe_draw_start_count_bias many = {0, 3000, 0};
    c->scissor.maxx = c->scissor.minx;
    plain_instructions = 100u;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &many, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 1 && c->loop_job == 3000u * 100u);
    plain_instructions = 0;
    states[RASTER].u.raster.scissor = 0;
    poulsback_fragment_destroy(looped);
    ralloc_free(nir);

    /* an unknown bound in uniform flow (a counter doubled up to a uniform): each draw takes the
     * witness dword, and nothing is reported before it runs */
    static float limit[4];
    c->constant[1].data = (uint8_t *)limit, c->constant[1].bytes = sizeof(limit);
    limit[0] = 1000.0f;
    looped = budget_program(0, BUDGET_DOUBLING, 0, &nir);
    states[FS].u.fs.backend = looped;
    reset(c);
    witness_draws = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(witness_draws == got.draws && !truncated_reports);
    /* Such a draw is charged its whole cap, though it may run two rounds: one job each, and none
     * waits for the one before it. */
    reset(c);
    c->loop_job = 0;
    uint32_t begun = c->capacity[CAPACITY_LOOP], idle = idle_waits;
    for (unsigned k = 0; k < 16; k++)
        CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 16 && c->capacity[CAPACITY_LOOP] - begun == 15 && idle_waits == idle);
    /* small ones share a job, as many as SGX535_LOOP_JOB holds of their time, half their price */
    const uint32_t looped_k = poulsback_fragment_loop_instructions(looped);
    const uint32_t shared =
        (uint32_t)(SGX535_LOOP_JOB / ((SGX535_LOOP_ROUNDS_MAX + 1u) * 64u *
                                      sgx535_loop_pixel_price(looped_k, 0) / 2u));
    CHECK(shared > 2u && sgx535_loop_cap(64u, looped_k) == SGX535_LOOP_ROUNDS_MAX);
    states[RASTER].u.raster.scissor = 1;
    c->scissor = (struct pipe_scissor_state){.minx = 96, .miny = 200, .maxx = 104, .maxy = 208};
    reset(c);
    c->loop_job = 0;
    begun = c->capacity[CAPACITY_LOOP];
    for (unsigned k = 0; k <= shared; k++) {
        CHECK(c->capacity[CAPACITY_LOOP] == begun);
        CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    }
    CHECK(c->capacity[CAPACITY_LOOP] == begun + 1u && idle_waits == idle);
    states[RASTER].u.raster.scissor = 0;
    c->loop_job = 0;
    poulsback_fragment_destroy(looped);
    ralloc_free(nir);

    /* a known bound: a loop that never runs is one operation; a bound past the cap of an unknown
     * one that SGX535_LOOP_JOBS jobs hold runs whole, in bands; 1000 rounds pass those jobs, and
     * each call is reported truncated once, whatever its bands, under the program's name (the
     * counter's stderr line comes once, test_metrics). No draw takes a witness dword. */
    struct poulsback_fragment *bounded = budget_program(0, BUDGET_UNIFORM, 0, &nir);
    states[FS].u.fs.backend = bounded;
    limit[0] = 0.0f;
    reset(c);
    witness_draws = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    const uint32_t bounded_k = poulsback_fragment_loop_instructions(bounded);
    const uint64_t pass = sgx535_loop_pixel_price(bounded_k, 0);
    CHECK(bounded_k && got.draws == 1 && !truncated_reports);
    CHECK(c->loop_job >= pass * 1280u * 800u);
    const uint32_t whole =
        (uint32_t)((uint64_t)SGX535_LOOP_JOBS * SGX535_LOOP_JOB / (pass * 1280u * 800u));
    CHECK(whole > sgx535_loop_cap(1280u * 800u, bounded_k) && whole < 1000u);
    limit[0] = (float)(whole - 1u);
    want_word = cap_word(whole);
    reset(c);
    c->loop_job = 0;
    const uint32_t started = c->capacity[CAPACITY_LOOP], waited = idle_waits;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    loop_bands_cover(0, 800, whole * pass, SGX535_LOOP_PART);
    CHECK(got.draws >= SGX535_LOOP_JOBS && got.want[0] && !truncated_reports);
    /* each job but the first is submitted when the one before it has ended */
    CHECK(c->capacity[CAPACITY_LOOP] - started >= SGX535_LOOP_JOBS &&
          idle_waits - waited == c->capacity[CAPACITY_LOOP] - started);
    want_word = 0;
    limit[0] = 1000.0f;
    for (unsigned draws = 1; draws <= 2; draws++) {
        reset(c);
        CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
        CHECK(truncated_reports == draws &&
              !strncmp(truncated_name, "fragment program budget (source ", 32));
    }
    CHECK(!witness_draws);
    truncated_reports = 0;

    /* loops in the vertex program, too: each band runs them again, and all of it together stays
     * near what one program may take */
    limit[0] = (float)(whole - 1u);
    vertex_loop_k = 10u, vertex_rounds = 100000u;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &many, 1, false) == 1 && !c->refusal && !c->error);
    uint64_t vertex_passes = 0;
    for (uint32_t i = 0; i < got.draws; i++)
        vertex_passes += (uint64_t)MAX2(got.count[i], SGX535_LOOP_N_OCC) * (vertex_cap + 1u);
    CHECK(got.draws > 1 && got.draws < ARRAY_SIZE(got.count) && truncated_reports);
    CHECK(vertex_passes * sgx535_loop_vertex_price(10u) <=
          (uint64_t)SGX535_LOOP_JOBS * SGX535_LOOP_JOB);

    /* beside short ones the fragment loops run whole */
    truncated_reports = 0;
    vertex_rounds = 1u;
    want_word = cap_word(whole);
    reset(c);
    CHECK(gpu_draw(c, &info, NULL, &many, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws >= SGX535_LOOP_JOBS && got.want[0] && !truncated_reports);
    /* in bands of whole jobs, as each one runs the vertex loops again */
    CHECK((uint64_t)(got.mask_y1[0] - got.mask_y0[0]) * 1280u * whole * pass > SGX535_LOOP_PART);

    /* and beside 1.2 jobs of them they get the rounds that the bands leave */
    vertex_rounds = 2999u;
    const uint64_t vertex_jobs = 3000u * sgx535_loop_vertex_price(10u) * many.count;
    const uint32_t left = (uint32_t)(sgx535_loop_room(vertex_jobs) / (pass * 1280u * 800u));
    CHECK(left > sgx535_loop_cap(1280u * 800u, bounded_k) && left < whole / 2u);
    want_word = cap_word(left - 1u);
    reset(c);
    CHECK(gpu_draw(c, &info, NULL, &many, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws > 1 && got.want[0] && truncated_reports);
    want_word = 0;

    /* three vertices whose loops alone pass a job, which no band makes less: the bands stay */
    vertex_loop_k = 100u, vertex_rounds = 50000u;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK((vertex_cap + 1ull) * sgx535_loop_vertex_price(100u) * SGX535_LOOP_N_OCC >
          SGX535_LOOP_JOB);
    CHECK(got.draws > 1);
    truncated_reports = 0;

    /* A short vertex loop of unknown rounds beside much fragment code outside loops: that code
     * counts once, so no job's sum passes SGX535_LOOP_JOB, whatever the loops may hold. */
    nir_shader *heavy_nir;
    heavy = budget_program(80, BUDGET_STRAIGHT, 0, &heavy_nir);
    states[FS].u.fs.backend = heavy;
    vertex_loop_k = 1u, vertex_rounds = 0;
    reset(c);
    c->loop_job = 0;
    const uint32_t mixed = c->capacity[CAPACITY_LOOP];
    uint64_t sum = 0;
    for (unsigned draws = 0; draws < 12; draws++) {
        const uint32_t split = c->capacity[CAPACITY_LOOP];
        const uint64_t held = c->loop_job;
        CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
        sum = c->loop_job - held;
        if (c->capacity[CAPACITY_LOOP] != split) /* the fixture's split keeps the sum */
            c->loop_job = sum;
        CHECK(c->loop_job <= SGX535_LOOP_JOB);
    }
    CHECK(sum >= SGX535_LOOP_SUMMED && c->capacity[CAPACITY_LOOP] > mixed);
    poulsback_fragment_destroy(heavy);
    ralloc_free(heavy_nir);
    states[FS].u.fs.backend = bounded;
    vertex_loop_k = 0;

    /* a long draw of known rounds behind one of unknown rounds: a job of its own, once the other
     * has ended */
    looped = budget_program(0, BUDGET_DOUBLING, 0, &heavy_nir);
    states[FS].u.fs.backend = looped;
    limit[0] = 1000.0f;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 1);
    states[FS].u.fs.backend = bounded;
    limit[0] = (float)(SGX535_LOOP_PART / 2u / (pass * 1280u * 800u));
    begun = c->capacity[CAPACITY_LOOP], idle = idle_waits;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 2 && c->capacity[CAPACITY_LOOP] == begun + 1u && idle_waits == idle + 1u);
    poulsback_fragment_destroy(looped);
    ralloc_free(heavy_nir);

    /* With known loops in both programs a part is a whole job, and a draw long from a quarter of
     * that on: one just below it waits for none, one above does. */
    vertex_loop_k = 10u, vertex_rounds = 1u;
    for (unsigned above = 0; above < 2; above++) {
        limit[0] = (float)(SGX535_LOOP_JOB / 4u / (pass * 1280u * 800u) + above * 2u - 1u);
        reset(c);
        c->loop_job = SGX535_LOOP_JOB;
        idle = idle_waits;
        CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
        CHECK(got.draws == 1 && idle_waits == idle + above);
    }

    /* Vertex and fragment loops that each fit a job and pass it together: bands, each of which has
     * the part of a job that the vertex loops leave, as they run in it again. */
    vertex_loop_k = 100u;
    vertex_rounds = (uint32_t)(SGX535_LOOP_JOB / 20u * 11u /
                               (sgx535_loop_vertex_price(100u) * SGX535_LOOP_N_OCC));
    limit[0] = (float)(SGX535_LOOP_JOB / 20u * 11u / (pass * 1280u * 800u));
    const uint64_t vertex_part =
        (vertex_rounds + 1ull) * sgx535_loop_vertex_price(100u) * SGX535_LOOP_N_OCC;
    const uint64_t pixel_rounds = (uint64_t)limit[0] + 1u;
    CHECK(vertex_part < SGX535_LOOP_JOB && pixel_rounds * pass * 1280u * 800u < SGX535_LOOP_JOB &&
          vertex_part + pixel_rounds * pass * 1280u * 800u > SGX535_LOOP_JOB);
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws > 1 && poulsback_fragment_loops(bounded)->passes == pixel_rounds &&
          !truncated_reports);
    loop_bands_cover(0, 800, pixel_rounds * pass, SGX535_LOOP_JOB - vertex_part);

    /* Three vertices and two rows, which nothing makes smaller: endless loops of both programs
     * together end at SGX535_LOOP_LEAST. */
    vertex_rounds = 8000000u, limit[0] = 8000000.0f;
    states[RASTER].u.raster.scissor = 1;
    c->scissor = (struct pipe_scissor_state){.minx = 0, .miny = 200, .maxx = 1280, .maxy = 202};
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 1 && truncated_reports == 2);
    CHECK(c->loop_job <= SGX535_LOOP_LEAST && c->loop_job > SGX535_LOOP_LEAST / 10u * 9u);
    truncated_reports = 0;
    vertex_loop_k = vertex_rounds = 0;

    /* six lit 64 x 64 draws of 8 rounds share one job, each charged its own rounds */
    states[RASTER].u.raster.scissor = 1;
    c->scissor = (struct pipe_scissor_state){.minx = 100, .miny = 200, .maxx = 164, .maxy = 264};
    limit[0] = 8.0f;
    reset(c);
    c->loop_job = 0;
    const uint32_t jobs = c->capacity[CAPACITY_LOOP];
    for (unsigned draws = 0; draws < 6; draws++)
        CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 6 && c->capacity[CAPACITY_LOOP] == jobs &&
          c->loop_job == 6u * 9u * pass * 64u * 64u);
    /* more of them fill a part, and the next job waits for none: no draw of them is long */
    const uint32_t before = idle_waits;
    const uint32_t fill = (uint32_t)(SGX535_LOOP_PART / (9u * pass * 64u * 64u));
    for (unsigned draws = 6; draws <= fill; draws++)
        CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(fill > 6u && c->capacity[CAPACITY_LOOP] == jobs + 1u && idle_waits == before);
    states[RASTER].u.raster.scissor = 0;
    c->constant[1].data = NULL, c->constant[1].bytes = 0;
    poulsback_fragment_destroy(bounded);
    ralloc_free(nir);
    c->fb.width = c->fb.height = 64;
    c->viewport =
        (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
    states[FS].u.fs.backend = saved;
    reset(c);
    c->loop_job = 0;
}
/* A program whose if on a varying stands round a loop of as many rounds as the uniform at dword 0
 * says. BOTH: it reads VAR0 beside the loop's VAR1. */
static struct poulsback_fragment *guarded_program(bool both, nir_shader **out)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "guarded");
    nir_def *zero = nir_imm_int(&b, 0), *in[2];
    for (unsigned k = 0; k < 2; k++)
        in[k] = k || both
                    ? nir_load_interpolated_input(
                          &b, 4, 32,
                          nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH),
                          zero, .dest_type = nir_type_float32,
                          .io_semantics = {.location = VARYING_SLOT_VAR0 + k, .num_slots = 1})
                    : nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f);
    nir_def *limit =
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 4, .dest_type = nir_type_float32);
    nir_variable *sum = nir_local_variable_create(b.impl, glsl_vec4_type(), "sum");
    nir_variable *round = nir_local_variable_create(b.impl, glsl_float_type(), "round");
    nir_store_var(&b, sum, in[0], 15);
    nir_store_var(&b, round, nir_imm_float(&b, 0.0f), 1);
    nir_push_if(&b, nir_flt_imm(&b, nir_channel(&b, in[1], 0), 0.5f));
    nir_push_loop(&b);
    nir_break_if(&b, nir_fge(&b, nir_load_var(&b, round), limit));
    nir_store_var(&b, sum, nir_fadd(&b, nir_fmul(&b, nir_load_var(&b, sum), in[1]), in[1]), 15);
    nir_store_var(&b, round, nir_fadd_imm(&b, nir_load_var(&b, round), 1.0), 1);
    nir_pop_loop(&b, NULL);
    nir_pop_if(&b, NULL);
    nir_store_output(&b, nir_load_var(&b, sum), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal && poulsback_fragment_guarded(f));
    *out = b.shader;
    return f;
}
/* A draw over the whole target that goes in bands takes one form of such a program: the vertex
 * program is linked for the coordinates of the form that every band draws. A stencil write needs
 * the form without the if, as the bands cut the draw mask; it is made at the first of them, and is
 * there already when a variant of the uniforms' values with fewer coordinates is current. */
static void guarded_bands(struct poulsback_context *c)
{
    static const float rounds[4] = {11.0f};
    const struct state fs_was = states[FS], depth_was = states[DEPTH];
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 3, 0};
    nir_shader *nir, *value_nir;
    struct poulsback_fragment *f = guarded_program(true, &nir),
                              *value = guarded_program(false, &value_nir);
    struct state *fs = &states[FS];
    fs->u.fs.backend = f, fs->u.fs.nir = nir, fs->u.fs.guarded = true;
    fs->u.fs.unguarded = NULL, fs->u.fs.unguarded_tried = false;
    c->constant[1].data = (uint8_t *)rounds, c->constant[1].bytes = sizeof(rounds);
    c->fb.width = 1280, c->fb.height = 800;
    c->viewport =
        (struct pipe_viewport_state){.scale = {640, 400, 0.5f}, .translate = {640, 400, 0.5f}};
    enum { NO_WRITE, FIRST, VARIANT, CASES };
    for (unsigned k = 0; k < CASES; k++) {
        const bool write = k != NO_WRITE;
        states[DEPTH].u.depth.stencil[0] =
            (struct pipe_stencil_state){.enabled = write,
                                        .func = PIPE_FUNC_ALWAYS,
                                        .fail_op = PIPE_STENCIL_OP_REPLACE,
                                        .zfail_op = PIPE_STENCIL_OP_REPLACE,
                                        .zpass_op = PIPE_STENCIL_OP_REPLACE,
                                        .valuemask = 0xff,
                                        .writemask = 0xff};
        states[DEPTH].u.depth.stencil[1].enabled = 0;
        c->state_serial++;
        fs->u.fs.fold_current = k == VARIANT ? value : NULL;
        CHECK(!fs->u.fs.unguarded == (k != VARIANT));
        reset(c);
        c->loop_job = 0;
        CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
        const struct poulsback_fragment *form = write ? fs->u.fs.unguarded : f;
        CHECK(form && got.draws > 1);
        struct sgx535_vertex_tc tc[SGX535_VERTEX_LINK_TCS];
        CHECK(poulsback_fragment_tcs(form, tc) == linked_tcs);
        for (uint32_t t = 0; t < linked_tcs; t++)
            CHECK(tc[t].location == linked_tc[t].location &&
                  tc[t].components == linked_tc[t].components);
        for (uint32_t i = 0; i < got.draws; i++)
            CHECK(got.form[i] == form && (got.pass[i] == 4u) == write);
        const struct sgx535_loop_draw *loops = poulsback_fragment_loops(form);
        CHECK(loops && loops->passes == 12u && !loops->cut);
        loop_bands_cover(0, 800, loops->passes * loops->price, SGX535_LOOP_PART);
    }
    poulsback_fragment_destroy(fs->u.fs.unguarded);
    poulsback_fragment_destroy(value);
    poulsback_fragment_destroy(f);
    ralloc_free(value_nir);
    ralloc_free(nir);
    states[FS] = fs_was, states[DEPTH] = depth_was;
    c->state_serial++;
    c->constant[1].data = NULL, c->constant[1].bytes = 0;
    c->fb.width = c->fb.height = 64;
    c->viewport =
        (struct pipe_viewport_state){.scale = {32, 32, 0.5f}, .translate = {32, 32, 0.5f}};
    reset(c);
    c->loop_job = 0;
}
/* A call's vertex code outside the loops past SGX535_LOOP_VERTEX (1000 instructions times
 * 70,002 or 60,000 vertices) goes in smaller slices, each below it; so do loops past a
 * part. */
static void vertex_budget(struct poulsback_context *c)
{
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 70002, 0};
    plain_instructions = 1000u;
    reset(c);
    frame_draws = 0;
    c->loop_job = 0;
    const uint32_t split_count = c->capacity[CAPACITY_SPLIT];
    CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
    uint32_t total = 0;
    for (uint32_t k = 0; k < got.draws; k++) {
        CHECK((uint64_t)got.count[k] * 1000u <= SGX535_LOOP_VERTEX);
        total += got.count[k];
    }
    CHECK(got.draws == 3 && got.count[0] == 32766u && total == 70002u &&
          c->capacity[CAPACITY_SPLIT] > split_count);
    /* 60,000 vertices (16-bit indices fit) times 1000: two slices of 30,000, split directly with
     * no reclaim (one operation before, its 60,000,000 charged as one draw) */
    const struct pipe_draw_start_count_bias sixty = {0, 60000, 0};
    reset(c);
    c->loop_job = 0;
    const uint32_t reclaimed = c->capacity[CAPACITY_RECLAIM];
    CHECK(gpu_draw(c, &info, NULL, &sixty, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 2 && got.count[0] == 30000u && got.count[1] == 30000u &&
          c->capacity[CAPACITY_RECLAIM] == reclaimed);
    /* 600 vertices of a 40-instruction program, 10 of them a loop of 20 rounds: one operation, no
     * split */
    const struct pipe_draw_start_count_bias small = {0, 600, 0};
    plain_instructions = 40u;
    vertex_loop_k = 10u, vertex_rounds = 20u;
    reset(c);
    c->loop_job = 0;
    const uint32_t splits = c->capacity[CAPACITY_SPLIT], reclaims = c->capacity[CAPACITY_RECLAIM];
    CHECK(gpu_draw(c, &info, NULL, &small, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 1 && got.count[0] == 600u && c->capacity[CAPACITY_SPLIT] == splits &&
          c->capacity[CAPACITY_RECLAIM] == reclaims);
    /* charged its 21 passes and its 30 other instructions per vertex */
    CHECK(c->loop_job == 600u * 30u + 21u * sgx535_loop_vertex_price(10u) * 600u);
    /* 60,000 vertices of 400 rounds pass a part, not the jobs of a draw: slices, all of them
     * drawn, none cut */
    vertex_rounds = 400u;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &sixty, 1, false) == 1 && !c->refusal && !c->error);
    total = 0;
    for (uint32_t k = 0; k < got.draws; k++) {
        CHECK(401u * sgx535_loop_vertex_price(10u) * got.count[k] <= SGX535_LOOP_PART);
        total += got.count[k];
    }
    CHECK(got.draws > 1 && total == 60000u && !truncated_reports);
    /* unknown rounds: slices whose caps hold SGX535_LOOP_JOB, a job each, and none waits */
    vertex_rounds = 0;
    reset(c);
    c->loop_job = 0;
    const uint32_t idle = idle_waits, alone = c->capacity[CAPACITY_LOOP];
    CHECK(gpu_draw(c, &info, NULL, &sixty, 1, false) == 1 && !c->refusal && !c->error);
    total = 0;
    uint64_t most = 0;
    for (uint32_t k = 0; k < got.draws; k++) {
        const uint64_t charge = (vertex_cap + 1ull) * sgx535_loop_vertex_price(10u) * got.count[k];
        CHECK(charge <= SGX535_LOOP_JOB);
        most = MAX2(most, charge);
        total += got.count[k];
    }
    CHECK(total == 60000u && most > SGX535_LOOP_JOB / 2u && idle_waits == idle);
    CHECK(c->capacity[CAPACITY_LOOP] - alone == got.draws - 1u);
    /* a loop of 101 rounds in the vertex program of a grid whose 4225 vertices 24576 indices share:
     * whole, though each index counts as a vertex */
    const struct pipe_draw_start_count_bias grid = {0, 24576, 0};
    vertex_loop_k = 45u, vertex_rounds = 101u;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &grid, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(!truncated_reports && vertex_cap >= 102u);
    /* and an unknown bound has at least as many */
    vertex_rounds = 0;
    CHECK(gpu_draw(c, &info, NULL, &grid, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(!truncated_reports && vertex_cap >= 102u);
    /* 15 vertices of 16385 long rounds are one operation, and whole: slices would cost no less */
    const struct pipe_draw_start_count_bias few = {0, 15, 0};
    vertex_loop_k = 212u, vertex_rounds = 16385u;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &few, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws == 1 && c->loop_job > SGX535_LOOP_JOB / 2u && !truncated_reports);
    CHECK(vertex_cap >= 16386u);
    vertex_loop_k = 10u;
    /* 4000 rounds pass them: cut, reported once */
    vertex_rounds = 4000u;
    reset(c);
    c->loop_job = 0;
    CHECK(gpu_draw(c, &info, NULL, &sixty, 1, false) == 1 && !c->refusal && !c->error);
    CHECK(got.draws > 1 && truncated_reports == 1 && !strcmp(truncated_name, "vertex"));
    truncated_reports = 0;
    vertex_loop_k = vertex_rounds = 0;
    plain_instructions = 0;
    reset(c);
    c->loop_job = 0;
}

/* A frame with a depth and stencil attachment whose F32Z split scratch the engine cannot make
 * (about 1620 x 1620 and over with stencil) still splits at the job budget, through the
 * attachment's own store (one D24 rounding per split), so no job's shading passes SGX535_LOOP_JOB.
 * The draws are blended full-target quads of a summed program (each charged); the reference counts
 * the pixel centres each triangle covers inside its draw mask (top-left rule), times the program's
 * instructions, per job. The fixture has no scene depth target, so depth_split_ready() is false, as
 * on a device for such a target. Without the attachment the same draws split as well, through the
 * exact route. */
#define JOB_QUADS 64u
static float job_xy[6u * JOB_QUADS][2];
/* additive: the programs' alpha is 1.0, with which SRC_ALPHA, ONE_MINUS_SRC_ALPHA is an opaque draw */
static void blend_add(struct poulsback_context *c, bool on)
{
    struct pipe_blend_state *b = &c->bound[BLEND]->u.blend;
    b->rt[0].blend_enable = on;
    b->rt[0].rgb_func = b->rt[0].alpha_func = PIPE_BLEND_ADD;
    b->rt[0].rgb_src_factor = b->rt[0].alpha_src_factor =
        on ? PIPE_BLENDFACTOR_SRC_ALPHA : PIPE_BLENDFACTOR_ONE;
    b->rt[0].rgb_dst_factor = b->rt[0].alpha_dst_factor =
        on ? PIPE_BLENDFACTOR_ONE : PIPE_BLENDFACTOR_ZERO;
    c->state_serial++; /* the packed fragment state is cached per serial */
}
/* top-left rule: an edge from A to B (window y down, counter-clockwise inside) owns its pixel
 * centres when it is a top or a left edge */
static bool job_top_left(const float a[2], const float b[2])
{
    return (a[1] == b[1] && b[0] < a[0]) || b[1] < a[1];
}
static double job_edge(const float a[2], const float b[2], double x, double y)
{
    return ((double)b[0] - a[0]) * (y - a[1]) - ((double)b[1] - a[1]) * (x - a[0]);
}
/* the pixel centres of the window-space triangle T inside the box [x0, x1) x [y0, y1) */
static uint64_t job_covered(const float t[3][2], int x0, int y0, int x1, int y1)
{
    float v[3][2];
    memcpy(v, t, sizeof(v));
    if (job_edge(v[0], v[1], v[2][0], v[2][1]) < 0) /* make it counter-clockwise */
        for (unsigned a = 0; a < 2; a++) {
            const float swap = v[1][a];
            v[1][a] = v[2][a], v[2][a] = swap;
        }
    const float lo_x = MIN3(v[0][0], v[1][0], v[2][0]), hi_x = MAX3(v[0][0], v[1][0], v[2][0]);
    const float lo_y = MIN3(v[0][1], v[1][1], v[2][1]), hi_y = MAX3(v[0][1], v[1][1], v[2][1]);
    x0 = MAX2(x0, (int)floorf(lo_x)), x1 = MIN2(x1, (int)ceilf(hi_x) + 1);
    y0 = MAX2(y0, (int)floorf(lo_y)), y1 = MIN2(y1, (int)ceilf(hi_y) + 1);
    uint64_t n = 0;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            bool in = true;
            for (unsigned e = 0; e < 3 && in; e++) {
                const float *a = v[e], *b = v[(e + 1) % 3];
                const double w = job_edge(a, b, x + 0.5, y + 0.5);
                in = w > 0 || (w == 0 && job_top_left(a, b));
            }
            n += in;
        }
    return n;
}
/* the shading events of GPU draw I: the pixel centres its triangles (its index values into
 * JOB_XY, window space by the viewport) cover inside its mask */
static uint64_t job_events(const struct poulsback_context *c, uint32_t i)
{
    uint32_t base = 0;
    for (uint32_t k = 0; k < i; k++)
        base += got.count[k];
    uint64_t n = 0;
    for (uint32_t t = 0; t + 3u <= got.count[i]; t += 3u) {
        float w[3][2];
        for (unsigned v = 0; v < 3; v++) {
            const uint32_t row = got.value[base + t + v];
            CHECK(row < ARRAY_SIZE(job_xy));
            for (unsigned a = 0; a < 2; a++)
                w[v][a] = job_xy[row][a] * c->viewport.scale[a] + c->viewport.translate[a];
        }
        n += job_covered(w, got.mask_x0[i], got.mask_y0[i], got.mask_x1[i], got.mask_y1[i]);
    }
    return n;
}
/* the worst job's work: each GPU draw's shading events times PER_EVENT (0: its instructions) */
static uint64_t job_worst(const struct poulsback_context *c, uint64_t per_event)
{
    uint64_t work = 0, worst = 0;
    for (uint32_t i = 0; i < got.draws; i++) {
        if (i && got.job[i] != got.job[i - 1])
            work = 0;
        work += job_events(c, i) * (per_event ? per_event : got.instructions[i]);
        worst = MAX2(worst, work);
    }
    return worst;
}
static void job_split_rounded(struct poulsback_context *c)
{
    struct poulsback_fragment *saved = states[FS].u.fs.backend;
    const struct state elements_was = states[ELEMENTS];
    const struct pipe_vertex_buffer vb_was = c->vb[0];
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    const struct pipe_draw_start_count_bias quad = {0, 6, 0};
    const uint64_t pixels = 1280u * 800u;
    nir_shader *nir;
    budget_ctx = c;
    static const float full[6][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};
    for (uint32_t v = 0; v < ARRAY_SIZE(job_xy); v++)
        job_xy[v][0] = full[v % 6u][0], job_xy[v][1] = full[v % 6u][1];
    states[ELEMENTS].u.ve.components[0] = 2;
    states[ELEMENTS].u.ve.element[0] = (struct pipe_vertex_element){
        .src_format = PIPE_FORMAT_R32G32_FLOAT, .src_stride = 8, .vertex_buffer_index = 0};
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = job_xy};
    position_input = 0;
    c->fb.width = 1280, c->fb.height = 800;
    c->viewport =
        (struct pipe_viewport_state){.scale = {640, 400, 0.5f}, .translate = {640, 400, 0.5f}};
    blend_add(c, true);
    /* a straight program whose one full-target layer passes SGX535_LOOP_SUMMED (charged) but not
     * SGX535_LOOP_BAND (one operation) */
    struct poulsback_fragment *heavy = budget_program(57, BUDGET_STRAIGHT, 0, &nir);
    states[FS].u.fs.backend = heavy;
    reset(c);
    CHECK(gpu_draw(c, &info, NULL, &quad, 1, false) == 1 && !c->refusal && !c->error);
    const uint32_t h = got.instructions[0];
    CHECK(got.pass[0] == 1u && job_events(c, 0) == pixels); /* translucent; the reference */
    CHECK((uint64_t)h * pixels >= SGX535_LOOP_SUMMED && (uint64_t)h * pixels <= SGX535_LOOP_BAND);
    /* enough layers for 2 s of shading in one job */
    const uint32_t layers = (uint32_t)(2u * SGX535_LOOP_RATE / ((uint64_t)h * pixels)) + 1u;
    CHECK(layers <= JOB_QUADS && layers <= ARRAY_SIZE(got.job));
    static struct pipe_resource zs = {
        .format = PIPE_FORMAT_Z24_UNORM_S8_UINT, .width0 = 1280, .height0 = 800};
    for (unsigned with_zs = 0; with_zs < 2; with_zs++) {
        c->fb.zsbuf = with_zs ? (struct pipe_surface){.texture = &zs, .format = zs.format}
                              : (struct pipe_surface){0};
        c->state_serial++;
        reset(c);
        c->loop_job = 0;
        const uint32_t first = c->capacity[CAPACITY_LOOP];
        for (uint32_t i = 0; i < layers; i++) {
            const struct pipe_draw_start_count_bias d = {6u * i, 6, 0};
            CHECK(gpu_draw(c, &info, NULL, &d, 1, false) == 1 && !c->refusal && !c->error);
        }
        CHECK(got.draws == layers && c->capacity[CAPACITY_LOOP] > first);
        const uint64_t alone = job_worst(c, 0);
        const uint32_t splits = c->capacity[CAPACITY_LOOP] - first;
        CHECK(alone <= SGX535_LOOP_JOB);
        /* the same lists as open calls: each keeps its charge, and the jobs are the same */
        static struct poulsback_open_draw open;
        struct pipe_draw_start_count_bias d[JOB_QUADS];
        for (uint32_t i = 0; i < layers; i++)
            open.mode[i] = MESA_PRIM_TRIANGLES,
            d[i] = (struct pipe_draw_start_count_bias){6u * i, 6, 0};
        reset(c);
        c->loop_job = 0;
        const uint32_t before = c->capacity[CAPACITY_LOOP];
        CHECK(gpu_draw(c, &info, &open, d, layers, false) == 1 && !c->refusal && !c->error);
        CHECK(got.draws == layers && c->capacity[CAPACITY_LOOP] - before == splits &&
              job_worst(c, 0) == alone);
        /* strips around such a list keep their runs */
        static const uint8_t mixed[] = {MESA_PRIM_TRIANGLE_STRIP, MESA_PRIM_TRIANGLE_STRIP,
                                        MESA_PRIM_TRIANGLE_STRIP, MESA_PRIM_TRIANGLES,
                                        MESA_PRIM_TRIANGLE_STRIP, MESA_PRIM_TRIANGLE_STRIP};
        static const struct pipe_draw_start_count_bias around[] = {{0, 4},  {4, 4},  {8, 4},
                                                                   {12, 6}, {18, 4}, {22, 4}};
        memcpy(open.mode, mixed, sizeof(mixed));
        reset(c);
        c->loop_job = 0;
        CHECK(gpu_draw(c, &info, &open, around, ARRAY_SIZE(around), false) == 1 && !c->refusal &&
              !c->error);
        CHECK(got.draws == 3 && got.count[0] == 18 && got.count[1] == 6 && got.count[2] == 12);
        CHECK(got.value[0] == 0 && got.value[18] == 12 && got.value[24] == 18 &&
              c->loop_job / ((uint64_t)h * pixels) == 3);
        /* the lists of one call are its one run */
        reset(c);
        c->loop_job = 0;
        CHECK(gpu_draw(c, &info, NULL, d, 3, false) == 1 && !c->refusal && !c->error);
        CHECK(got.draws == 1 && got.count[0] == 18 && c->loop_job / ((uint64_t)h * pixels) == 1);
    }
    c->fb.zsbuf = (struct pipe_surface){0};
    c->state_serial++;
    poulsback_fragment_destroy(heavy);
    ralloc_free(nir);
    blend_add(c, false);
    budget_ctx = NULL;
    position_input = -1;
    states[ELEMENTS] = elements_was;
    c->vb[0] = vb_was;
    states[FS].u.fs.backend = saved;
    reset(c);
    c->loop_job = 0;
}

int main(void)
{
    nir_shader *nir;
    struct poulsback_context *c = context(&nir);
    /* GL_POLYGON from arrays: A + B (and the empty one) are a run, C's rows pass 16 bits (a
     * rebase) and go alone, D + E are the next run */
    const struct pipe_draw_info polygons = {.mode = MESA_PRIM_POLYGON};
    const struct pipe_draw_start_count_bias calls[6] = {{0, 4},     {4, 5},  {9, 0},
                                                        {70000, 4}, {20, 4}, {24, 4}};
    reset(c);
    draw_call(c, &polygons, calls, 6);
    CHECK(got.draws == 3 && got.count[0] == 6u + 9u && got.count[1] == 6 && got.count[2] == 12);
    CHECK(frame_draws == 3 && c->run_extra == 2 && !flushes);
    same_as_alone(c, &polygons, calls, 6, 5);
    /* the outputs that are byte attributes follow the bound elements, draw by draw */
    CHECK(!drawn_unorm);
    byte_elements(c, 2u);
    draw_call(c, &polygons, calls, 1);
    CHECK(drawn_unorm == UINT64_C(2) << VARYING_SLOT_VAR0);
    byte_elements(c, 0);
    draw_call(c, &polygons, calls, 1);
    CHECK(!drawn_unorm);

    /* A run the stream cannot take (its 30 index bytes; each sub-draw's 12 or 18 fit): -ENOSPC
     * reclaims once per run, then its sub-draws go alone; -E2BIG reclaims nothing. */
    const uint32_t reclaims = c->capacity[CAPACITY_RECLAIM];
    stream_cap = 24;
    over_error = -ENOSPC;
    reset(c);
    draw_call(c, &polygons, calls, 6);
    CHECK(got.draws == 5 && c->capacity[CAPACITY_RECLAIM] == reclaims + 2u && !c->run_extra);
    same_as_alone(c, &polygons, calls, 6, 5);
    over_error = -E2BIG;
    reset(c);
    draw_call(c, &polygons, calls, 6);
    CHECK(got.draws == 5 && c->capacity[CAPACITY_RECLAIM] == reclaims + 2u);
    same_as_alone(c, &polygons, calls, 6, 5);
    stream_cap = UINT32_MAX;
    gathered_slices(c);

    /* indexed triangles: a run per bias */
    static const uint16_t words[12] = {0, 1, 2, 2, 1, 3, 0, 1, 2, 2, 1, 3};
    const struct pipe_draw_info indexed = {.mode = MESA_PRIM_TRIANGLES,
                                           .index_size = 2,
                                           .has_user_indices = true,
                                           .index.user = words};
    const struct pipe_draw_start_count_bias biased[4] = {
        {0, 3, 0}, {3, 3, 0}, {6, 3, 4}, {9, 3, 4}};
    reset(c);
    draw_call(c, &indexed, biased, 4);
    CHECK(got.draws == 2 && got.count[0] == 6 && got.count[1] == 6 && got.bias[0] == 0 &&
          got.bias[1] == 4);
    same_as_alone(c, &indexed, biased, 4, 4);
    /* a robust context's sub-draws each read their own copy of the indices: no run, the same
     * indices through gpu_operation */
    uint32_t direct_values[12];
    memcpy(direct_values, got.value, sizeof(direct_values));
    c->robust_access = true;
    reset(c);
    draw_call(c, &indexed, biased, 4);
    CHECK(got.draws == 4 && got.bias[0] == 0 && got.bias[3] == 4 &&
          !memcmp(direct_values, got.value, sizeof(direct_values)));
    c->robust_access = false;

    /* POULSBACK_FRAME_WINDOW_DRAWS sub-draws a frame with runs: a run of four that would pass it
     * ends the batch first; later sub-draws count the run's three extra ones */
    const struct pipe_draw_start_count_bias four[4] = {{0, 4}, {4, 4}, {8, 4}, {12, 4}};
    reset(c);
    frame_draws = POULSBACK_FRAME_WINDOW_DRAWS - 2u; /* 1,084 + 4 > 1,086 */
    draw_call(c, &polygons, four, 4);
    CHECK(flushes == 1 && got.draws == 1 && frame_draws == 1 && c->run_extra == 3);
    frame_draws = POULSBACK_FRAME_WINDOW_DRAWS - 4u; /* 1,082 + 3 + 1 fits */
    draw_call(c, &polygons, four, 1);
    CHECK(flushes == 1 && c->run_extra == 3);
    frame_draws = POULSBACK_FRAME_WINDOW_DRAWS - 3u; /* 1,083 + 3 + 1 does not */
    draw_call(c, &polygons, four, 1);
    CHECK(flushes == 2 && frame_draws == 1 && !c->run_extra);
    frame_draws = 1400; /* no runs: the TA window alone bounds the frame */
    draw_call(c, &polygons, four, 1);
    CHECK(flushes == 2 && frame_draws == 1401);

    constant_names(c);
    packed_states();
    open_draws(c);
    open_rebinds(c);
    open_user(c);
    open_indexed(c);
    index_scan();
    index_race();
    open_bounds(c);
    user_copies(c);
    open_refusals(c);
    argument_outcomes(c);
    debug_messages(c);
    context_flags();
    close_points(c);
    open_maps(c);
    open_lists(c);
    box_scan();
    box_draws(c);
    period_draws(c);
    period_pixels();
    twin_draws(c);
    cover_draws(c, nir);
    fold_draws(c);
    fold_refused_draws(c);
    fold_world_draws(c);
    straight_line_split(c);
    unrolled_charge(c);
    fragment_budget(c);
    guarded_bands(c);
    vertex_budget(c);
    job_split_rounded(c);

    poulsback_fragment_destroy(states[FS].u.fs.backend);
    ralloc_free(nir);
    /* the copies of the open calls and of the index lists, as the context's destroy frees them */
    for (unsigned b = 0; b < PB_VERTEX_BUFFERS; b++)
        free(c->open.row[b]);
    free(c->open.index);
    free(c->index_scratch);
    free(c);
    printf("poulsback-draw-runs: %u checks\n", checks);
    return 0;
}
