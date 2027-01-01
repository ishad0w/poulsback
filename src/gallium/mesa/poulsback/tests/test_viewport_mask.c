// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Actual context mask/clear/stencil orchestration on an independent raster
 * model of the emitted mask rectangles, and the context's whole operations
 * against the actual frame writer's TA window (the batch boundary). No GPU, GL
 * or source-family selector. */
#include "poulsback_context_private.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_fragment.h"
#include "poulsback_texture.h"
#include "sgx535_vertex.h"

static unsigned checks, calls, fail_at, fatal_calls, room_calls, reserve_calls;
static int fail_error = -ENOMEM;
static bool prepare_no_fit;
static uint32_t reserved_anonymous; /* the last reservation's anonymous BOs */
static bool mask[512][512], regular[512][512];
static struct poulsback_context *active;
static struct poulsback_frame_writer *capacity_writer;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                \
            abort();                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

static void capacity_shape(struct poulsback_frame_shape *out)
{
    *out = (struct poulsback_frame_shape){
        .width = 256, .height = 256, .colour = {0, 0, 0, 0x3f800000}};
}

static int mask_shape(struct poulsback_context *c, enum poulsback_frame_shade shade,
                      const uint32_t *colour, bool object, struct poulsback_frame_shape *shape)
{
    (void)shade;
    (void)colour;
    CHECK(c == active && object);
    if (capacity_writer)
        capacity_shape(shape);
    else
        memset(shape, 0, sizeof(*shape));
    return 0;
}
static uint32_t offset_object[3], offset_start[3];
static unsigned offset_starts;
static void mask_offset(struct poulsback_ws_render *render, const uint32_t words[3])
{
    CHECK(render == active->render);
    memcpy(offset_start, words, sizeof(offset_start));
    offset_starts++;
}
static int mask_draw(struct poulsback_ws_render *render, const struct poulsback_frame_shape *shape,
                     const struct poulsback_frame_vertices *v)
{
    const struct poulsback_context *c = active;
    CHECK(render == c->render && !shape->cull && v->count == 6);
    calls++;
    if (calls == fail_at)
        return fail_error;
    if (capacity_writer)
        return poulsback_frame_draw(capacity_writer, shape, v);
    float p[6][4];
    memcpy(p, v->clip, sizeof(p));
    float lo[2] = {p[0][0], p[0][1]}, hi[2] = {p[0][0], p[0][1]};
    for (unsigned i = 0; i < 6; i++) {
        CHECK(p[i][2] >= 0 && p[i][2] <= 1 && p[i][3] == 1);
        for (unsigned a = 0; a < 2; a++) {
            lo[a] = MIN2(lo[a], p[i][a]);
            hi[a] = MAX2(hi[a], p[i][a]);
        }
    }
    if (v->isp_groups == 7 && v->isp[0] >> 25 == 7) { /* a polygon offset's: no pixel */
        CHECK(v->cover && v->cover->x0 == v->cover->x1);
        CHECK(lo[0] == -1 && lo[1] == -1 && hi[0] == 1 && hi[1] == 1);
        memcpy(offset_object, v->isp, sizeof(offset_object));
        return 0;
    }
    const bool mask_object = v->isp_groups == 7 && v->isp[0] == 0x07f00300;
    if (!mask_object)
        memset(regular, 0, sizeof(regular));
    for (unsigned y = 0; y < c->fb.height; y++)
        for (unsigned x = 0; x < c->fb.width; x++) {
            float px = 2.0f * ((float)x + .5f) / (float)c->fb.width - 1.0f;
            float py = 1.0f - 2.0f * ((float)y + .5f) / (float)c->fb.height;
            bool covered = px >= lo[0] && px < hi[0] && py >= lo[1] && py < hi[1];
            if (covered && mask_object)
                mask[y][x] = (v->isp[2] & (1u << 25)) != 0;
            if (!mask_object)
                regular[y][x] = covered && mask[y][x];
        }
    return 0;
}
static void mask_fail(struct poulsback_context *c, int error, const char *function, int line)
{
    CHECK(c == active && error && function && line);
    fatal_calls++;
    if (!c->error)
        c->error = error;
}
static int mask_reserve(struct poulsback_ws_render *render,
                        const struct poulsback_frame_space *space,
                        const struct poulsback_frame_prepare *items, uint32_t count)
{
    CHECK(render == active->render);
    room_calls++;
    reserved_anonymous = space->anonymous_bos;
    if (prepare_no_fit || (capacity_writer && !poulsback_frame_room(capacity_writer, space)))
        return POULSBACK_PREPARE_NO_FIT;
    reserve_calls++;
    return capacity_writer ? poulsback_frame_prepare(capacity_writer, space, items, count) : 0;
}

/* The engine's draw-mask scratch: asked once per job, at its first cut, at the frame's extent. */
static unsigned mask_scratch_calls;
static uint32_t mask_scratch_width, mask_scratch_height;
static int mask_scratch_result; /* 0: ready; POULSBACK_ENGINE_MASK_NONE: none for that extent */
static int mask_scratch_ready(struct poulsback_ws_render *render, uint32_t width, uint32_t height)
{
    CHECK(render == active->render);
    mask_scratch_calls++;
    mask_scratch_width = width, mask_scratch_height = height;
    return mask_scratch_result;
}
/* The open job's draws (poulsback_ws_render_draws): 0 unless a case sets them. */
static uint32_t render_draws;
static uint32_t mask_render_draws(struct poulsback_ws_render *render)
{
    (void)render;
    return render_draws;
}
/* The slot's load mark; a case without an engine (a NULL render) has none. */
static int mask_render_load(struct poulsback_ws_render *render, bool sampled)
{
    return render ? poulsback_ws_render_load(render, sampled) : 0;
}
/* No case has a job that a capacity refusal left. */
static bool mask_frame_kept(const struct poulsback_ws_render *render)
{
    (void)render;
    return render_draws != 0;
}

/* The valid bits of one depth/stencil attachment (TRACKED_ZS, a resource of no domain): the
 * resource layer's, others go to it. */
static struct pipe_resource *tracked_zs;
static uint8_t tracked_zs_valid;
static uint8_t mask_zs_valid_mask(struct pipe_resource *r)
{
    return r == tracked_zs ? tracked_zs_valid : poulsback_resource_zs_valid_mask(r);
}
static void mask_zs_update_valid(struct pipe_resource *r, uint8_t clear_mask, uint8_t set_mask)
{
    if (r == tracked_zs)
        tracked_zs_valid = (uint8_t)((tracked_zs_valid & ~clear_mask) | set_mask);
    else
        poulsback_resource_zs_update_valid(r, clear_mask, set_mask);
}

/* Include the actual reservation producer, renaming its unrelated context
 * entry points so a normal fresh libpoulsback link has no duplicate globals. */
bool mask_stencil_target(const struct poulsback_context *);
bool mask_target_supported(const struct poulsback_context *);
int mask_kept_frame_submit(struct poulsback_context *);
int mask_ensure_frame(struct poulsback_context *);
int mask_frame_start(struct poulsback_context *);
int mask_flush_frame(struct poulsback_context *);
int mask_split_frame(struct poulsback_context *);
void mask_swapped(struct poulsback_context *);
void mask_frame_init(struct poulsback_context *);
bool mask_clear_defer(struct poulsback_context *, const struct pipe_framebuffer_state *);
int mask_pending_bind(struct poulsback_context *, const struct pipe_framebuffer_state *);
void mask_pending_replay(struct poulsback_context *);
int mask_pending_commit(struct poulsback_context *, const struct pipe_resource *);
void mask_pending_release(struct poulsback_context *);
int mask_load_begin(struct poulsback_context *, struct poulsback_texture_capture *, bool,
                    struct poulsback_load_plan *);
int mask_batch_continue(struct poulsback_context *, unsigned);
int mask_reclaim(struct poulsback_context *);
int mask_stage_clear(struct poulsback_context *, unsigned, double, unsigned);
void mask_frame_dropped(struct poulsback_context *, int);
void mask_chain_given_up(struct poulsback_context *);
int mask_operation_commit(struct poulsback_context *, struct poulsback_texture_capture *,
                          const struct poulsback_load_plan *, const struct poulsback_object_plan *);
int mask_operation_prepare(struct poulsback_context *, const struct poulsback_load_plan *,
                           const struct poulsback_object_plan *,
                           const struct poulsback_frame_prepare *, uint32_t, uint32_t);
int mask_operation_prepare_pair(struct poulsback_context *, const struct poulsback_load_plan *,
                                const struct poulsback_object_plan *,
                                const struct poulsback_frame_prepare[2], uint32_t, uint32_t);

/* Substitute transport/error endpoints only. Object preparation/emission
 * and operation_prepare below are the production bodies, not copies. */
#define poulsback_context_frame_shape mask_shape
#define poulsback_resource_zs_valid_mask mask_zs_valid_mask
#define poulsback_resource_zs_update_valid mask_zs_update_valid
#define poulsback_ws_render_draw mask_draw
#define poulsback_ws_render_prepare mask_reserve
#define poulsback_ws_render_mask_ready mask_scratch_ready
#define poulsback_ws_render_draws mask_render_draws
#define poulsback_ws_render_frame_kept mask_frame_kept
#define poulsback_ws_render_load mask_render_load
#define poulsback_ws_render_offset mask_offset
#define poulsback_context_fail_at mask_fail
#define poulsback_context_stencil_target mask_stencil_target
#define poulsback_context_target_supported mask_target_supported
#define poulsback_context_kept_frame_submit mask_kept_frame_submit
#define poulsback_context_ensure_frame mask_ensure_frame
#define poulsback_context_frame_start mask_frame_start
#define poulsback_context_flush_frame mask_flush_frame
#define poulsback_context_split_frame mask_split_frame
#define poulsback_context_swapped mask_swapped
#define poulsback_context_frame_init mask_frame_init
#define poulsback_context_clear_defer mask_clear_defer
#define poulsback_context_pending_bind mask_pending_bind
#define poulsback_context_pending_replay mask_pending_replay
#define poulsback_context_pending_commit mask_pending_commit
#define poulsback_context_pending_release mask_pending_release
#define poulsback_context_load_begin mask_load_begin
#define poulsback_context_batch_continue mask_batch_continue
#define poulsback_context_reclaim mask_reclaim
#define poulsback_context_frame_dropped mask_frame_dropped
#define poulsback_context_chain_given_up mask_chain_given_up
#define poulsback_context_operation_commit mask_operation_commit
#define poulsback_context_operation_prepare mask_operation_prepare
#define poulsback_context_operation_prepare_pair mask_operation_prepare_pair
#define poulsback_context_stage_clear mask_stage_clear
#include "poulsback_context_objects.c"
#include "poulsback_context_frame.c"
#undef poulsback_context_stage_clear
#undef poulsback_context_operation_prepare_pair
#undef poulsback_context_operation_prepare
#undef poulsback_context_operation_commit
#undef poulsback_context_chain_given_up
#undef poulsback_context_frame_dropped
#undef poulsback_context_reclaim
#undef poulsback_context_batch_continue
#undef poulsback_context_load_begin
#undef poulsback_context_frame_init
#undef poulsback_context_clear_defer
#undef poulsback_context_pending_bind
#undef poulsback_context_pending_replay
#undef poulsback_context_pending_commit
#undef poulsback_context_pending_release
#undef poulsback_context_swapped
#undef poulsback_context_split_frame
#undef poulsback_context_flush_frame
#undef poulsback_context_frame_start
#undef poulsback_context_ensure_frame
#undef poulsback_context_kept_frame_submit
#undef poulsback_context_target_supported
#undef poulsback_context_stencil_target
#undef poulsback_context_fail_at
#undef poulsback_ws_render_prepare
#undef poulsback_ws_render_mask_ready
#undef poulsback_ws_render_draws
#undef poulsback_ws_render_draw
#undef poulsback_context_frame_shape
#undef poulsback_resource_zs_update_valid
#undef poulsback_resource_zs_valid_mask

static int emit_objects(struct poulsback_context *c, const struct poulsback_object_plan *p,
                        const struct poulsback_frame_prepare *foreground)
{
    if (c->error)
        return c->error;
    const unsigned before = calls;
    const bool cut = c->mask_cut;
    const bool ready = c->stencil_ready, dirty = c->stencil_dirty;
    const uint8_t stencil = c->stencil_value;
    const struct sgx535_rect old = c->mask;
    const unsigned objects = capacity_writer ? poulsback_frame_draws(capacity_writer) : 0;
    int e = mask_operation_prepare(c, NULL, p, foreground, 0, 0);
    CHECK(calls == before && c->mask_cut == cut && !memcmp(&old, &c->mask, sizeof(old)) &&
          c->stencil_ready == ready && c->stencil_dirty == dirty && c->stencil_value == stencil);
    CHECK(!capacity_writer || poulsback_frame_draws(capacity_writer) == objects);
    return e ? e : poulsback_context_objects_emit(c, p);
}
/* A plan as the stack may hold it: every byte stale. */
static struct poulsback_object_plan stale_plan(void)
{
    struct poulsback_object_plan p;
    memset(&p, 0xa5, sizeof(p));
    return p;
}
static int draw_mask(struct poulsback_context *c, bool scissor)
{
    struct poulsback_object_plan p = stale_plan();
    int e = poulsback_context_objects_draw_prepare(c, false, scissor, false, &p);
    return e ? e : emit_objects(c, &p, NULL);
}
static int full_mask(struct poulsback_context *c)
{
    struct poulsback_object_plan p = stale_plan();
    object_plan_begin(c, &p);
    int e = object_plan_mask(c, &p, NULL);
    return e ? e : emit_objects(c, &p, NULL);
}
static int stencil_object(struct poulsback_context *c)
{
    struct poulsback_object_plan p = stale_plan();
    object_plan_begin(c, &p);
    int e = object_plan_stencil(c, &p);
    return e ? e : emit_objects(c, &p, NULL);
}
static int clear_object(struct poulsback_context *c, unsigned buffers, uint32_t colors,
                        uint8_t stencil_mask, const struct pipe_scissor_state *s,
                        const union pipe_color_union *value, double depth, unsigned stencil)
{
    struct poulsback_object_plan p = stale_plan();
    int e = poulsback_context_objects_clear_prepare(c, buffers, colors, stencil_mask, s, value,
                                                    depth, stencil, false, &p);
    return e ? e : emit_objects(c, &p, NULL);
}

static bool in_rect(const int r[4], int x, int y)
{
    return x >= r[0] && x < r[2] && y >= r[1] && y < r[3];
}
/* IMAGE is set in PASS and outside BOX, and nowhere else. */
static void boxed(const struct poulsback_context *c, const bool image[512][512], const int pass[4],
                  const int box[4])
{
    for (int y = 0; y < (int)c->fb.height; y++)
        for (int x = 0; x < (int)c->fb.width; x++)
            CHECK(image[y][x] == (in_rect(pass, x, y) || !in_rect(box, x, y)));
}
static void pixels(const struct poulsback_context *c, const bool image[512][512], int x0, int y0,
                   int x1, int y1)
{
    boxed(c, image, (const int[4]){x0, y0, x1, y1}, (const int[4]){0, 0, 512, 512});
}
static void viewport(struct poulsback_context *c, unsigned x, unsigned y, unsigned width,
                     unsigned height, bool bottom_up)
{
    c->viewport.scale[0] = (float)width / 2;
    c->viewport.translate[0] = (float)x + (float)width / 2;
    c->viewport.scale[1] = (bottom_up ? 1.0f : -1.0f) * (float)height / 2;
    c->viewport.translate[1] = bottom_up ? (float)y + (float)height / 2
                                         : (float)c->fb.height - ((float)y + (float)height / 2);
    c->viewport.scale[2] = c->viewport.translate[2] = .5f;
    poulsback_context_wide_states(c);
}
static void scene(struct poulsback_context *c, unsigned width, unsigned height)
{
    memset(c, 0, sizeof(*c));
    c->render = (struct poulsback_ws_render *)c;
    c->fb.width = width;
    c->fb.height = height;
    c->frame = c->frame_cleared = c->have_viewport = true;
    memset(mask, 1, sizeof(mask));
    active = c;
    calls = fail_at = fatal_calls = room_calls = reserve_calls = 0;
    prepare_no_fit = false;
}

static uint32_t capacity_handle;
static uint64_t capacity_va[6];
static const uint64_t capacity_first[6] = {0x60000000, 0x20000000, 0x40000000,
                                           0x50000000, 0x70000000, 0x34000000};
static int capacity_alloc(void *data, uint32_t cls, uint64_t bytes, struct poulsback_frame_bo *out)
{
    (void)data;
    uint64_t size = 4096;
    while (size < bytes)
        size <<= 1;
    CHECK(cls < ARRAY_SIZE(capacity_va));
    uint64_t address = (capacity_va[cls] + size - 1) & ~(size - 1);
    if (cls == POULSBACK_BO_CLASS_CODE && address / 0x80000 != (address + size - 1) / 0x80000)
        address = (address + 0x7ffff) & ~UINT64_C(0x7ffff);
    capacity_va[cls] = address + size;
    *out = (struct poulsback_frame_bo){
        .handle = ++capacity_handle, .gpu_va = address, .size = size, .map = calloc(1, size)};
    return out->map ? 0 : -ENOMEM;
}
static void capacity_free(void *data, struct poulsback_frame_bo *bo)
{
    (void)data;
    free(bo->map);
    memset(bo, 0, sizeof(*bo));
}
static int capacity_idle(void *data)
{
    (void)data;
    return 0;
}

/* Pinned CTS stencil has35 cells plus33 visualization quads on128x128
 * inside a256 target. Its cell clears ignore the viewport, but each explicit
 * cell rectangle lies inside the current viewport mask. Exercise the actual
 * frame writer's TA window, not a mocked counter or a raised limit. */
static void stencil_capacity(bool compare)
{
    struct poulsback_context c;
    struct poulsback_frame_bo pds, stream, vbo, ibo, target, depth, background_code,
        background_object;
    struct poulsback_frame_job job;
    struct sgx535_vertex_code code;
    struct sgx535_vertex_instruction ir[4];
    const struct poulsback_frame_bo_ops ops = {NULL, capacity_alloc, capacity_free, capacity_idle};
    memcpy(capacity_va, capacity_first, sizeof(capacity_first));
    scene(&c, 256, 256);
    viewport(&c, 32, 48, 128, 128, false);
    struct pipe_resource zs = {.target = PIPE_TEXTURE_2D};
    c.fb.zsbuf.texture = &zs;
    c.fb.zsbuf.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &capacity_writer));
    CHECK(!capacity_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!capacity_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!capacity_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!capacity_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    CHECK(!capacity_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 256 * 256 * 4, &target));
    CHECK(!capacity_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 256 * 256 * 4, &depth));
    const uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
    memcpy(ibo.map, indices, sizeof(indices));
    CHECK(!capacity_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &background_code));
    CHECK(!capacity_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &background_object));
    poulsback_frame_begin(capacity_writer, &pds, &stream, &background_code, &background_object);
    CHECK(!stencil_object(&c));
    c.stencil_ready = true;
    for (unsigned i = 0; i < 4; i++)
        ir[i] = (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MOV,
                                                   .output = (int8_t)i,
                                                   .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, i}}};
    CHECK(sgx535_vertex_encode(ir, 4, 4, &code) == SGX535_VERTEX_OK);
    const struct poulsback_frame_gpu_program program = {123, code.words, code.instruction_count,
                                                        code.temps};
    const uint32_t constants[1] = {0};
    const struct poulsback_frame_gpu_draw draw = {.program = &program,
                                                  .element_count = 1,
                                                  .element = {{vbo.handle, vbo.gpu_va, 4, 16}},
                                                  .constants = constants,
                                                  .constant_count = 1,
                                                  .index_handle = ibo.handle,
                                                  .index_address = ibo.gpu_va,
                                                  .count = 6};
    struct poulsback_frame_shape shape;
    capacity_shape(&shape);
    for (unsigned cell = 0; cell < 35; cell++) {
        const unsigned x = 32 + cell % 6 * 21, y = 256 - 48 - (cell / 6 + 1) * 21;
        const struct pipe_scissor_state r = {x, y, x + 21, y + 21};
        const int target_stencil = cell < 33 ? (int)MIN2(cell * 8, 255u) : cell == 33 ? 256 : -1;
        const int clear_stencil =
            compare && target_stencil < 255 ? target_stencil + 1 : target_stencil;
        CHECK(!clear_object(&c, compare ? PIPE_CLEAR_STENCIL : PIPE_CLEAR_DEPTH, 0, 0xff, &r, NULL,
                            0, (unsigned)clear_stencil));
        const unsigned quads = compare ? (target_stencil < 255 ? 2 : 0) : 1;
        for (unsigned q = 0; q < quads; q++) {
            struct poulsback_object_plan objects = stale_plan();
            CHECK(!poulsback_context_objects_draw_prepare(&c, false, false, false, &objects));
            const struct poulsback_frame_prepare fg = {.shape = &shape, .gpu = &draw};
            CHECK(!emit_objects(&c, &objects, &fg));
            int e = poulsback_frame_draw_gpu(capacity_writer, &shape, &draw);
            if (e)
                fprintf(stderr,
                        "stencil capacity compare=%u cell=%u quad=%u actual_objects=%u error=%d\n",
                        compare, cell, q, poulsback_frame_draws(capacity_writer), e);
            CHECK(!e);
        }
    }
    for (unsigned i = 0; i < 33; i++) {
        struct poulsback_object_plan objects = stale_plan();
        CHECK(!poulsback_context_objects_draw_prepare(&c, false, false, false, &objects));
        const struct poulsback_frame_prepare fg = {.shape = &shape, .gpu = &draw};
        CHECK(!emit_objects(&c, &objects, &fg));
        CHECK(!poulsback_frame_draw_gpu(capacity_writer, &shape, &draw));
    }
    unsigned total = poulsback_frame_draws(capacity_writer);
    CHECK(total == (compare ? 137u : 106u));
    CHECK(!poulsback_frame_end(
        capacity_writer,
        &(struct poulsback_frame_buffer){target.handle, 1024, target.gpu_va, target.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
    printf("PASS actual stencil %s frame: %u objects below160\n",
           compare ? "compare" : "depth-fail", total);
    /* The context's operations (a viewport mask's helpers, then the foreground) go into one
     * frame until the writer's TA window cannot take the next whole operation: the
     * preparation then answers POULSBACK_PREPARE_NO_FIT (the batch boundary gpu_operation
     * takes) with nothing of it appended, far past 256 objects; the frame ends, and the
     * refused operation goes whole into the next one. */
    poulsback_frame_begin(capacity_writer, &pds, &stream, &background_code, &background_object);
    unsigned operations = 0, helpers = 0;
    int e;
    for (;;) {
        viewport(&c, operations % 2 ? 32 : 40, 48, 128, 128, false);
        struct poulsback_object_plan objects = stale_plan();
        CHECK(!poulsback_context_objects_draw_prepare(&c, false, false, false, &objects));
        const struct poulsback_frame_prepare fg = {.shape = &shape, .gpu = &draw};
        const unsigned before = poulsback_frame_draws(capacity_writer);
        e = emit_objects(&c, &objects, &fg);
        if (e) {
            CHECK(e == POULSBACK_PREPARE_NO_FIT && objects.count &&
                  poulsback_frame_draws(capacity_writer) == before);
            break;
        }
        CHECK(!poulsback_frame_draw_gpu(capacity_writer, &shape, &draw));
        helpers += poulsback_frame_draws(capacity_writer) - before - 1u;
        ++operations;
    }
    total = poulsback_frame_draws(capacity_writer);
    CHECK(total == operations + helpers && helpers >= operations && total > 256u);
    CHECK(!poulsback_frame_end(
        capacity_writer,
        &(struct poulsback_frame_buffer){target.handle, 1024, target.gpu_va, target.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
    poulsback_frame_begin(capacity_writer, &pds, &stream, &background_code, &background_object);
    c.mask_cut = false;
    {
        struct poulsback_object_plan objects = stale_plan();
        CHECK(!poulsback_context_objects_draw_prepare(&c, false, false, false, &objects));
        const struct poulsback_frame_prepare fg = {.shape = &shape, .gpu = &draw};
        CHECK(objects.count && !emit_objects(&c, &objects, &fg));
        CHECK(!poulsback_frame_draw_gpu(capacity_writer, &shape, &draw));
        CHECK(poulsback_frame_draws(capacity_writer) == objects.count + 1u);
    }
    poulsback_frame_discard(capacity_writer);
    printf("PASS window boundary: %u operations, %u objects (%u helpers) in one frame\n",
           operations, total, helpers);
    poulsback_frame_writer_destroy(capacity_writer);
    capacity_writer = NULL;
    capacity_free(NULL, &pds);
    capacity_free(NULL, &stream);
    capacity_free(NULL, &vbo);
    capacity_free(NULL, &ibo);
    capacity_free(NULL, &target);
    capacity_free(NULL, &depth);
    capacity_free(NULL, &background_code);
    capacity_free(NULL, &background_object);
}
/* The frame's extent is 1..2048 pixels per axis: those pass the size check (a framebuffer
 * with no attachment is refused after it, by its colour attachment), 0 and 4096 on either
 * axis, and more, are refused by it. A drawable over 2048 within what the 2D core moves (an
 * extended desktop's window, up to 4064 x 4095) is refused by its own name, its depth attachment
 * included, so its skipped draws and clears are counted as such. Bound, such a drawable's
 * frames target the wide stage, at most 2048 each way, which passes the check. */
static void frame_extent(void)
{
    static const char size[] = "the frame's size", wide[] = "a drawable over 2048 pixels";
    static const unsigned fit[] = {1, 2047, 2048}, over[] = {0, 2049, 4064, 4096};
    static const unsigned wide_sizes[][2] = {{2944, 1080}, {2049, 1}, {1, 2049}, {4064, 4095}};
    struct poulsback_context c;
    struct poulsback_wide_view view;
    for (unsigned w = 0; w < ARRAY_SIZE(fit); w++)
        for (unsigned h = 0; h < ARRAY_SIZE(fit); h++) {
            scene(&c, fit[w], fit[h]);
            CHECK(target_refusal(&c) && strcmp(target_refusal(&c), size) &&
                  strcmp(target_refusal(&c), wide));
            CHECK(!poulsback_wide_view_init(fit[w], fit[h], &view));
        }
    for (unsigned i = 0; i < ARRAY_SIZE(over); i++)
        for (unsigned j = 0; j < ARRAY_SIZE(fit); j++) {
            const char *expected = over[i] == 2049 || over[i] == 4064 ? wide : size;
            scene(&c, over[i], fit[j]);
            CHECK(!strcmp(target_refusal(&c), expected));
            scene(&c, fit[j], over[i]);
            CHECK(!strcmp(target_refusal(&c), expected));
            CHECK(over[i] == 2049 || over[i] == 4064 ||
                  !poulsback_wide_view_init(over[i], fit[j], &view));
        }
    /* the 2D core's rows end at 4064 32 bpp pixels: no stage past them */
    static const unsigned beyond[][2] = {{4065, 100}, {4095, 100}, {100, 4096}};
    for (unsigned i = 0; i < ARRAY_SIZE(beyond); i++)
        CHECK(!poulsback_wide_view_init(beyond[i][0], beyond[i][1], &view));
    scene(&c, 4065, 100); /* past the 2D core's rows */
    CHECK(!strcmp(target_refusal(&c), size));
    scene(&c, 2944, 1080);
    CHECK(!strcmp(target_refusal(&c), wide));
    /* A back buffer over 2048 is bounded where it is created by what the 2D core moves (rows
     * of 4064 32 bpp pixels, 4095 rows, 16 MiB); its depth is metadata within the same bounds */
    static const struct {
        unsigned width, height;
        bool fits;
    } images[] = {{2049, 1, true},    {4064, 1032, true}, {1, 4095, true}, {4064, 1033, false},
                  {4065, 100, false}, {4095, 100, false}, {1, 4096, false}};
    for (unsigned i = 0; i < ARRAY_SIZE(images); i++) {
        const struct pipe_resource colour = {.target = PIPE_TEXTURE_2D,
                                             .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                             .width0 = images[i].width,
                                             .height0 = (uint16_t)images[i].height,
                                             .depth0 = 1,
                                             .array_size = 1,
                                             .bind = PIPE_BIND_RENDER_TARGET};
        const struct pipe_resource depth = {.target = PIPE_TEXTURE_2D,
                                            .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                            .width0 = images[i].width,
                                            .height0 = (uint16_t)images[i].height,
                                            .depth0 = 1,
                                            .array_size = 1,
                                            .bind = PIPE_BIND_DEPTH_STENCIL};
        struct poulsback_ws_layout layout;
        CHECK(poulsback_texture_linear_layout(&colour, 0, &layout) == images[i].fits);
        CHECK(poulsback_texture_wide_depth(&depth) ==
              (images[i].width <= 4064u && images[i].height <= 4095u));
    }
    /* an import keeps its own pitch: a 3000-wide one at the 2D core's 16256 bytes or past them
     * (the stage declines to bind one past the 2D core's rows) */
    const struct pipe_resource imported = {.target = PIPE_TEXTURE_2D,
                                           .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                           .width0 = 3000,
                                           .height0 = 100,
                                           .depth0 = 1,
                                           .array_size = 1,
                                           .bind = PIPE_BIND_RENDER_TARGET};
    struct poulsback_ws_layout imported_layout;
    CHECK(poulsback_texture_linear_layout(&imported, 16256, &imported_layout) &&
          poulsback_texture_linear_layout(&imported, 16384, &imported_layout));
    for (unsigned i = 0; i < ARRAY_SIZE(wide_sizes); i++) {
        CHECK(poulsback_wide_view_init(wide_sizes[i][0], wide_sizes[i][1], &view));
        CHECK(view.stage_width == MIN2(wide_sizes[i][0], 2048u) &&
              view.stage_height == MIN2(wide_sizes[i][1], 2048u) && !view.x && !view.y);
        scene(&c, view.stage_width, view.stage_height);
        CHECK(target_refusal(&c) && strcmp(target_refusal(&c), size));
    }
}

/* The wide stage's 2D jobs (poulsback_context_image_job): loads, stores and fills, in order. */
static struct wide_job {
    struct pipe_resource *dst, *src;
    struct poulsback_engine_copy copy;
} wide_jobs[16];
static unsigned wide_job_count, wide_job_refusals;
static bool wide_no_room; /* wide_context: the reclaim finds no room */
/* the stage's capacity retry: no room after the reclaim while a test refuses its jobs */
int __real_poulsback_context_reclaim(struct poulsback_context *c);
int __wrap_poulsback_context_reclaim(struct poulsback_context *c);
int __wrap_poulsback_context_reclaim(struct poulsback_context *c)
{
    return wide_no_room ? -ENOSPC : __real_poulsback_context_reclaim(c);
}
int __wrap_poulsback_context_image_job(struct poulsback_context *c, struct pipe_resource *dst,
                                       struct pipe_resource *src,
                                       const struct poulsback_engine_copy *copy,
                                       enum poulsback_publication *publication);
int __wrap_poulsback_context_image_job(struct poulsback_context *c, struct pipe_resource *dst,
                                       struct pipe_resource *src,
                                       const struct poulsback_engine_copy *copy,
                                       enum poulsback_publication *publication)
{
    CHECK(c == active && wide_job_count < ARRAY_SIZE(wide_jobs));
    if (wide_job_refusals) {
        wide_job_refusals--;
        *publication = POULSBACK_PUBLICATION_NOT;
        return -ENOSPC;
    }
    wide_jobs[wide_job_count++] = (struct wide_job){dst, src, *copy};
    *publication = POULSBACK_PUBLICATION_CONFIRMED;
    return 0;
}
static bool job_is(unsigned i, const struct pipe_resource *dst, const struct pipe_resource *src,
                   int32_t x, int32_t y, int32_t src_x, int32_t src_y, uint32_t width,
                   uint32_t height)
{
    const struct poulsback_engine_copy *k = &wide_jobs[i].copy;
    return i < wide_job_count && wide_jobs[i].dst == dst && wide_jobs[i].src == src && k->x == x &&
           k->y == y && k->width == width && k->height == height && !k->fills &&
           k->src_x == src_x && k->src_y == src_y;
}
static bool fill_is(unsigned i, const struct pipe_resource *window, unsigned part, int32_t x0,
                    int32_t y0, int32_t x1, int32_t y1, uint32_t pixel)
{
    const struct poulsback_engine_copy *k = &wide_jobs[i].copy;
    const struct poulsback_2d_rect *f = &k->fill[part];
    return i < wide_job_count && wide_jobs[i].dst == window && wide_jobs[i].src == window &&
           part < k->fills && k->pixel == pixel && f->x == x0 && f->y == y0 &&
           f->width == (uint32_t)(x1 - x0) && f->height == (uint32_t)(y1 - y0);
}
static bool rect_is(const struct sgx535_rect *r, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    return r->x0 == x0 && r->y0 == y0 && r->x1 == x1 && r->y1 == y1;
}
/* GL's viewport (X, Y, W, H) of a top-down drawable H_D rows high, in Gallium's terms. */
static struct pipe_viewport_state gl_viewport(float x, float y, float w, float h, float hd)
{
    return (struct pipe_viewport_state){.scale = {w / 2, -h / 2, .5f},
                                        .translate = {x + w / 2, hd - y - h / 2, .5f}};
}
/* The stage's depth planes: a use of depth or stencil is refused only over pixels another
 * origin's plane wrote since the last whole clear, or a replaced plane took away; a whole depth
 * clear and a whole stencil clear reach the other planes apart. */
static void wide_planes(void)
{
    static const char overlap[] = "depth drawn at an overlapping wide stage",
                      lost[] = "depth drawn at a wide stage origin no longer held";
    struct pipe_resource planes[POULSBACK_WIDE_PLANES];
    struct poulsback_wide w = {.view = {2944, 1080, 2048, 1080, 0, 0}};
    const struct sgx535_rect left = {0, 0, 1472, 1080}, right = {1472, 0, 2944, 1080},
                             middle = {1000, 0, 2500, 1080};
    /* a two-player split screen on a 2944 x 1080 window: each half at its own origin, with
     * depth and stencil, both draw (the stages overlap, the halves do not) */
    w.planes[0].plane = &planes[0];
    poulsback_wide_plane_take(&w, 0, true);
    CHECK(!poulsback_wide_plane_shadowed(&w, &left, true, true));
    poulsback_wide_plane_drawn(&w, &left, true, true);
    w.view.x = 896;
    w.planes[1].plane = &planes[1];
    poulsback_wide_plane_take(&w, 1, true);
    w.plane = 1;
    CHECK(!poulsback_wide_plane_shadowed(&w, &right, true, true));
    poulsback_wide_plane_drawn(&w, &right, true, false);
    w.view.x = 0;
    w.plane = 0;
    CHECK(!poulsback_wide_plane_shadowed(&w, &left, true, true));
    /* pixels both origins reach: refused where the other plane wrote them, per buffer */
    w.plane = 1;
    CHECK(!strcmp(poulsback_wide_plane_shadowed(&w, &middle, true, false), overlap));
    CHECK(!strcmp(poulsback_wide_plane_shadowed(&w, &middle, false, true), overlap));
    w.plane = 0;
    CHECK(!strcmp(poulsback_wide_plane_shadowed(&w, &middle, true, false), overlap));
    CHECK(!poulsback_wide_plane_shadowed(&w, &middle, false, true)); /* no stencil on the right */
    /* a fifth origin replaces the next plane: the pixels it wrote are lost, refused by name until
     * a whole clear of that buffer */
    for (unsigned i = 2; i < POULSBACK_WIDE_PLANES; i++) {
        w.planes[i].plane = &planes[i];
        w.view.x = 100u * i;
        poulsback_wide_plane_take(&w, i, true);
    }
    CHECK(w.next_plane == 0);
    w.view.x = 600;
    poulsback_wide_plane_take(&w, 0, true);
    w.plane = 0;
    CHECK(!strcmp(poulsback_wide_plane_shadowed(&w, &left, true, false), lost));
    CHECK(!strcmp(poulsback_wide_plane_shadowed(&w, &left, false, true), lost));
    const struct poulsback_wide_clear depth_only = {.depth = true, .depth_value = .5};
    poulsback_wide_plane_cleared(&w, &depth_only);
    CHECK(!poulsback_wide_plane_shadowed(&w, &left, true, false));
    CHECK(!strcmp(poulsback_wide_plane_shadowed(&w, &left, false, true), lost));
    /* A whole depth and stencil clear on plane 0 reaches the others before their frames */
    const struct poulsback_wide_clear both = {
        .depth = true, .stencil_whole = true, .depth_value = 1.0, .stencil = 0x5a};
    poulsback_wide_plane_cleared(&w, &both);
    CHECK(!poulsback_wide_plane_shadowed(&w, &left, false, true));
    CHECK(!poulsback_wide_plane_pending(&w, 0) && w.has_clear_s && w.clear_stencil == 0x5a);
    w.plane = 1;
    CHECK(poulsback_wide_plane_pending(&w, 0) == (PIPE_CLEAR_DEPTH | PIPE_CLEAR_STENCIL));
    w.planes[1].clear_z = w.planes[1].clear_s = false; /* plane_ready's clear */
    /* a whole depth-only clear on plane 1 (Gallium passes GL's stencil value too): plane 0 takes
     * the depth alone and keeps its stencil */
    const struct poulsback_wide_clear depth_again = {
        .depth = true, .depth_value = .25, .stencil = 0x00};
    poulsback_wide_plane_cleared(&w, &depth_again);
    w.plane = 0;
    CHECK(poulsback_wide_plane_pending(&w, 0) == PIPE_CLEAR_DEPTH && w.clear_stencil == 0x5a &&
          w.clear_depth == .25);
    /* a plane that takes an origin after a depth and stencil clear, then sees a whole depth-only
     * clear in its first frame: its stencil is cleared first, never left undefined */
    w.view.x = 700;
    poulsback_wide_plane_take(&w, 2, true);
    w.plane = 2;
    CHECK(poulsback_wide_plane_pending(&w, PIPE_CLEAR_DEPTH) == PIPE_CLEAR_STENCIL);
    /* a whole stencil-only clear leaves the planes' depth and its drawn pixels alone */
    poulsback_wide_plane_drawn(&w, &right, true, false);
    w.planes[2].clear_z = false;
    const struct poulsback_wide_clear stencil_only = {.stencil_whole = true, .stencil = 3};
    poulsback_wide_plane_cleared(&w, &stencil_only);
    w.plane = 3;
    CHECK(poulsback_wide_plane_pending(&w, 0) == (PIPE_CLEAR_DEPTH | PIPE_CLEAR_STENCIL) &&
          !strcmp(poulsback_wide_plane_shadowed(&w, &right, true, false), overlap));
    /* depth without stencil (Z24X8) takes no stencil clear */
    w.view.x = 800;
    poulsback_wide_plane_take(&w, 3, false);
    CHECK(poulsback_wide_plane_pending(&w, 0) == PIPE_CLEAR_DEPTH);
}

/* A draw whose mask passes the stage (st's glBitmap, glDrawPixels, clear quad and the
 * blitter take the whole drawable's viewport) moves the stage over the pixels its vertices cover
 * where one stage holds them and every vertex stays in the stage's position range; else it is
 * refused, never clipped at the stage's edge. */
static void wide_vertices(void)
{
    struct poulsback_wide_view v;
    CHECK(poulsback_wide_view_init(2944, 1080, &v));
    const struct sgx535_rect whole = {0, 0, 2944, 1080};
    struct sgx535_rect r;
    /* a glyph right of column 2048: its 16 x 16 pixels, the stage at 896 holds it */
    float low[2] = {2400.0f, 100.0f}, high[2] = {2416.0f, 116.0f};
    CHECK(poulsback_wide_vertex_rect(&v, &whole, low, high, &r) &&
          rect_is(&r, 2400, 100, 2416, 116));
    /* a scissor cuts it as the mask does */
    const struct sgx535_rect cut = {2408, 0, 2944, 1080};
    CHECK(poulsback_wide_vertex_rect(&v, &cut, low, high, &r) && rect_is(&r, 2408, 100, 2416, 116));
    /* a 1900-wide zoomed glDrawPixels at 1000: one stage, its vertices in range */
    low[0] = 1000.0f, high[0] = 2900.0f;
    CHECK(poulsback_wide_vertex_rect(&v, &whole, low, high, &r) &&
          rect_is(&r, 1000, 100, 2900, 116));
    /* the whole window's quad (a masked clear, a scaled blit): more than one stage */
    low[0] = 0.0f, high[0] = 2944.0f;
    CHECK(!poulsback_wide_vertex_rect(&v, &whole, low, high, &r));
    /* a glyph past the window's right edge: one vertex farther than 2048 from every origin */
    low[0] = 2930.0f, high[0] = 2962.0f;
    CHECK(!poulsback_wide_vertex_rect(&v, &whole, low, high, &r));
    /* off the window: nothing drawn, nothing moved */
    low[0] = 3000.0f, high[0] = 3016.0f;
    CHECK(poulsback_wide_vertex_rect(&v, &whole, low, high, &r) && r.x1 <= r.x0);
    /* a NaN or empty bound has no pixels to name */
    low[0] = NAN;
    CHECK(!poulsback_wide_vertex_rect(&v, &whole, low, high, &r));
}

/* Rectangles larger than a stage (a masked clear's quad, a scaled blit, a zoomed
 * glDrawPixels): tiles of at most the stage's size; the rectangle a draw's vertices form, read
 * back with affine attributes only; each tile's fan clipped to it with its values interpolated. */
static void wide_rectangles(void)
{
    struct poulsback_wide_view v;
    struct sgx535_rect tiles[4];
    CHECK(poulsback_wide_view_init(2944, 1080, &v));
    const struct sgx535_rect whole = {0, 0, 2944, 1080}, small = {100, 0, 900, 1080};
    CHECK(poulsback_wide_tiles(&v, &whole, tiles) == 2 && rect_is(&tiles[0], 0, 0, 2048, 1080) &&
          rect_is(&tiles[1], 2048, 0, 2944, 1080));
    CHECK(poulsback_wide_tiles(&v, &small, tiles) == 1 && rect_is(&tiles[0], 100, 0, 900, 1080));
    CHECK(poulsback_wide_view_init(4064, 4095, &v));
    const struct sgx535_rect big = {0, 0, 4064, 4095};
    CHECK(poulsback_wide_tiles(&v, &big, tiles) == 4 && rect_is(&tiles[3], 2048, 2048, 4064, 4095));
    /* st's quad over a 2944 x 1080 drawable: position and texture coordinate, four floats each */
    static float quad[4][8] = {{-1, -1, 0, 1, 0, 0, 0, 1},
                               {1, -1, 0, 1, 1, 0, 0, 1},
                               {1, 1, 0, 1, 1, 1, 0, 1},
                               {-1, 1, 0, 1, 0, 1, 0, 1}};
    static struct state elements = {.kind = ELEMENTS};
    elements.u.ve.count = 2;
    elements.u.ve.element[0] = (struct pipe_vertex_element){
        .src_offset = 0, .src_stride = 32, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT};
    elements.u.ve.element[1] = (struct pipe_vertex_element){
        .src_offset = 16, .src_stride = 32, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT};
    static struct poulsback_context c;
    c.bound[ELEMENTS] = &elements;
    c.vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = quad};
    c.vb_count = 1;
    const struct pipe_viewport_state vp = {.scale = {1472, 540, 1}, .translate = {1472, 540, 0}};
    struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLE_FAN, .instance_count = 1};
    const struct pipe_draw_start_count_bias four = {.count = 4};
    static struct poulsback_vertex_rect r;
    CHECK(!poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 0u, &vp, &r) && r.x0 == 0 &&
          r.x1 == 2944 && r.y0 == 0 && r.y1 == 1080 && r.elements == 2);
    /* a vertex colour's copy (CLAMPED) clamps at the new corners: taken where it varies within
     * [0, 1] or is the same at every vertex, refused where it varies past 1 */
    CHECK(!poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 2u, 0u, &vp, &r));
    for (unsigned k = 0; k < 4; k++)
        quad[k][4] *= 2.0f, quad[k][6] = 5.0f;
    CHECK(poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 2u, 0u, &vp, &r) == -EOPNOTSUPP &&
          !poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 0u, &vp, &r));
    for (unsigned k = 0; k < 4; k++)
        quad[k][4] /= 2.0f;
    CHECK(!poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 2u, 0u, &vp, &r));
    for (unsigned k = 0; k < 4; k++)
        quad[k][6] = 0.0f;
    CHECK(!poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 0u, &vp, &r));
    /* a flat-shaded colour's input (SAME): taken where it is the same at every vertex */
    CHECK(poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 2u, &vp, &r) == -EOPNOTSUPP);
    for (unsigned k = 0; k < 4; k++)
        quad[k][4] = 0.25f, quad[k][5] = 0.5f;
    CHECK(!poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 2u, &vp, &r));
    for (unsigned k = 0; k < 4; k++)
        quad[k][4] = (float)(k == 1 || k == 2), quad[k][5] = (float)(k >= 2);
    CHECK(!poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 0u, &vp, &r));
    /* the tile right of column 2048: its fan from 2048, the texture coordinate 2048/2944 there */
    static uint8_t rows[PB_VERTEX_BUFFERS][POULSBACK_RECT_ROW_BYTES];
    const float win[4] = {2048, 0, 2944, 1080};
    uint32_t used;
    poulsback_vertex_rect_rows(&c, &r, &vp, win, rows, &used);
    float row[4][8];
    memcpy(row, rows[0], sizeof(row));
    CHECK(used == 1u && fabsf(row[0][0] - 576.0f / 1472.0f) < 1e-6f && row[0][1] == -1.0f &&
          row[1][0] == 1.0f && row[2][1] == 1.0f && row[3][0] == row[0][0] &&
          fabsf(row[0][4] - 2048.0f / 2944.0f) < 1e-6f && row[1][4] == 1.0f && row[2][5] == 1.0f &&
          row[0][7] == 1.0f);
    /* two triangles split along the other diagonal, indexed: the same rectangle */
    static const uint16_t split[6] = {0, 1, 3, 1, 2, 3};
    info = (struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLES,
                                   .instance_count = 1,
                                   .index_size = 2,
                                   .has_user_indices = 1,
                                   .index.user = split};
    const struct pipe_draw_start_count_bias six = {.count = 6};
    CHECK(!poulsback_vertex_rect_read(&c, &info, &six, 0, 1.0f, 0u, 0u, &vp, &r));
    /* two triangles that leave out adjacent corners do not cover it */
    static const uint16_t half[6] = {0, 1, 2, 1, 2, 3};
    info.index.user = half;
    CHECK(poulsback_vertex_rect_read(&c, &info, &six, 0, 1.0f, 0u, 0u, &vp, &r) == -EOPNOTSUPP);
    /* a texture coordinate that is not affine over it (a perspective quad) is refused */
    info = (struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLE_FAN, .instance_count = 1};
    quad[2][4] = 0.5f;
    CHECK(poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 0u, &vp, &r) == -EOPNOTSUPP);
    quad[2][4] = 1.0f;
    /* a vertex off the rectangle's corners (a rotated quad) is refused */
    quad[1][1] = -0.9f;
    CHECK(poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 0u, &vp, &r) == -EOPNOTSUPP);
    quad[1][1] = -1.0f;
    /* a w the program takes from the input (W 0): the same at every vertex, xy over it */
    for (unsigned k = 0; k < 4; k++)
        for (unsigned j = 0; j < 4; j++)
            quad[k][j] *= 2.0f;
    CHECK(!poulsback_vertex_rect_read(&c, &info, &four, 0, 0.0f, 0u, 0u, &vp, &r) && r.w == 2.0f &&
          r.x0 == 0 && r.x1 == 2944 && !r.reversed);
    poulsback_vertex_rect_rows(&c, &r, &vp, win, rows, &used);
    memcpy(row, rows[0], sizeof(row));
    CHECK(fabsf(row[0][0] - 2.0f * 576.0f / 1472.0f) < 1e-6f && row[0][3] == 2.0f);
    quad[2][3] = 3.0f;
    CHECK(poulsback_vertex_rect_read(&c, &info, &four, 0, 0.0f, 0u, 0u, &vp, &r) == -EOPNOTSUPP);
    for (unsigned k = 0; k < 4; k++)
        for (unsigned j = 0; j < 4; j++)
            quad[k][j] = k == 2 && j == 3 ? 1.0f : quad[k][j] / 2.0f;
    /* wound the other way (corners 0, 3, 2, 1): the replayed fan keeps its winding */
    static const uint16_t clockwise[4] = {0, 3, 2, 1};
    info = (struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLE_FAN,
                                   .instance_count = 1,
                                   .index_size = 2,
                                   .has_user_indices = 1,
                                   .index.user = clockwise};
    CHECK(!poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 0u, &vp, &r) && r.reversed);
    poulsback_vertex_rect_rows(&c, &r, &vp, win, rows, &used);
    memcpy(row, rows[0], sizeof(row));
    CHECK(fabsf(row[0][0] - 576.0f / 1472.0f) < 1e-6f && row[0][1] == -1.0f &&
          fabsf(row[1][0] - 576.0f / 1472.0f) < 1e-6f && row[1][1] == 1.0f && row[2][0] == 1.0f &&
          row[3][1] == -1.0f && row[3][0] == 1.0f);
    info = (struct pipe_draw_info){.mode = MESA_PRIM_TRIANGLE_FAN, .instance_count = 1};
    /* an element the CPU does not interpolate (unsigned bytes) is refused */
    elements.u.ve.element[1].src_format = PIPE_FORMAT_R8G8B8A8_UNORM;
    CHECK(poulsback_vertex_rect_read(&c, &info, &four, 0, 1.0f, 0u, 0u, &vp, &r) == -EOPNOTSUPP);
}

/* A replayed tile's draw is charged its tile's pixels (the loop cap and job budget), not the
 * stage's that the whole-window viewport covers. */
static void wide_tile_pixels(void)
{
    struct poulsback_context c;
    struct state raster = {.kind = RASTER};
    scene(&c, 2048, 1080);
    c.bound[RASTER] = &raster;
    c.viewport = (struct pipe_viewport_state){.scale = {1024, 540, 1}, .translate = {1024, 540, 0}};
    CHECK(poulsback_context_draw_pixels(&c) == 2048u * 1080u);
    CHECK(poulsback_wide_view_init(2944, 1080, &c.wide.view));
    c.wide.view.x = 896;
    c.wide.active = c.wide.replay = true;
    c.wide.tile = (struct sgx535_rect){2048, 0, 2944, 1080};
    CHECK(poulsback_context_draw_pixels(&c) == 896u * 1080u);
    c.wide.replay = false;
    CHECK(poulsback_context_draw_pixels(&c) == 2048u * 1080u);
    active = NULL;
}
/* The stage's origin keeps the pixels a draw's vertices may reach (its viewport) inside the
 * SGX535's vertex range, at -1024 to 2048 from it, wherever an origin over the mask can. */
static void wide_reach(void)
{
    struct poulsback_wide_view v;
    CHECK(poulsback_wide_view_init(3840, 1080, &v));
    /* GL's viewport 0..2048 under a scissor at 1900..2000: not 1888 (window 768 would clamp) */
    const struct sgx535_rect mask = {1900, 0, 2000, 1080}, viewport = {0, 0, 2048, 1080};
    CHECK(poulsback_wide_reachable(&v, &mask, &viewport));
    poulsback_wide_place(&v, &mask, &viewport);
    CHECK(v.x == 1024 && poulsback_wide_inside(&v, &mask) &&
          poulsback_wide_settled(&v, &mask, &viewport));
    poulsback_wide_place(&v, &mask,
                         &mask); /* the mask alone: as far right as the drawable allows */
    CHECK(v.x == 1792 && poulsback_wide_inside(&v, &mask) &&
          !poulsback_wide_settled(&v, &mask, &viewport));
    /* Mesa's whole-drawable viewport under a scissor at 100..200: no origin over the mask holds
     * 0..3840 (the vertices decide); the move keeps the mask's corner */
    const struct sgx535_rect whole = {0, 0, 3840, 1080}, left = {100, 0, 200, 10};
    CHECK(!poulsback_wide_reachable(&v, &left, &whole));
    poulsback_wide_place(&v, &left, &whole);
    CHECK(v.x == 96 && poulsback_wide_settled(&v, &left, &whole));
    /* an empty mask: reachable and settled anywhere */
    const struct sgx535_rect none = {0};
    CHECK(poulsback_wide_reachable(&v, &none, &whole) && poulsback_wide_settled(&v, &none, &whole));
}

/* The stage's model alone: origins, masks, the parts a clear leaves outside, the viewport and
 * scissor in stage pixels, and the depth planes' slots. */
static void wide_model(void)
{
    struct poulsback_wide_view v;
    struct sgx535_rect r, out[4];
    CHECK(poulsback_wide_view_init(2944, 1080, &v));
    /* GL's whole-window viewport is cut to the advertised 2048: the stage at the origin holds it */
    struct pipe_viewport_state vp = gl_viewport(0, 0, 2048, 1080, 1080);
    r = poulsback_wide_mask(&v, &vp, NULL);
    CHECK(rect_is(&r, 0, 0, 2048, 1080) && poulsback_wide_inside(&v, &r));
    /* a viewport at x = 1000: the stage moves to x = 992 (32-aligned) and keeps it inside */
    vp = gl_viewport(1000, 0, 400, 300, 1080);
    r = poulsback_wide_mask(&v, &vp, NULL);
    CHECK(rect_is(&r, 1000, 780, 1400, 1080) && poulsback_wide_inside(&v, &r));
    vp = gl_viewport(2500, 100, 400, 300, 1080);
    r = poulsback_wide_mask(&v, &vp, NULL);
    CHECK(rect_is(&r, 2500, 680, 2900, 980) && !poulsback_wide_inside(&v, &r));
    poulsback_wide_place(&v, &r, &r);
    CHECK(v.x == 896 && !v.y && poulsback_wide_inside(&v, &r)); /* clamped: 2944 - 2048 */
    r = (struct sgx535_rect){1000, 0, 1400, 10};
    poulsback_wide_place(&v, &r, &r);
    CHECK(v.x == 896 && !v.y); /* 992 would leave the drawable */
    /* on a wider drawable the corner aligns down to 32 pixels */
    CHECK(poulsback_wide_view_init(4000, 1080, &v));
    poulsback_wide_place(&v, &r, &r);
    CHECK(v.x == 992 && !v.y && poulsback_wide_inside(&v, &r));
    /* a mask exactly the stage's width keeps its own unaligned corner */
    r = (struct sgx535_rect){100, 0, 2148, 10};
    poulsback_wide_place(&v, &r, &r);
    CHECK(v.x == 100 && poulsback_wide_inside(&v, &r));
    CHECK(poulsback_wide_view_init(2944, 1080, &v));
    /* a scissor cuts the mask; an empty mask is inside any stage and moves nothing */
    const struct pipe_scissor_state sc = {2600, 0, 2700, 1080};
    vp = gl_viewport(0, 0, 2048, 1080, 1080);
    r = poulsback_wide_mask(&v, &vp, &sc);
    CHECK(!r.x0 && !r.x1 && poulsback_wide_inside(&v, &r));
    vp = gl_viewport(2500, 0, 400, 1080, 1080);
    r = poulsback_wide_mask(&v, &vp, &sc);
    CHECK(rect_is(&r, 2600, 0, 2700, 1080));
    /* the viewport and scissor in stage pixels */
    v.x = 896;
    struct pipe_viewport_state staged;
    poulsback_wide_viewport(&v, &vp, &staged);
    CHECK(staged.translate[0] == vp.translate[0] - 896 && staged.translate[1] == vp.translate[1] &&
          staged.scale[0] == vp.scale[0]);
    struct pipe_scissor_state ss;
    poulsback_wide_scissor(&v, &sc, &ss);
    CHECK(ss.minx == 1704 && ss.maxx == 1804 && !ss.miny && ss.maxy == 1080);
    const struct pipe_scissor_state left = {0, 0, 500, 1080};
    poulsback_wide_scissor(&v, &left, &ss);
    CHECK(!ss.minx && !ss.maxx); /* outside the stage: empty */
    /* the whole drawable outside the stage at 896: the left columns */
    r = (struct sgx535_rect){0, 0, 2944, 1080};
    CHECK(poulsback_wide_outside(&v, &r, out) == 1 && rect_is(&out[0], 0, 0, 896, 1080));
    v.x = 0;
    CHECK(poulsback_wide_outside(&v, &r, out) == 1 && rect_is(&out[0], 2048, 0, 2944, 1080));
    /* a tall drawable's stage in the middle: above, below, and nothing beside a full width */
    CHECK(poulsback_wide_view_init(1024, 3000, &v));
    v.y = 500;
    r = (struct sgx535_rect){0, 0, 1024, 3000};
    CHECK(poulsback_wide_outside(&v, &r, out) == 2 && rect_is(&out[0], 0, 0, 1024, 500) &&
          rect_is(&out[1], 0, 2548, 1024, 3000));
    /* both axes over: a stage in the middle leaves four disjoint parts */
    CHECK(poulsback_wide_view_init(4000, 4000, &v));
    v.x = v.y = 1000;
    r = (struct sgx535_rect){0, 0, 4000, 4000};
    CHECK(poulsback_wide_outside(&v, &r, out) == 4 && rect_is(&out[0], 0, 0, 4000, 1000) &&
          rect_is(&out[1], 0, 3048, 4000, 4000) && rect_is(&out[2], 0, 1000, 1000, 3048) &&
          rect_is(&out[3], 3048, 1000, 4000, 3048));
    r = (struct sgx535_rect){1100, 1100, 1200, 1200};
    CHECK(!poulsback_wide_outside(&v, &r, out));
    /* planes: the one at the origin, else an empty slot, else the next replaced */
    struct poulsback_wide w = {0};
    struct pipe_resource planes[POULSBACK_WIDE_PLANES];
    CHECK(!poulsback_wide_plane_slot(&w, 0, 0));
    for (unsigned i = 0; i < POULSBACK_WIDE_PLANES; i++)
        w.planes[i] = (struct poulsback_wide_plane){.plane = &planes[i], .x = 32u * i};
    CHECK(poulsback_wide_plane_slot(&w, 64, 0) == 2);
    w.next_plane = 3;
    CHECK(poulsback_wide_plane_slot(&w, 999, 0) == 3);
    w.planes[1].plane = NULL;
    CHECK(poulsback_wide_plane_slot(&w, 999, 0) == 1);
    wide_planes();
}
/* The stage on a context: a draw outside it submits the frame and moves it, the next frame loads
 * the drawable's pixels at the new origin and each job's stage goes back to it; a clear of the
 * drawable fills the outside and clears the stage's part. */
static unsigned trim_destroyed;
static void trim_destroy(struct pipe_screen *screen, struct pipe_resource *r)
{
    (void)screen, (void)r;
    trim_destroyed++;
}
/* An unbound drawable keeps its stage and planes while the window system holds it (an FBO pass
 * in between keeps the window's depth); dropped, the context releases them, its pending store
 * sent first. */
static void wide_trim(void)
{
    struct pipe_screen screen = {.resource_destroy = trim_destroy};
    struct pipe_resource window = {.screen = &screen, .format = PIPE_FORMAT_B8G8R8X8_UNORM},
                         stage = window,
                         depth = {.screen = &screen, .format = PIPE_FORMAT_Z24_UNORM_S8_UINT},
                         plane = depth;
    struct poulsback_context c;
    scene(&c, 2048, 1080);
    c.frame = c.frame_cleared = false;
    pipe_reference_init(&window.reference, 2); /* the window system's and the context's */
    pipe_reference_init(&depth.reference, 2);
    pipe_reference_init(&stage.reference, 1);
    pipe_reference_init(&plane.reference, 1);
    c.wide.window = &window, c.wide.stage = &stage, c.wide.depth = &depth;
    c.wide.planes[0].plane = &plane;
    CHECK(poulsback_wide_view_init(2944, 1080, &c.wide.view));
    wide_job_count = trim_destroyed = 0;
    /* bound: kept whatever holds it */
    c.wide.active = true;
    pipe_reference_init(&window.reference, 1);
    poulsback_context_wide_trim(&c);
    CHECK(c.wide.window && !trim_destroyed);
    /* an FBO bound in between: the window system still holds both, all kept */
    c.wide.active = false;
    pipe_reference_init(&window.reference, 2);
    poulsback_context_wide_trim(&c);
    CHECK(c.wide.window && c.wide.stage && c.wide.depth && c.wide.planes[0].plane &&
          !trim_destroyed);
    /* a dropped depth attachment goes with its planes; the window and stage stay */
    pipe_reference_init(&depth.reference, 1);
    poulsback_context_wide_trim(&c);
    CHECK(!c.wide.depth && !c.wide.planes[0].plane && c.wide.window && c.wide.stage &&
          trim_destroyed == 2);
    /* the window dropped (a resize under 2048) with a store pending: refused for room it keeps
     * them, the next trim sends the store and releases the window and stage */
    pipe_reference_init(&window.reference, 1);
    c.wide.pending = true;
    wide_no_room = true;
    wide_job_refusals = 1;
    poulsback_context_wide_trim(&c);
    CHECK(c.wide.window && c.wide.pending && !wide_job_count && trim_destroyed == 2);
    poulsback_context_wide_trim(&c);
    CHECK(!c.wide.window && !c.wide.stage && !c.wide.pending && wide_job_count == 1 &&
          job_is(0, &window, &stage, 0, 0, 0, 0, 2048, 1080) && trim_destroyed == 4);
    wide_no_room = false;
    c.wide = (struct poulsback_wide){0};
    active = NULL;
}
static void wide_context(void)
{
    struct poulsback_context c;
    struct pipe_resource window = {.format = PIPE_FORMAT_B8G8R8X8_UNORM},
                         stage = {.format = PIPE_FORMAT_B8G8R8X8_UNORM};
    scene(&c, 2048, 1080);
    c.frame = c.frame_cleared = false;
    c.wide.window = &window;
    c.wide.stage = &stage;
    CHECK(poulsback_wide_view_init(2944, 1080, &c.wide.view));
    c.wide.active = true;
    wide_job_count = 0;
    wide_no_room = true;
    /* GL's whole window: inside the stage at the origin, nothing moves */
    c.wide.viewport = gl_viewport(0, 0, 2048, 1080, 1080);
    poulsback_context_wide_states(&c);
    CHECK(!poulsback_context_wide_draw(&c, NULL, NULL, 0) && !c.wide.view.x && !wide_job_count);
    CHECK(c.viewport.translate[0] == 1024);
    /* a frame that loads colour into the stage: the drawable's pixels at the origin, once */
    c.scene_target = &stage;
    c.color_load = true;
    CHECK(!poulsback_context_wide_load(&c) && job_is(0, &stage, &window, 0, 0, 0, 0, 2048, 1080));
    CHECK(c.wide.loaded && !poulsback_context_wide_load(&c) && wide_job_count == 1);
    /* its job's stage back at the origin */
    CHECK(!poulsback_context_wide_frame_stored(&c) &&
          job_is(1, &window, &stage, 0, 0, 0, 0, 2048, 1080) && !c.wide.pending);
    /* a store refused for capacity, also after the reclaim, stays pending and named: the frame
     * and the context go on, the next store sends it, nothing loads over it meanwhile */
    wide_job_refusals = 1;
    CHECK(!poulsback_context_wide_frame_stored(&c) && c.wide.pending && c.wide.loaded &&
          wide_job_count == 2 && !strcmp(c.refusal, "wide stage store awaits room") && !c.error);
    CHECK(!poulsback_context_wide_load(&c) && wide_job_count == 2);
    /* a draw outside the stage waits for it: not moved */
    c.scene_target = NULL;
    c.wide.viewport = gl_viewport(2500, 0, 400, 1080, 1080);
    poulsback_context_wide_states(&c);
    wide_job_refusals = 1;
    CHECK(poulsback_context_capacity(poulsback_context_wide_draw(&c, NULL, NULL, 0)) &&
          !c.wide.view.x && c.wide.pending);
    CHECK(!poulsback_context_wide_store(&c) && !c.wide.pending &&
          job_is(2, &window, &stage, 0, 0, 0, 0, 2048, 1080));
    CHECK(!wide_job_refusals);
    c.wide.viewport = gl_viewport(0, 0, 2048, 1080, 1080);
    poulsback_context_wide_states(&c);
    /* the stored stage again in the next frame's jobs' order: renumber from here */
    memmove(&wide_jobs[1], &wide_jobs[2], sizeof(wide_jobs[0]));
    wide_job_count = 2;
    /* a viewport at x = 2500: the stage moves to 896 and the viewport follows it */
    c.wide.viewport = gl_viewport(2500, 0, 400, 1080, 1080);
    poulsback_context_wide_states(&c);
    CHECK(!poulsback_context_wide_draw(&c, NULL, NULL, 0) && c.wide.view.x == 896 &&
          !c.wide.loaded);
    CHECK(c.viewport.translate[0] == 2700 - 896);
    /* gl_FragCoord stays the window's: x from the stage's column 896, y = 1080 - y */
    struct poulsback_fragment_state fs = {.height = 1080};
    poulsback_context_wide_fragment(&c, &fs);
    CHECK(fs.frag_x == 896 && fs.height == 1080);
    c.wide.view.y = 40;
    poulsback_context_wide_fragment(&c, &fs);
    CHECK(fs.height == 1040);
    c.wide.view.y = 0;
    c.scene_target = &stage;
    CHECK(!poulsback_context_wide_load(&c) && job_is(2, &stage, &window, 0, 0, 896, 0, 2048, 1080));
    CHECK(!poulsback_context_wide_frame_stored(&c) &&
          job_is(3, &window, &stage, 896, 0, 0, 0, 2048, 1080));
    /* a frame that began with a whole clear loads nothing */
    c.wide.loaded = false;
    c.color_load = false;
    CHECK(!poulsback_context_wide_load(&c) && wide_job_count == 4);
    c.scene_target = NULL;
    /* a clear of the whole drawable: the 2D core fills the columns left of the stage, the stage
     * takes the rest as its whole clear */
    const union pipe_color_union red = {.f = {1, 0, 0, 1}};
    struct pipe_scissor_state inner;
    bool empty;
    CHECK(!poulsback_context_wide_clear(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, NULL, &red,
                                        1.0, 0, &inner, &empty) &&
          !empty && wide_job_count == 4);
    CHECK(!inner.minx && !inner.miny && inner.maxx == 2048 && inner.maxy == 1080);
    /* the stage's part refused: the plan goes, nothing outside the stage is filled */
    CHECK(poulsback_context_wide_clear_commit(&c, -ENOSPC) == -ENOSPC && wide_job_count == 4 &&
          !c.wide.plan.planned);
    CHECK(!poulsback_context_wide_clear(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, NULL, &red,
                                        1.0, 0, &inner, &empty) &&
          !empty && wide_job_count == 4);
    /* the stage's part done: the fills go after it, one job; refused for room they are pending
     * whole and sent by the next store */
    wide_job_refusals = 1;
    CHECK(!poulsback_context_wide_clear_commit(&c, 0) && wide_job_count == 4 &&
          c.wide.fill.fills == 1 && !strcmp(c.refusal, "wide clear fill awaits room"));
    CHECK(!poulsback_context_wide_store(&c) && !c.wide.fill.fills &&
          fill_is(4, &window, 0, 0, 0, 896, 1080, 0xffff0000u) && wide_job_count == 5);
    /* a clear while earlier fills still find no room is refused before it changes anything */
    c.wide.fill = wide_jobs[4].copy;
    wide_job_refusals = 1;
    CHECK(poulsback_context_wide_clear(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, NULL, &red, 1.0,
                                       0, &inner, &empty) == -ENOSPC &&
          !c.wide.plan.planned && c.wide.view.x == 896 && wide_job_count == 5);
    c.wide.fill.fills = 0;
    /* a scissored clear that fits a stage moves the stage over it and fills nothing */
    const struct pipe_scissor_state left = {10, 10, 110, 110};
    CHECK(!poulsback_context_wide_clear(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, &left, &red,
                                        1.0, 0, &inner, &empty) &&
          !empty && !c.wide.view.x && wide_job_count == 5);
    CHECK(inner.minx == 10 && inner.maxx == 110);
    /* a masked colour clear across the stage, or a part depth clear across it, is refused whole */
    CHECK(poulsback_context_wide_clear(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_R, 0xff, NULL, &red, 1.0, 0,
                                       &inner, &empty) == -EOPNOTSUPP &&
          wide_job_count == 5);
    const struct pipe_scissor_state across = {0, 0, 2944, 500};
    CHECK(poulsback_context_wide_clear(&c, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, PIPE_MASK_RGBA,
                                       0xff, &across, &red, 1.0, 0, &inner,
                                       &empty) == -EOPNOTSUPP &&
          wide_job_count == 5);
    c.wide = (struct poulsback_wide){0};
    wide_no_room = false;
    active = NULL;
}
/* The depth plane of another origin finds no memory, or is no target: the draw is refused and the
 * stage stays, with the viewport, the scissor and the plane of its place, so a later draw there is
 * right and one elsewhere tries again. */
static struct pipe_resource *wide_plane; /* what resource_create gives */
static unsigned planes_asked;
static struct pipe_resource *plane_create(struct pipe_screen *screen, const struct pipe_resource *t)
{
    (void)screen;
    CHECK(t->format == PIPE_FORMAT_Z24_UNORM_S8_UINT && t->width0 == 2048 && t->height0 == 1080);
    planes_asked++;
    return wide_plane;
}
static void wide_no_plane(void)
{
    struct pipe_screen screen = {.resource_create = plane_create, .resource_destroy = trim_destroy};
    struct pipe_resource window = {.format = PIPE_FORMAT_B8G8R8X8_UNORM}, stage = window,
                         depth = {.format = PIPE_FORMAT_Z24_UNORM_S8_UINT}, plane = depth,
                         foreign = {.screen = &screen, .format = PIPE_FORMAT_Z16_UNORM};
    const struct pipe_scissor_state there = {2600, 0, 2700, 1080};
    struct poulsback_context c;
    scene(&c, 2048, 1080);
    c.frame = c.frame_cleared = false;
    c.base.screen = &screen;
    c.fb.zsbuf = (struct pipe_surface){.format = depth.format, .texture = &plane};
    c.wide.window = &window, c.wide.stage = &stage, c.wide.depth = &depth;
    CHECK(poulsback_wide_view_init(2944, 1080, &c.wide.view));
    c.wide.active = c.wide.depth_bound = true;
    wide_job_count = trim_destroyed = 0;
    c.wide.viewport = gl_viewport(2500, 0, 400, 1080, 1080);
    c.wide.scissor = there;
    /* four origins have planes and the bound one is the next to be replaced; or there is room */
    for (unsigned full = 0; full < 2; full++) {
        for (unsigned i = 0; i < POULSBACK_WIDE_PLANES; i++)
            c.wide.planes[i] =
                (struct poulsback_wide_plane){.plane = full || !i ? &plane : NULL, .y = 32u * i};
        c.wide.planes[0].z_drawn = (struct sgx535_rect){0, 0, 64, 64};
        const struct poulsback_wide_plane was = c.wide.planes[0];
        for (unsigned made = 0; made < 2; made++) {
            pipe_reference_init(&foreign.reference, 1);
            wide_plane = made ? &foreign : NULL;
            planes_asked = 0;
            poulsback_context_wide_states(&c);
            CHECK(poulsback_context_wide_draw(&c, NULL, NULL, 0) ==
                  (full || made ? -EOPNOTSUPP : -ENOMEM));
            CHECK(planes_asked == !full && trim_destroyed == (full ? 1u : made));
            CHECK(!c.wide.view.x && !c.wide.view.y && !c.wide.plane && !c.wide.next_plane);
            CHECK(!memcmp(&c.wide.planes[0], &was, sizeof(was)) && c.wide.planes[1].y == 32 &&
                  !c.wide.planes[1].plane == !full && !c.wide.z_lost.x1);
            CHECK(c.fb.zsbuf.texture == &plane && c.viewport.translate[0] == 2700);
            CHECK(c.scissor.minx == 2048 && c.scissor.maxx == 2048);
        }
    }
    c.wide.viewport = gl_viewport(0, 0, 2048, 1080, 1080);
    poulsback_context_wide_states(&c);
    CHECK(!poulsback_context_wide_draw(&c, NULL, NULL, 0) && !planes_asked &&
          c.viewport.translate[0] == 1024);
    /* without the depth the stage needs no plane */
    c.wide.depth_bound = false;
    c.wide.viewport = gl_viewport(2500, 0, 400, 1080, 1080);
    poulsback_context_wide_states(&c);
    CHECK(!poulsback_context_wide_draw(&c, NULL, NULL, 0) && c.wide.view.x == 896 &&
          c.viewport.translate[0] == 2700 - 896 && c.scissor.minx == 1704);
    CHECK(!planes_asked && !wide_job_count);
    c.wide = (struct poulsback_wide){0};
    active = NULL;
}
/* The frame's use through the context's own paths, on the actual frame writer
 * (docs/internals/mesa/frames.md#region-frames, #z-free-frames): mask_draw appends the context's objects to
 * it, and a GPU draw goes in as the context's does, with draw_prepare's cover and the viewport
 * words its fragment state carries (the load draw's form: a passthrough program and a fragment
 * that uses no depth or stencil). */
static struct poulsback_frame_bo use_bo[6]; /* PDS, stream, background code and object, VBO, IBO */
static struct sgx535_vertex_code use_code;
static struct poulsback_frame_gpu_program use_program;
static struct poulsback_fragment *use_fragment;
static void use_writer(bool on)
{
    static const uint32_t classes[6] = {POULSBACK_BO_CLASS_PDS,     POULSBACK_BO_CLASS_GENERAL,
                                        POULSBACK_BO_CLASS_CODE,    POULSBACK_BO_CLASS_PARAMETER,
                                        POULSBACK_BO_CLASS_GENERAL, POULSBACK_BO_CLASS_GENERAL};
    static const uint64_t bytes[6] = {
        POULSBACK_FRAME_PDS_BYTES, POULSBACK_FRAME_VERTEX_BYTES, 4096, 4096, 4096, 4096};
    const struct poulsback_frame_bo_ops ops = {NULL, capacity_alloc, capacity_free, capacity_idle};
    if (!on) {
        poulsback_fragment_destroy(use_fragment);
        poulsback_frame_writer_destroy(capacity_writer);
        capacity_writer = NULL;
        for (unsigned i = 0; i < ARRAY_SIZE(use_bo); i++)
            capacity_free(NULL, &use_bo[i]);
        return;
    }
    memcpy(capacity_va, capacity_first, sizeof(capacity_first));
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &capacity_writer));
    for (unsigned i = 0; i < ARRAY_SIZE(use_bo); i++)
        CHECK(!capacity_alloc(NULL, classes[i], bytes[i], &use_bo[i]));
    CHECK(sgx535_vertex_passthrough(SGX_USE_SGX535, 6, &use_code) == SGX535_VERTEX_OK);
    use_program = (struct poulsback_frame_gpu_program){321, use_code.words,
                                                       use_code.instruction_count, use_code.temps};
    CHECK((use_fragment = poulsback_fragment_create_load(SGX_USE_SGX535)));
}
/* A new frame of the writer, nothing used. */
static void use_frame(void)
{
    poulsback_frame_begin(capacity_writer, &use_bo[0], &use_bo[1], &use_bo[2], &use_bo[3]);
    *poulsback_frame_use(capacity_writer) = (struct poulsback_frame_use){0};
}
/* One GPU draw as the context appends it: draw_prepare's objects, then the draw. */
static void gpu_draw(struct poulsback_context *c, bool scissor)
{
    static const uint32_t constants[1] = {0};
    struct poulsback_fragment_texture texture = {
        .words = {{0x11u, 0x22u, 0x33u}}, .width = 256, .height = 256, .handle = use_bo[4].handle};
    uint32_t words[6];
    const struct poulsback_fragment_state state = {
        .height = c->fb.height,
        .isp = {.front_ccw = 1, .colormask = 15},
        .key = {.colormask = 15},
        .texture = {&texture},
        .viewport = poulsback_context_draw_viewport(c, 0, words)};
    const char *refusal = NULL;
    const struct poulsback_frame_fragment *fragment =
        poulsback_fragment_draw(use_fragment, &state, &refusal);
    struct poulsback_object_plan objects = stale_plan();
    struct poulsback_frame_shape shape;
    capacity_shape(&shape);
    CHECK(fragment && !poulsback_context_objects_draw_prepare(c, false, scissor, false, &objects));
    const struct poulsback_frame_gpu_draw draw = {
        .program = &use_program,
        .fragment = fragment,
        .constants = constants,
        .constant_count = 1,
        .count = 6,
        .element_count = 2,
        .element = {{use_bo[4].handle, use_bo[4].gpu_va, 4, 24},
                    {use_bo[4].handle, use_bo[4].gpu_va + 16, 2, 24}},
        .index_handle = use_bo[5].handle,
        .index_address = use_bo[5].gpu_va,
        .tc_count = 1,
        .tc = {2},
        .cover = &objects.cover};
    const struct poulsback_frame_prepare foreground = {.shape = &shape, .gpu = &draw};
    CHECK(!emit_objects(c, &objects, &foreground));
    CHECK(!poulsback_frame_draw_gpu(capacity_writer, &shape, &draw));
}
/* The partial-update damage bounds poulsback_resource_damage reports (--wrap), for any target. */
static bool damaged;
static struct pipe_scissor_state damage_bounds;
bool __wrap_poulsback_resource_damage(const struct pipe_resource *r,
                                      struct pipe_scissor_state *out);
bool __wrap_poulsback_resource_damage(const struct pipe_resource *r, struct pipe_scissor_state *out)
{
    (void)r;
    if (damaged)
        *out = damage_bounds;
    return damaged;
}
/* A wide window's damage bounds (EGL_KHR_partial_update) in the stage's pixels: a frame on the
 * stage is a region as on the window itself. */
static void wide_damage(void)
{
    struct poulsback_context c;
    struct pipe_resource window = {.bind = PIPE_BIND_DISPLAY_TARGET};
    struct pipe_scissor_state out;
    scene(&c, 2048, 1080);
    c.wide.window = &window;
    CHECK(poulsback_wide_view_init(2944, 1080, &c.wide.view));
    c.wide.view.x = 896;
    c.wide.active = damaged = true;
    damage_bounds = (struct pipe_scissor_state){2600, 100, 2700, 200};
    CHECK(poulsback_context_damage(&c, &out) && out.minx == 1704 && out.maxx == 1804 &&
          out.miny == 100 && out.maxy == 200);
    /* bounds left of the stage: none of its pixels changes */
    damage_bounds = (struct pipe_scissor_state){0, 0, 500, 1080};
    CHECK(poulsback_context_damage(&c, &out) && !out.minx && !out.maxx);
    damaged = false;
    c.wide = (struct poulsback_wide){0};
    active = NULL;
}
/* The declines frame_region counts (--wrap): how many, and the last one's reason. */
static unsigned declines;
/* the mask counters (poulsback_metrics_mask): changes, objects and covered pixels */
static unsigned mask_changes, mask_objects;
static uint64_t mask_pixels;
void __wrap_poulsback_metrics_mask(uint32_t changes, uint32_t objects, uint64_t pixels);
void __wrap_poulsback_metrics_mask(uint32_t changes, uint32_t objects, uint64_t pixels)
{
    mask_changes += changes, mask_objects += objects, mask_pixels += pixels;
}
static enum poulsback_metrics_region_decline declined;
void __wrap_poulsback_metrics_region_declined(enum poulsback_metrics_region_decline why);
void __wrap_poulsback_metrics_region_declined(enum poulsback_metrics_region_decline why)
{
    declines++;
    declined = why;
}
/* The frame's box and the region in whole tiles it rounds out to: its far corner, and its
 * first tile from REGION_X, REGION_Y (the writer renders it from the target's origin). */
static void region_scene(struct poulsback_context *c)
{
    scene(c, 256, 256);
    c->color_load = c->no_depth_load = true;
    use_frame();
}
static uint32_t region_origin[2];
static bool region_is(struct poulsback_context *c, const struct poulsback_ws_target *in,
                      uint32_t width, uint32_t height)
{
    struct poulsback_ws_target place = in ? *in : (struct poulsback_ws_target){0};
    frame_region(c, poulsback_frame_use(capacity_writer), &place);
    region_origin[0] = place.region_x, region_origin[1] = place.region_y;
    return place.region_x + place.region_width == width &&
           place.region_y + place.region_height == height;
}
/* region_is (the far corner), the region's top-left pixel (X, Y) too */
static bool region_at(struct poulsback_context *c, uint32_t x, uint32_t y, uint32_t width,
                      uint32_t height)
{
    return region_is(c, NULL, width, height) && region_origin[0] == x && region_origin[1] == y;
}
static void region_box(void)
{
    struct poulsback_context c;
    const union pipe_color_union colour = {.f = {.25f, .5f, .75f, 1}};
    const struct poulsback_frame_use *use = poulsback_frame_use(capacity_writer);
    /* nothing drawn: no region, and no decline (nothing smaller than the target to decline) */
    declines = 0;
    region_scene(&c);
    CHECK(region_is(&c, NULL, 0, 0) && !declines);
    /* Quake's warp: the top 128 rows and left 128 columns (GL y 128 of a y-down target) */
    viewport(&c, 0, 128, 128, 128, false);
    gpu_draw(&c, false);
    CHECK(region_is(&c, NULL, 128, 128) && !use->whole);
    /* the box is viewport ∩ scissor, what the mask cuts to; rounded up to whole tiles */
    region_scene(&c);
    viewport(&c, 0, 128, 128, 128, false);
    c.scissor = (struct pipe_scissor_state){0, 0, 64, 40};
    gpu_draw(&c, true);
    CHECK(region_is(&c, NULL, 64, 48));
    /* the scissor only when enabled */
    gpu_draw(&c, false);
    CHECK(region_is(&c, NULL, 128, 128));
    region_scene(&c);
    viewport(&c, 0, 156, 100, 100, false);
    gpu_draw(&c, false);
    CHECK(region_is(&c, NULL, 112, 112));
    /* a box reaching the target's last tile on one axis keeps the other axis's cut */
    region_scene(&c);
    viewport(&c, 0, 200, 250, 56, false);
    gpu_draw(&c, false);
    CHECK(region_is(&c, NULL, 256, 64));
    /* the window's default viewport has no MTE words of its own: a smaller frame state would
     * replace it, so even scissored into the corner the frame stays whole */
    region_scene(&c);
    viewport(&c, 0, 0, 256, 256, false);
    c.scissor = (struct pipe_scissor_state){0, 0, 64, 64};
    gpu_draw(&c, true);
    declines = 0;
    CHECK(use->whole && region_is(&c, NULL, 0, 0) && !declines);
    /* A window back buffer with a damage region: a draw names its cover even under the default
     * viewport, and the frame keeps to the damage bounds (docs/internals/mesa/frames.md#region-frames). */
    {
        struct pipe_resource window = {.target = PIPE_TEXTURE_2D,
                                       .width0 = 256,
                                       .height0 = 256,
                                       .bind = PIPE_BIND_DISPLAY_TARGET};
        damaged = true;
        damage_bounds = (struct pipe_scissor_state){0, 0, 64, 64};
        region_scene(&c);
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] =
            (struct pipe_surface){.texture = &window, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
        viewport(&c, 0, 0, 256, 256, false);
        c.scissor = (struct pipe_scissor_state){0, 0, 64, 64};
        gpu_draw(&c, true);
        CHECK(!use->whole && region_is(&c, NULL, 64, 64));
        /* an unscissored whole-window draw keeps to the bounds, rounded out to whole tiles */
        damage_bounds = (struct pipe_scissor_state){10, 20, 50, 40};
        region_scene(&c);
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] =
            (struct pipe_surface){.texture = &window, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
        viewport(&c, 0, 0, 256, 256, false);
        gpu_draw(&c, false);
        CHECK(region_at(&c, 0, 16, 64, 48));
        /* damage away from the top left: the region starts at its first whole tile */
        damage_bounds = (struct pipe_scissor_state){130, 70, 200, 100};
        region_scene(&c);
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] =
            (struct pipe_surface){.texture = &window, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
        viewport(&c, 0, 0, 256, 256, false);
        gpu_draw(&c, false);
        CHECK(region_at(&c, 128, 64, 208, 112));
        /* draws outside the bounds: nothing in them, the frame stays whole */
        damage_bounds = (struct pipe_scissor_state){200, 10, 250, 40};
        region_scene(&c);
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] =
            (struct pipe_surface){.texture = &window, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
        viewport(&c, 0, 128, 128, 128, false);
        gpu_draw(&c, false);
        CHECK(region_is(&c, NULL, 0, 0));
        /* bounds reaching the last tile on both axes gain nothing: no damage, the default
         * viewport has no words of its own and the use is whole */
        damage_bounds = (struct pipe_scissor_state){0, 0, 256, 256};
        region_scene(&c);
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] =
            (struct pipe_surface){.texture = &window, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
        viewport(&c, 0, 0, 256, 256, false);
        gpu_draw(&c, false);
        CHECK(use->whole && region_is(&c, NULL, 0, 0));
        /* bounds reaching the far corner from a later first tile (a depthless window): the region
         * from that tile to the corner */
        damage_bounds = (struct pipe_scissor_state){128, 0, 256, 256};
        region_scene(&c);
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] =
            (struct pipe_surface){.texture = &window, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
        viewport(&c, 0, 0, 256, 256, false);
        gpu_draw(&c, false);
        CHECK(!use->whole && region_at(&c, 128, 0, 256, 256));
        /* a whole use stays whole under damage: a draw without a cover (the load draw of a
         * refused sampled background, a CPU draw) spans the target, so no region */
        damage_bounds = (struct pipe_scissor_state){0, 0, 64, 64};
        region_scene(&c);
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] =
            (struct pipe_surface){.texture = &window, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
        viewport(&c, 0, 0, 256, 256, false);
        c.scissor = (struct pipe_scissor_state){0, 0, 64, 64};
        gpu_draw(&c, true);
        poulsback_frame_use(capacity_writer)->whole = true;
        CHECK(region_is(&c, NULL, 0, 0));
        damaged = false;
    }
    /* a bottom-up viewport (an FBO's) has its own words: its box counts */
    region_scene(&c);
    viewport(&c, 0, 0, 64, 64, true);
    gpu_draw(&c, false);
    CHECK(region_is(&c, NULL, 64, 64));
    /* a partial clear adds its scissor box to the draws' */
    region_scene(&c);
    const struct pipe_scissor_state strip = {150, 10, 200, 40};
    CHECK(!clear_object(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, &strip, &colour, 1, 0));
    CHECK(region_at(&c, 144, 0, 208, 48));
    viewport(&c, 0, 128, 128, 128, false);
    gpu_draw(&c, false);
    CHECK(region_at(&c, 0, 0, 208, 128));
    /* a box away from the origin starts at its first whole tile: GL (160, 100) 64 x 64 is
     * target columns 160..224, rows 92..156 */
    region_scene(&c);
    viewport(&c, 160, 100, 64, 64, false);
    gpu_draw(&c, false);
    CHECK(region_at(&c, 160, 80, 224, 160));
    /* The ISP clamps a vertex outside frame pixels -1024..3071 without its varyings: the
     * damage box 1380,208 134 x 151 on a 1600 x 768 compositor output, whose surface quad
     * spans the target, renders from the origin (the writer's frame), so its left vertices stay
     * at 0, not -1376, while only the tiles from 1376,208 render */
    scene(&c, 1600, 768);
    c.color_load = c.no_depth_load = true;
    use_frame();
    viewport(&c, 0, 0, 1600, 768, true);
    c.scissor = (struct pipe_scissor_state){1380, 208, 1514, 359};
    gpu_draw(&c, true);
    CHECK(region_at(&c, 1376, 208, 1520, 368));
    /* a viewport reaching 200 pixels past the target's left edge (a surface partly off it):
     * its vertices at -200 stay inside the ISP's range */
    scene(&c, 1600, 768);
    c.color_load = c.no_depth_load = true;
    use_frame();
    viewport(&c, 0, 0, 1800, 768, true);
    c.viewport.translate[0] -= 200.0f;
    c.scissor = (struct pipe_scissor_state){1380, 208, 1514, 359};
    gpu_draw(&c, true);
    CHECK(region_at(&c, 1376, 208, 1520, 368));
    /* draw-mask objects set the ISP's mask alone (the cut's first clears it over the whole
     * target): a later draw shows only inside its own cover, so they add none */
    region_scene(&c);
    viewport(&c, 0, 128, 128, 128, false);
    CHECK(!draw_mask(&c, false) && c.mask_cut && !full_mask(&c) && !c.mask_cut);
    CHECK(region_is(&c, NULL, 0, 0) && !use->whole && poulsback_frame_draws(capacity_writer) == 3);
    /* whole objects that write: a clear without a scissor, the stencil's set-up */
    region_scene(&c);
    CHECK(!clear_object(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, NULL, &colour, 1, 0));
    CHECK(region_is(&c, NULL, 0, 0));
    region_scene(&c);
    CHECK(!stencil_object(&c) && region_is(&c, NULL, 0, 0));
    /* What else keeps the frame whole: a frame that did not begin from the target's colour, a
     * depth or stencil to keep, a window depth that is not ephemeral, a mixed framebuffer,
     * samples, and a target that is not the stride image at its base. */
    struct pipe_resource zs = {.target = PIPE_TEXTURE_2D, .width0 = 256, .height0 = 256};
    /* each is counted by its reason (poulsback_metrics_region_declined) */
    static const enum poulsback_metrics_region_decline why[9] = {
        POULSBACK_REGION_DECLINE_COLOUR,  POULSBACK_REGION_DECLINE_ZS_LOAD,
        POULSBACK_REGION_DECLINE_ZS_LOAD, POULSBACK_REGION_DECLINE_MIXED,
        POULSBACK_REGION_DECLINE_MSAA,    POULSBACK_REGION_DECLINE_TWIDDLED,
        POULSBACK_REGION_DECLINE_OFFSET,  POULSBACK_REGION_DECLINE_PITCH,
        POULSBACK_REGION_DECLINE_FORMAT};
    for (unsigned k = 0; k < 9; k++) {
        /* a colour of a render form (its format the surface's) and a depth wider than the frame */
        struct pipe_resource big = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                    .width0 = 512,
                                    .height0 = 256};
        struct poulsback_ws_target place = {0};
        region_scene(&c);
        viewport(&c, 0, 128, 128, 128, false);
        gpu_draw(&c, false);
        CHECK(region_is(&c, NULL, 128, 128));
        if (k == 0)
            c.color_load = false;
        /* depth to keep needs a depth attachment: without one nothing loads (below) */
        if (k == 1 || k == 2)
            c.scene_depth_target = &zs;
        if (k == 1)
            c.frame_zs_entry_valid = POULSBACK_ZS_VALID_DEPTH;
        if (k == 2)
            c.no_depth_load = false;
        if (k == 3) {
            c.fb.nr_cbufs = 1;
            c.fb.cbufs[0] =
                (struct pipe_surface){.texture = &big, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
            c.fb.zsbuf =
                (struct pipe_surface){.texture = &big, .format = PIPE_FORMAT_Z24_UNORM_S8_UINT};
            CHECK(poulsback_surface_mixed(&c.fb) == POULSBACK_MIXED_AXES);
        }
        if (k == 4)
            c.fb.samples = 2;
        place.twiddled = k == 5;
        place.offset = k == 6 ? 4096 : 0;
        place.mixed_pitch = k == 7;
        place.format = k == 8 ? POULSBACK_FRAME_TARGET_R5G6B5 : 0;
        declines = 0;
        CHECK(region_is(&c, &place, 0, 0) && declines == 1 && declined == why[k]);
        c.scene_depth_target = NULL;
        memset(&c.fb.cbufs[0], 0, sizeof(c.fb.cbufs[0]));
        memset(&c.fb.zsbuf, 0, sizeof(c.fb.zsbuf));
    }
    /* a part with a depth attachment that ends Z-free, the target's last rows and a box in the
     * last partial tile of a side of 250 pixels start at their first whole tile too */
    {
        struct poulsback_ws_target place = {.zfree = true};
        region_scene(&c);
        viewport(&c, 160, 100, 64, 64, false);
        gpu_draw(&c, false);
        c.scene_depth_target = &zs;
        CHECK(region_at(&c, 160, 80, 224, 160));
        frame_region(&c, poulsback_frame_use(capacity_writer), &place);
        CHECK(place.region_x == 160 && place.region_y == 80 && place.region_width == 64);
        c.scene_depth_target = NULL;
        region_scene(&c);
        viewport(&c, 160, 0, 64, 64, false);
        gpu_draw(&c, false);
        CHECK(region_at(&c, 160, 192, 224, 256));
        scene(&c, 250, 256);
        c.color_load = c.no_depth_load = true;
        use_frame();
        viewport(&c, 245, 100, 5, 20, false);
        gpu_draw(&c, false);
        CHECK(region_at(&c, 240, 128, 250, 160));
    }
    /* A box to the target's far corner from past the origin, as a compositor's right or bottom
     * half: without a depth attachment it is a region from its first whole tile (the writer
     * renders the whole frame from a later first tile), and it meets the conditions like any
     * other. From the origin (a first pixel inside the first tile included), or with a depth
     * attachment, Z-free or not (that frame renders every tile from the origin), it stays whole,
     * nothing declined. */
    {
        const struct poulsback_ws_target place = {.zfree = true};
        region_scene(&c);
        viewport(&c, 128, 0, 128, 256, false);
        gpu_draw(&c, false);
        declines = 0;
        CHECK(!use->whole && region_at(&c, 128, 0, 256, 256) && !declines);
        c.color_load = false;
        CHECK(region_is(&c, NULL, 0, 0) && declines == 1 &&
              declined == POULSBACK_REGION_DECLINE_COLOUR);
        region_scene(&c);
        viewport(&c, 0, 0, 256, 100, false);
        gpu_draw(&c, false);
        CHECK(region_at(&c, 0, 144, 256, 256));
        c.scene_depth_target = &zs;
        declines = 0;
        CHECK(region_is(&c, NULL, 0, 0) && region_is(&c, &place, 0, 0) && !declines);
        c.scene_depth_target = NULL;
        region_scene(&c);
        viewport(&c, 0, 0, 256, 256, true);
        c.scissor = (struct pipe_scissor_state){5, 3, 256, 256};
        gpu_draw(&c, true);
        declines = 0;
        CHECK(!use->whole && region_is(&c, NULL, 0, 0) && !declines);
    }
    /* a part without a depth attachment loads no depth or stencil, whatever the flags, into a
     * window's colour or an FBO's (docs/internals/mesa/frames.md#region-frames) */
    {
        struct pipe_resource flat = {.target = PIPE_TEXTURE_2D,
                                     .width0 = 256,
                                     .height0 = 256,
                                     .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET};
        region_scene(&c);
        c.no_depth_load = false;
        c.frame_zs_entry_valid = POULSBACK_ZS_VALID_DEPTH;
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] =
            (struct pipe_surface){.texture = &flat, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
        viewport(&c, 0, 128, 128, 128, false);
        gpu_draw(&c, false);
        CHECK(!c.scene_depth_target && region_is(&c, NULL, 128, 128));
        flat.bind = PIPE_BIND_RENDER_TARGET;
        declines = 0;
        CHECK(region_is(&c, NULL, 128, 128) && !declines);
        memset(&c.fb.cbufs[0], 0, sizeof(c.fb.cbufs[0]));
    }
    /* a part that asks to end Z-free needs no load whatever its entry (Quake's warp after a
     * swap, a valid entry): it asks for its region; the engine takes it only for a job that loads
     * no depth or stencil */
    const struct poulsback_ws_target zfree = {.zfree = true};
    struct pipe_resource window = {.target = PIPE_TEXTURE_2D,
                                   .width0 = 256,
                                   .height0 = 256,
                                   .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET};
    region_scene(&c);
    c.fb.nr_cbufs = 1;
    c.fb.cbufs[0] = (struct pipe_surface){.texture = &window, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
    viewport(&c, 0, 128, 128, 128, false);
    gpu_draw(&c, false);
    c.frame_zs_entry_valid = POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL;
    c.no_depth_load = false;
    c.scene_depth_target = &zs;
    CHECK(region_is(&c, &zfree, 128, 128) && region_is(&c, NULL, 0, 0));
    /* an FBO's colour (a renderbuffer, an NPOT stride texture) with a depth attachment never
     * takes a region, Z-free or not: its depth would need a load */
    struct pipe_resource renderbuffer = window, npot = window, imported = window;
    renderbuffer.bind = PIPE_BIND_RENDER_TARGET;
    npot.width0 = 300, npot.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    c.fb.cbufs[0].texture = &renderbuffer;
    declines = 0;
    CHECK(region_is(&c, &zfree, 0, 0) && declines == 1 &&
          declined == POULSBACK_REGION_DECLINE_ZS_LOAD);
    c.fb.cbufs[0].texture = &npot;
    CHECK(region_is(&c, &zfree, 0, 0));
    /* Without one it loads nothing and takes its region, whatever the entry's flags: a
     * renderbuffer, a stride texture, an imported dma-buf (what the DRI frontend gives one:
     * RENDER_TARGET | SAMPLER_VIEW, no SHARED or SCANOUT), as a compositor renders into. */
    c.scene_depth_target = NULL;
    imported.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    const struct pipe_resource *fbo[3] = {&renderbuffer, &npot, &imported};
    for (unsigned i = 0; i < 3; i++) {
        c.fb.cbufs[0].texture = (struct pipe_resource *)fbo[i];
        CHECK(region_is(&c, NULL, 128, 128) && region_is(&c, &zfree, 128, 128));
    }
    /* still not when it did not begin from the target's colour */
    c.color_load = false;
    CHECK(region_is(&c, NULL, 0, 0));
    c.fb.cbufs[0].texture = &window;
    CHECK(region_is(&c, &zfree, 0, 0));
    memset(&c.fb.cbufs[0], 0, sizeof(c.fb.cbufs[0]));
}
/* Whether a part uses depth or stencil (docs/internals/mesa/frames.md#z-free-frames), from the words the
 * context's own paths append, for the rest of the part: draw-mask objects, a colour clear and a
 * draw without a depth or stencil test do not, a stencil set-up object or a depth or stencil
 * clear does. */
static void zfree_scene(struct poulsback_context *c, struct pipe_resource *colour,
                        struct pipe_resource *zs)
{
    scene(c, 256, 256);
    c->fb.nr_cbufs = 1;
    c->fb.cbufs[0] = (struct pipe_surface){.texture = colour, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
    c->fb.zsbuf = (struct pipe_surface){.texture = zs, .format = PIPE_FORMAT_Z24_UNORM_S8_UINT};
    c->scene_depth_target = zs;
    use_frame();
}
static void zfree_use(void)
{
    struct pipe_resource colour = {.target = PIPE_TEXTURE_2D, .width0 = 256, .height0 = 256};
    struct pipe_resource zs = colour;
    const union pipe_color_union value = {.f = {.25f, .5f, .75f, 1}};
    const struct pipe_scissor_state strip = {150, 10, 200, 40};
    const struct poulsback_frame_use *use = poulsback_frame_use(capacity_writer);
    struct poulsback_context c;
    zfree_scene(&c, &colour, &zs);
    viewport(&c, 0, 128, 128, 128, false);
    CHECK(!draw_mask(&c, false) && c.mask_cut && !full_mask(&c));
    CHECK(!clear_object(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, &strip, &value, 1, 0));
    gpu_draw(&c, false);
    CHECK(!use->zs);
    /* a depth clear after them: used for the rest of the part, whatever comes next */
    CHECK(!clear_object(&c, PIPE_CLEAR_DEPTH, 0, 0, &strip, NULL, .5, 0));
    CHECK(use->zs);
    CHECK(!clear_object(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, &strip, &value, 1, 0));
    CHECK(!draw_mask(&c, false) && use->zs);
    zfree_scene(&c, &colour, &zs);
    CHECK(!stencil_object(&c) && use->zs);
    zfree_scene(&c, &colour, &zs);
    CHECK(!clear_object(&c, PIPE_CLEAR_STENCIL, 0, 0xff, &strip, NULL, 1, 3));
    CHECK(use->zs);
}
/* A part that used no depth or stencil asks to end Z-free at its flush, but not a split, a part
 * that used them, or a target that is not the window's own single-sampled form: no attachment, a
 * slice, samples, a fanout, a depth mip, depth only. */
static void zfree_ask(void)
{
    struct pipe_resource colour = {.target = PIPE_TEXTURE_2D, .width0 = 256, .height0 = 256};
    struct pipe_resource zs = colour;
    const struct poulsback_frame_use unused = {0}, used = {.zs = true};
    struct poulsback_context c;
    zfree_scene(&c, &colour, &zs);
    CHECK(frame_zfree(&c, &unused, false) && !frame_zfree(&c, &unused, true));
    CHECK(!frame_zfree(&c, &used, false));
    for (unsigned k = 0; k < 6; k++) {
        zfree_scene(&c, &colour, &zs);
        if (k == 0)
            c.scene_depth_target = NULL;
        if (k == 1)
            c.slice = (void *)&c;
        if (k == 2)
            c.fb.samples = 2;
        if (k == 3)
            c.fanout.nr_cbufs = 2;
        if (k == 4)
            c.depth_mip.canonical = &zs;
        if (k == 5)
            c.fb.nr_cbufs = 0;
        CHECK(!frame_zfree(&c, &unused, false));
    }
}
/* A job's first cut without a mask scratch (an allocation refused now, a kept job
 * waiting) ends a job holding draws before the cut, once, so those draws render; the cut is
 * planned again in the next job (which the kernel refuses if it can split and still has no
 * scratch). The guard lasts one operation. A cut job keeps POULSBACK_ENGINE_MASK_BOS SUBMIT places
 * (the scratch's) in every reservation, so a full frame ends before its scratch's
 * place is gone. Controls: a ready scratch, and an empty job, cut at once; an uncut job keeps none. */
static void mask_none(void)
{
    struct poulsback_context c;
    scene(&c, 256, 256);
    viewport(&c, 0, 0, 256, 256, false);
    mask_scratch_calls = 0;
    mask_scratch_result = POULSBACK_ENGINE_MASK_NONE;
    render_draws = 3;
    viewport(&c, 50, 50, 100, 100, false);
    CHECK(draw_mask(&c, false) == POULSBACK_PREPARE_NO_FIT);
    CHECK(!calls && !c.job_mask_cut && !c.mask_cut && c.mask_cut_ended && !c.error &&
          !fatal_calls && mask_scratch_calls == 1);
    render_draws = 0; /* batch_continue flushed the job */
    CHECK(!draw_mask(&c, false) && calls == 2 && c.job_mask_cut && c.mask_cut &&
          !c.mask_cut_ended && mask_scratch_calls == 2);
    pixels(&c, mask, 50, 106, 150, 206);
    /* the retry ends nothing again even when its job already holds a draw */
    scene(&c, 256, 256);
    viewport(&c, 50, 50, 100, 100, false);
    render_draws = 3;
    CHECK(draw_mask(&c, false) == POULSBACK_PREPARE_NO_FIT && c.mask_cut_ended);
    CHECK(!draw_mask(&c, false) && calls == 2 && c.job_mask_cut && !c.mask_cut_ended);
    /* an empty job cuts at once */
    scene(&c, 256, 256);
    viewport(&c, 50, 50, 100, 100, false);
    render_draws = 0;
    CHECK(!draw_mask(&c, false) && calls == 2 && c.job_mask_cut && !c.mask_cut_ended);
    /* a ready scratch cuts at once in a job holding draws */
    scene(&c, 256, 256);
    viewport(&c, 50, 50, 100, 100, false);
    mask_scratch_result = 0;
    render_draws = 3;
    CHECK(!draw_mask(&c, false) && calls == 2 && c.job_mask_cut && !c.mask_cut_ended);
    CHECK(reserved_anonymous == POULSBACK_ENGINE_MASK_BOS);
    /* later operations of the cut job keep the places too, uncut ones none */
    CHECK(!full_mask(&c) && !c.mask_cut && c.job_mask_cut &&
          reserved_anonymous == POULSBACK_ENGINE_MASK_BOS);
    scene(&c, 256, 256);
    reserved_anonymous = ~0u;
    CHECK(!stencil_object(&c) && !c.job_mask_cut && !reserved_anonymous);
    /* another operation between the end and the retry clears the guard */
    scene(&c, 256, 256);
    viewport(&c, 50, 50, 100, 100, false);
    mask_scratch_result = POULSBACK_ENGINE_MASK_NONE;
    CHECK(draw_mask(&c, false) == POULSBACK_PREPARE_NO_FIT && c.mask_cut_ended);
    CHECK(!stencil_object(&c) && !c.mask_cut_ended);
    CHECK(draw_mask(&c, false) == POULSBACK_PREPARE_NO_FIT && c.mask_cut_ended);
    render_draws = 0;
    mask_scratch_result = 0;
    mask_scratch_calls = 0;
}
/* A whole COLOR|DEPTH|STENCIL clear (depth not 1.0, a stencil target) whose helper
 * objects find no room is skipped whole, at its first try and at the caller's retry after
 * reclaim: the planes' valid bits, the frame's clear colour, cleared and depth-ready marks, the
 * colour and depth loads and the stencil fields are what they were. With room it applies; a
 * later refused clear keeps that pending clear's colour and marks. */
static void whole_clear_no_room(void)
{
    struct poulsback_context c;
    struct pipe_resource target = {.target = PIPE_TEXTURE_2D,
                                   .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                   .width0 = 256,
                                   .height0 = 256,
                                   .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET};
    struct pipe_resource zs = {.target = PIPE_TEXTURE_2D,
                               .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                               .width0 = 256,
                               .height0 = 256,
                               .bind = PIPE_BIND_DEPTH_STENCIL};
    const union pipe_color_union colour = {.f = {.25f, .5f, .75f, 1}};
    const unsigned all = PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH | PIPE_CLEAR_STENCIL;
    scene(&c, 256, 256);
    viewport(&c, 0, 0, 256, 256, false);
    c.render = NULL; /* no engine: the discard of the clear's whole view is a no-op */
    c.fb.nr_cbufs = 1;
    c.fb.cbufs[0] = (struct pipe_surface){.texture = &target, .format = target.format};
    c.fb.zsbuf = (struct pipe_surface){.texture = &zs, .format = zs.format};
    c.scene_target = &target, c.scene_depth_target = &zs;
    c.store_mask = all;
    c.frame_cleared = c.scene_depth_ready = c.no_depth_load = c.clear_only = false;
    c.frame_clear = 0, c.color_load = true;
    c.stencil_value = 7, c.stencil_dirty = true, c.frame_stencil_cleared = false;
    tracked_zs = &zs;
    tracked_zs_valid = POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL;
    c.frame_zs_entry_valid = tracked_zs_valid;
    render_draws = 1; /* the open job holds draws: none of it is a kept job */
    prepare_no_fit = true;
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        const int e = attachment_clear(&c, all, 0xff, &colour, 0.5, 0x55);
        CHECK(poulsback_context_capacity(e) && !c.error && !fatal_calls && !calls);
        CHECK(tracked_zs_valid == (POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL) &&
              c.frame_zs_entry_valid == tracked_zs_valid);
        CHECK(!c.frame_clear && !c.frame_cleared && !c.scene_depth_ready && c.color_load &&
              !c.no_depth_load && !c.clear_only);
        CHECK(c.stencil_value == 7 && c.stencil_dirty && !c.frame_stencil_cleared);
    }
    prepare_no_fit = false;
    c.offset_set = true;
    CHECK(!attachment_clear(&c, all, 0xff, &colour, 0.5, 0x55) && !c.error && calls);
    CHECK(!c.offset_set); /* the render dropped it with the draws */
    CHECK(!tracked_zs_valid && c.frame_clear && c.frame_cleared && c.scene_depth_ready &&
          !c.color_load && c.clear_only && c.frame_stencil_cleared);
    const uint32_t pending = c.frame_clear;
    const union pipe_color_union other = {.f = {1, 0, 0, 1}};
    prepare_no_fit = true;
    /* the pending clear's objects (its depth or stencil helpers) are dropped: its colour is kept,
     * its depth and stencil are not ready, so draws that read them are refused */
    CHECK(poulsback_context_capacity(attachment_clear(&c, all, 0xff, &other, 0.5, 0x33)));
    CHECK(c.frame_clear == pending && c.frame_cleared && !c.scene_depth_ready && !c.color_load &&
          c.clear_only && !c.frame_stencil_cleared && c.stencil_value == 0x55 && !tracked_zs_valid);
    /* a frame that began with the target's contents: the render dropped that load with the draws,
     * so the frame loads again, colour, depth and stencil, instead of drawing over nothing */
    c.frame_cleared = c.frame_loaded = c.scene_depth_ready = c.color_load = true;
    c.frame_clear = 0, c.clear_only = c.no_depth_load = c.frame_stencil_cleared = false;
    tracked_zs_valid = c.frame_zs_entry_valid =
        POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL;
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        CHECK(poulsback_context_capacity(attachment_clear(&c, all, 0xff, &other, 0.5, 0x33)));
        CHECK(!c.frame_cleared && c.color_load && !c.frame_clear && !c.scene_depth_ready &&
              !c.no_depth_load && !c.clear_only && !c.frame_stencil_cleared && !c.error);
        CHECK(tracked_zs_valid == (POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL) &&
              c.frame_zs_entry_valid == tracked_zs_valid);
    }
    /* so does a frame that began with a draw over the whole target, whose commit turned the load
     * off: an older clear's colour is no background of it */
    const struct poulsback_load_plan covered = {
        .needed = true, .no_color_load = true, .covered = true};
    c.frame_clear = pending;
    CHECK(!poulsback_context_load_commit(&c, &covered) && c.frame_cleared && !c.color_load);
    CHECK(poulsback_context_capacity(attachment_clear(&c, all, 0xff, &other, 0.5, 0x33)));
    CHECK(!c.frame_cleared && c.color_load && !c.scene_depth_ready && !c.error);
    CHECK(tracked_zs_valid == (POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL) &&
          c.frame_zs_entry_valid == tracked_zs_valid);
    /* a split chain is given up by the clear, and with it the planes only the chain defined: the
     * frame that follows loads none */
    CHECK(!poulsback_context_load_commit(&c, &covered));
    pipe_reference_init(&zs.reference, 1);
    pipe_resource_reference(&c.chain_depth, &zs);
    c.chain_zs_entry = 0;
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        CHECK(poulsback_context_capacity(attachment_clear(&c, all, 0xff, &other, 0.5, 0x33)));
        CHECK(!c.chain_depth && !tracked_zs_valid && !c.frame_zs_entry_valid && c.no_depth_load &&
              !c.frame_cleared && c.color_load);
    }
    tracked_zs_valid = c.frame_zs_entry_valid =
        POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL;
    c.no_depth_load = false, c.frame_clear = 0;
    /* a new frame's clear of colour and depth that keeps the stencil, refused: nothing
     * of it stays */
    render_draws = 0;
    CHECK(poulsback_context_capacity(
        attachment_clear(&c, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xff, &other, 0.5, 0)));
    CHECK(!c.frame_cleared && c.color_load && !c.frame_clear && !c.scene_depth_ready &&
          !c.no_depth_load && !c.clear_only && !c.frame_stencil_cleared && !c.error);
    CHECK(tracked_zs_valid == (POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL) &&
          c.frame_zs_entry_valid == tracked_zs_valid);
    prepare_no_fit = false;
    render_draws = 0;
    tracked_zs = NULL;
}
/* A plan prepared over stale bytes is the bound state's own: its counters, its copies of the mask
 * and stencil state and the draw's cover; and a load without a load draw answers from its marks
 * alone (a cleared frame's loads nothing). */
static void stale_plans(void)
{
    struct poulsback_context c;
    struct poulsback_texture_capture capture = {0};
    scene(&c, 256, 256);
    viewport(&c, 0, 0, 256, 256, false);
    for (unsigned state = 0; state < 8; state++) {
        c.mask_cut = false;
        c.stencil_ready = state & 1u, c.stencil_dirty = state >> 1 & 1u;
        c.stencil_value = state & 4u ? 0x81 : 0;
        struct poulsback_object_plan p = stale_plan();
        CHECK(!poulsback_context_objects_draw_prepare(&c, false, false, false, &p));
        CHECK(!p.count && !p.changes && !p.mask_cut && p.stencil_ready == c.stencil_ready &&
              p.stencil_dirty == c.stencil_dirty && p.stencil_value == c.stencil_value);
        CHECK(!memcmp(&p.mask, &c.mask, sizeof(p.mask)) && rect_is(&p.cover, 0, 0, 256, 256));
    }
    for (unsigned state = 0; state < 8; state++) {
        const bool cover = state & 1u, colour = state & 2u, cleared = state & 4u;
        struct poulsback_load_plan load;
        memset(&load, 0xa5, sizeof(load));
        c.frame_cleared = cleared, c.color_load = colour;
        if (!cleared && colour && !cover)
            continue; /* the old colour is read: test_private_mip.c's mixed_laid_out */
        CHECK(!poulsback_context_load_prepare(&c, &capture, cover, &load));
        CHECK(load.needed == !cleared && !load.sampled &&
              load.covered == (!cleared && cover && colour) && load.no_color_load == !cleared);
        if (cleared) {
            const struct poulsback_context before = c;
            CHECK(!poulsback_context_load_commit(&c, &load) && !memcmp(&before, &c, sizeof(c)));
        }
    }
    CHECK(!capture.count);
}

/* The pixels of the mask objects, how many they are, and the draw's mask after them: PASS alone in
 * BOX. */
static void change(struct poulsback_context *c, bool scissor, unsigned objects, uint64_t covered,
                   const int pass[4], const int box[4])
{
    const unsigned before = calls;
    const uint64_t old = mask_pixels;
    CHECK(!draw_mask(c, scissor) && c->mask_cut);
    CHECK(calls == before + objects && mask_pixels == old + covered);
    boxed(c, mask, pass, box);
}
/* Under a small viewport only the box that its draws can reach is cut: the viewport, a quarter of
 * its size and 16 pixels on every side. */
static void mask_boxes(void)
{
    struct poulsback_context c;
    for (unsigned way = 0; way < 2; ++way) {
        /* one with odd sides, from either end of the target */
        scene(&c, 512, 384);
        viewport(&c, 71, 45, 79, 73, way);
        const int y = way ? 45 : 266;
        const int odd[4] = {71, y, 150, y + 73}, reach[4] = {35, y - 35, 186, y + 108};
        change(&c, false, 2, 151u * 143u + 79u * 73u, odd, reach);
        change(&c, false, 0, 0, odd, reach);
        /* the same cut under the whole viewport: the rest of the target is cut and the old cut
         * stays; nothing changes for want of room */
        viewport(&c, 0, 0, 512, 384, way);
        c.scissor = (struct pipe_scissor_state){71, (unsigned)y, 150, (unsigned)y + 73};
        prepare_no_fit = true;
        CHECK(draw_mask(&c, true) == POULSBACK_PREPARE_NO_FIT && calls == 2);
        boxed(&c, mask, odd, reach);
        prepare_no_fit = false;
        change(&c, true, 4, 512u * 384u - 151u * 143u, odd, (const int[4]){0, 0, 512, 384});
        const uint64_t old = mask_pixels;
        CHECK(!full_mask(&c) && mask_pixels == old + 512u * 384u);
        pixels(&c, mask, 0, 0, 512, 384);
    }
    /* From one small viewport to another beside it, the box takes in what lies between them. */
    scene(&c, 512, 384);
    viewport(&c, 40, 300, 64, 64, true);
    const int one[4] = {40, 300, 104, 364}, first[4] = {8, 268, 136, 384};
    change(&c, false, 2, 128u * 116u + 64u * 64u, one, first);
    viewport(&c, 240, 300, 64, 64, true);
    const int two[4] = {240, 300, 304, 364}, both[4] = {8, 268, 336, 384};
    prepare_no_fit = true;
    CHECK(draw_mask(&c, false) == POULSBACK_PREPARE_NO_FIT);
    prepare_no_fit = false;
    boxed(&c, mask, one, first);
    change(&c, false, 3, 200u * 116u + 2u * 64u * 64u, two, both);
    /* back into it: the two cuts alone */
    viewport(&c, 40, 300, 64, 64, true);
    change(&c, false, 2, 2u * 64u * 64u, one, both);
    /* bands of it and a scissor in it, too */
    c.banded = true;
    c.band = (struct sgx535_rect){40, 300, 104, 320};
    change(&c, false, 2, 64u * 64u + 64u * 20u, (const int[4]){40, 300, 104, 320}, both);
    c.band = (struct sgx535_rect){40, 320, 104, 364};
    change(&c, false, 2, 64u * 20u + 64u * 44u, (const int[4]){40, 320, 104, 364}, both);
    c.banded = false;
    c.scissor = (struct pipe_scissor_state){50, 0, 60, 384};
    change(&c, true, 2, 64u * 44u + 10u * 64u, (const int[4]){50, 300, 60, 364}, both);
    c.scissor = (struct pipe_scissor_state){0, 0, 8, 384};
    change(&c, true, 1, 10u * 64u, (const int[4]){0, 0, 0, 0}, both);
    /* a stencil set-up under it sets the box, not the target, and the draw's own cut follows: the
     * most a draw's plan holds but for a box that grows on every side */
    {
        struct poulsback_object_plan p = stale_plan();
        const unsigned before = calls;
        const uint64_t old = mask_pixels;
        CHECK(!poulsback_context_objects_draw_prepare(&c, true, false, false, &p));
        CHECK(!emit_objects(&c, &p, NULL) && calls == before + 4 && c.stencil_ready);
        CHECK(mask_pixels == old + 328u * 116u + 128u * 116u + 64u * 64u);
        pixels(&c, regular, 0, 0, 512, 384);
        boxed(&c, mask, one, first);
    }
    /* A scissor under the whole viewport from a cut in the middle: every side, the old cut and the
     * new one. */
    scene(&c, 512, 384);
    viewport(&c, 200, 200, 64, 64, true);
    change(&c, false, 2, 128u * 128u + 64u * 64u, (const int[4]){200, 200, 264, 264},
           (const int[4]){168, 168, 296, 296});
    viewport(&c, 0, 0, 512, 384, true);
    c.scissor = (struct pipe_scissor_state){300, 10, 310, 30};
    change(&c, true, 6, 512u * 384u - 128u * 128u + 64u * 64u + 10u * 20u,
           (const int[4]){300, 10, 310, 30}, (const int[4]){0, 0, 512, 384});
    /* Fractional edges, and a viewport that begins outside the target: the band's part in it. */
    scene(&c, 512, 384);
    c.viewport.scale[0] = 20.25f, c.viewport.translate[0] = 100.5f;
    c.viewport.scale[1] = -10.5f, c.viewport.translate[1] = 50.25f;
    poulsback_context_wide_states(&c);
    change(&c, false, 2, 93u * 64u + 41u * 21u, (const int[4]){80, 40, 121, 61},
           (const int[4]){54, 18, 147, 82});
    scene(&c, 512, 384);
    c.viewport.scale[0] = 32, c.viewport.translate[0] = -20;
    c.viewport.scale[1] = 32, c.viewport.translate[1] = 380;
    poulsback_context_wide_states(&c);
    change(&c, false, 2, 44u * 68u + 12u * 36u, (const int[4]){0, 348, 12, 384},
           (const int[4]){0, 316, 44, 384});
    /* A box of half the target is one, a larger one is the target. */
    scene(&c, 256, 256);
    viewport(&c, 0, 0, 64, 192, true);
    CHECK(!draw_mask(&c, false));
    boxed(&c, mask, (const int[4]){0, 0, 64, 192}, (const int[4]){0, 0, 96, 256});
    CHECK(!full_mask(&c));
    viewport(&c, 0, 0, 90, 192, true);
    CHECK(!draw_mask(&c, false));
    pixels(&c, mask, 0, 0, 90, 192);
}
/* Whatever viewports and scissors follow each other, a mask over the whole target never covers fewer
 * pixels than the boxes, at no point of the frame, and all that a draw can reach is cut. */
static void mask_box_costs(void)
{
    enum { W = 160, H = 128 };
    static const int whole[4] = {0, 0, W, H};
    uint32_t seed = 1;
#define PICK(n) (int)((seed = seed * 1664525u + 1013904223u) >> 16) % (n)
    uint64_t saved = 0;
    for (unsigned frame = 0; frame < 40; frame++) {
        struct poulsback_context c;
        uint64_t target = 0;
        int old[4] = {0, 0, W, H};
        scene(&c, W, H);
        const uint64_t before = mask_pixels;
        for (unsigned draw = 0; draw < 12; draw++) {
            const int w = 1 + PICK(48), h = 1 + PICK(48), x = PICK(W), y = PICK(H);
            const bool all = !PICK(4), scissor = !PICK(3);
            viewport(&c, all ? 0 : (unsigned)x, all ? 0 : (unsigned)y, all ? W : (unsigned)w,
                     all ? H : (unsigned)h, true);
            c.scissor = (struct pipe_scissor_state){(unsigned)PICK(80), (unsigned)PICK(64), 90, 70};
            int to[4] = {all ? 0 : x, all ? 0 : y, all ? W : MIN2(x + w, W),
                         all ? H : MIN2(y + h, H)};
            if (scissor) {
                to[0] = MAX2(to[0], (int)c.scissor.minx), to[1] = MAX2(to[1], (int)c.scissor.miny);
                to[2] = MIN2(to[2], 90), to[3] = MIN2(to[3], 70);
                if (to[0] >= to[2] || to[1] >= to[3])
                    memset(to, 0, sizeof(to));
            }
            const uint64_t area = (uint64_t)((to[2] - to[0]) * (to[3] - to[1])),
                           left = (uint64_t)((old[2] - old[0]) * (old[3] - old[1]));
            if (memcmp(old, to, sizeof(to)))
                target += !memcmp(to, whole, sizeof(to)) ? W * H : left + area;
            memcpy(old, to, sizeof(to));
            CHECK(!draw_mask(&c, scissor));
            CHECK(mask_pixels - before <= target);
            const int far[4] = {all ? 0 : x - w / 4 - 8, all ? 0 : y - h / 4 - 8,
                                all ? W : x + w + w / 4 + 8, all ? H : y + h + h / 4 + 8};
            for (int row = 0; row < H; row++)
                for (int column = 0; column < W; column++)
                    CHECK(!in_rect(far, column, row) ||
                          mask[row][column] == in_rect(to, column, row));
        }
        saved += target - (mask_pixels - before);
    }
#undef PICK
    CHECK(saved);
}

static int offset_draw(struct poulsback_context *c, uint8_t wants, float factor, float units)
{
    struct poulsback_object_plan p = stale_plan();
    c->bound[RASTER]->u.raster.offset_scale = factor;
    c->bound[RASTER]->u.raster.offset_units = units;
    const int e = poulsback_context_objects_draw_prepare(c, wants, false, false, &p);
    return e ? e : emit_objects(c, &p, NULL);
}
/* The SGX545's polygon offset: the frame begins with the first one, an object brings the next, and a
 * draw with the last one's numbers, or without an offset, needs none. */
static void offsets(void)
{
    static struct poulsback_context c;
    static struct state raster;
    scene(&c, 256, 256);
    c.core = SGX_USE_SGX545, c.bound[RASTER] = &raster;
    viewport(&c, 0, 0, 256, 256, false);
    offset_starts = 0;
    CHECK(!offset_draw(&c, 0, 1, 1) && !calls && !offset_starts && !c.offset_set);
    CHECK(!offset_draw(&c, POULSBACK_WANTS_OFFSET, 1, -150) && !calls && offset_starts == 1);
    CHECK(offset_start[0] == 0xffffda80 && offset_start[1] == 0x3f800000 && !offset_start[2]);
    CHECK(!offset_draw(&c, POULSBACK_WANTS_OFFSET, 1, -150) && !calls);
    CHECK(!offset_draw(&c, 0, 2, 2) && !calls);
    CHECK(!offset_draw(&c, POULSBACK_WANTS_OFFSET, 2, 3) && calls == 1 && offset_starts == 1);
    CHECK(offset_object[0] == 0x0e0000c0 && offset_object[1] == 0x40000000 && !offset_object[2]);
    /* once more, since a render in parts may have begun with the first */
    CHECK(!offset_draw(&c, POULSBACK_WANTS_OFFSET, 2, 3) && calls == 2);
    /* back to the first: the register is behind the object */
    CHECK(!offset_draw(&c, POULSBACK_WANTS_OFFSET, 1, -150) && calls == 3);
    CHECK(offset_object[0] == 0x0effda80);
    CHECK(!offset_draw(&c, POULSBACK_WANTS_OFFSET, 1, -150) && calls == 3);
    /* a cut and an offset in one plan */
    viewport(&c, 50, 50, 100, 100, false);
    const unsigned objects = mask_objects;
    CHECK(!offset_draw(&c, POULSBACK_WANTS_OFFSET, 0, 1) && calls == 6 && c.mask_cut);
    CHECK(mask_objects == objects + 2);
    /* the next frame begins anew */
    c.offset_set = false;
    CHECK(!offset_draw(&c, POULSBACK_WANTS_OFFSET, 0, 1) && calls == 6 && offset_starts == 2);
}

int main(void)
{
    /* 120x80 at 10,20 of 256x256, and what its draws can reach */
    static const int corner[4] = {10, 156, 130, 236}, corner_box[4] = {0, 120, 176, 256};
    struct poulsback_context c;
    stale_plans();
    frame_extent();
    wide_model();
    wide_context();
    wide_no_plane();
    wide_trim();
    wide_vertices();
    wide_rectangles();
    wide_reach();
    wide_tile_pixels();
    wide_damage();
    scene(&c, 256, 256);
    viewport(&c, 0, 0, 256, 256, false);
    CHECK(!draw_mask(&c, false) && !calls && !c.mask_cut);
    CHECK(!mask_scratch_calls && !c.job_mask_cut);
    CHECK(!mask_changes);
    viewport(&c, 50, 50, 100, 100, false);
    CHECK(!draw_mask(&c, false) && calls == 2);
    /* entering a cut: the whole target unset and the cut set, counted with their pixels */
    CHECK(mask_changes == 1 && mask_objects == 2 && mask_pixels == 256u * 256u + 100u * 100u);
    /* the job's first cut asks for the mask scratch at the frame's extent and marks the job */
    CHECK(mask_scratch_calls == 1 && mask_scratch_width == 256 && mask_scratch_height == 256 &&
          c.job_mask_cut);
    pixels(&c, mask, 50, 106, 150, 206); /* CTS requested256 target, not200 canvas */
    CHECK(!draw_mask(&c, false) && calls == 2);
    CHECK(mask_changes == 1); /* the same cut again plans nothing */
    viewport(&c, 10, 20, 120, 80, false);
    CHECK(!draw_mask(&c, false) && calls == 4 && mask_scratch_calls == 1);
    /* moving it: the old cut unset, the new one set */
    CHECK(mask_changes == 2 && mask_objects == 4 &&
          mask_pixels == 256u * 256u + 100u * 100u + 100u * 100u + 120u * 80u);
    pixels(&c, mask, 10, 156, 130, 236);
    c.scissor = (struct pipe_scissor_state){60, 180, 100, 220};
    CHECK(!draw_mask(&c, true) && calls == 6);
    pixels(&c, mask, 60, 180, 100, 220);
    viewport(&c, 20, 26, 60, 40, false);
    CHECK(!draw_mask(&c, true) && calls == 8);
    pixels(&c, mask, 60, 190, 80, 220);
    c.scissor = (struct pipe_scissor_state){200, 200, 256, 256};
    {
        /* an empty cut: only the old cut unset, one object of its pixels */
        const unsigned changes = mask_changes, objects = mask_objects;
        const uint64_t covered = mask_pixels,
                       old = (uint64_t)(c.mask.x1 - c.mask.x0) * (uint64_t)(c.mask.y1 - c.mask.y0);
        CHECK(!draw_mask(&c, true) && calls == 9 && c.mask_cut);
        CHECK(old && mask_changes == changes + 1 && mask_objects == objects + 1 &&
              mask_pixels == covered + old);
    }
    pixels(&c, mask, 0, 0, 0, 0);
    CHECK(!draw_mask(&c, true) && calls == 9);
    CHECK(!draw_mask(&c, false) && calls == 10);
    pixels(&c, mask, 20, 190, 80, 230);

    /* Rejected preflight leaves both raster and cached mask unchanged. */
    viewport(&c, 50, 50, 100, 100, false);
    unsigned before = calls, reserved = reserve_calls;
    const unsigned changes_before = mask_changes, objects_before = mask_objects;
    prepare_no_fit = true;
    CHECK(draw_mask(&c, false) == POULSBACK_PREPARE_NO_FIT);
    CHECK(calls == before && reserve_calls == reserved && !c.error && !fatal_calls);
    /* a plan refused for room counts nothing; its emitted retry counts once */
    CHECK(mask_changes == changes_before && mask_objects == objects_before);
    pixels(&c, mask, 20, 190, 80, 230);
    CHECK(c.mask_cut && c.mask.x0 == 20 && c.mask.x1 == 80);
    prepare_no_fit = false;
    CHECK(!draw_mask(&c, false) && calls == before + 2);
    CHECK(mask_changes == changes_before + 1 && mask_objects == objects_before + 2);
    pixels(&c, mask, 50, 106, 150, 206);

    /* A transport failure after reservation is fatal, including a refusal
     * (-EOPNOTSUPP). No operation is retried in that context. */
    viewport(&c, 10, 20, 120, 80, false);
    fail_at = calls + 2;
    fail_error = -EOPNOTSUPP;
    CHECK(draw_mask(&c, false) == -EOPNOTSUPP && c.error == -EOPNOTSUPP && fatal_calls == 1);
    pixels(&c, mask, 0, 0, 0, 0); /* first CLR committed before unexpected failure */
    before = calls;
    CHECK(draw_mask(&c, false) == c.error && calls == before);

    scene(&c, 256, 256);
    viewport(&c, 50, 50, 100, 100, false);
    CHECK(!draw_mask(&c, false));
    viewport(&c, 10, 20, 120, 80, false);
    fail_at = calls + 1;
    fail_error = -ENOMEM;
    CHECK(draw_mask(&c, false) == -ENOMEM && c.error == -ENOMEM && fatal_calls == 1);
    pixels(&c, mask, 50, 106, 150, 206);
    scene(&c, 256, 256); /* a new context, never recovery/replay of the failed one */
    viewport(&c, 10, 20, 120, 80, false);
    CHECK(!draw_mask(&c, false));
    boxed(&c, mask, corner, corner_box);

    /* Meta/reset objects ignore the viewport; the next draw restores it. */
    {
        /* the stencil's reset: one mask object over the cut's box, its clear no mask object */
        const unsigned changes = mask_changes, objects = mask_objects;
        const uint64_t covered = mask_pixels;
        CHECK(!stencil_object(&c) && !c.mask_cut);
        CHECK(mask_changes == changes + 1 && mask_objects == objects + 1 &&
              mask_pixels == covered + 176u * 136u);
    }
    pixels(&c, mask, 0, 0, 256, 256);
    pixels(&c, regular, 0, 0, 256, 256);
    CHECK(!draw_mask(&c, false));
    boxed(&c, mask, corner, corner_box);
    const struct pipe_scissor_state clear_rect = {160, 10, 220, 40};
    const union pipe_color_union colour = {.f = {.25f, .5f, .75f, 1}};
    CHECK(!clear_object(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, &clear_rect, &colour, 1, 0));
    CHECK(!c.mask_cut);
    pixels(&c, mask, 0, 0, 256, 256);
    pixels(&c, regular, 160, 10, 220, 40);
    CHECK(!draw_mask(&c, false));
    boxed(&c, mask, corner, corner_box);
    {
        /* leaving a cut sets its box again */
        const unsigned changes = mask_changes, objects = mask_objects;
        const uint64_t covered = mask_pixels;
        CHECK(!full_mask(&c) && !c.mask_cut);
        CHECK(mask_changes == changes + 1 && mask_objects == objects + 1 &&
              mask_pixels == covered + 176u * 136u);
    }

    /* An explicit clear fully covered by the effective mask can keep it,
     * including equality at every edge. A one-pixel escape must reset it. */
    scene(&c, 256, 256);
    viewport(&c, 50, 50, 100, 100, false);
    CHECK(!draw_mask(&c, false));
    const struct pipe_scissor_state inside = {50, 106, 150, 206};
    before = calls;
    CHECK(!clear_object(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, &inside, &colour, 1, 0));
    CHECK(c.mask_cut && calls == before + 1);
    pixels(&c, mask, 50, 106, 150, 206);
    pixels(&c, regular, 50, 106, 150, 206);
    const struct pipe_scissor_state empty = {50, 106, 50, 206};
    before = calls;
    CHECK(!clear_object(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, &empty, &colour, 1, 0));
    CHECK(c.mask_cut && calls == before);
    pixels(&c, mask, 50, 106, 150, 206);
    const struct pipe_scissor_state outside = {49, 106, 150, 206};
    CHECK(!clear_object(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, &outside, &colour, 1, 0));
    CHECK(!c.mask_cut);
    pixels(&c, mask, 0, 0, 256, 256);
    pixels(&c, regular, 49, 106, 150, 206);
    CHECK(!draw_mask(&c, false));
    viewport(&c, 10, 20, 120, 80, false);
    before = calls;
    prepare_no_fit = true;
    CHECK(draw_mask(&c, false) == POULSBACK_PREPARE_NO_FIT);
    CHECK(calls == before && !c.error && c.mask_cut && c.mask.x0 == 50 && c.mask.x1 == 150);
    prepare_no_fit = false;
    CHECK(!clear_object(&c, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, &inside, &colour, 1, 0));
    CHECK(c.mask_cut); /* failed preflight never removed the old valid set */
    pixels(&c, mask, 50, 106, 150, 206);
    pixels(&c, regular, 50, 106, 150, 206);

    scene(&c, 200, 200); /* if the actual default surface were the200 canvas */
    viewport(&c, 50, 50, 100, 100, false);
    CHECK(!draw_mask(&c, false));
    pixels(&c, mask, 50, 50, 150, 150);
    scene(&c, 256, 256);
    viewport(&c, 11, 17, 101, 101, true);
    CHECK(!draw_mask(&c, false));
    boxed(&c, mask, (const int[4]){11, 17, 112, 118}, (const int[4]){0, 0, 154, 160});
    /* The mask calculator clips finite partial/outside bounds. Draw
     * admission remains the caller's existing policy, not a new restriction. */
    scene(&c, 256, 256);
    c.viewport.scale[0] = 50;
    c.viewport.translate[0] = 25;
    c.viewport.scale[1] = -50;
    c.viewport.translate[1] = 240;
    poulsback_context_wide_states(&c);
    CHECK(!draw_mask(&c, false));
    boxed(&c, mask, (const int[4]){0, 190, 75, 256}, (const int[4]){0, 149, 116, 256});
    scene(&c, 8, 8);
    viewport(&c, 0, 0, 3, 5, true);
    CHECK(!draw_mask(&c, false));
    pixels(&c, mask, 0, 0, 3, 5);
    /* A window-sized viewport left on a smaller target (Piglit's FBO levels)
     * reaches it: no mask at all when it covers the target, and the MTE words
     * keep the whole rectangle. A rectangle missing the target does not reach. */
    scene(&c, 128, 128);
    for (unsigned way = 0; way < 2; way++) {
        uint32_t words[6];
        viewport(&c, 0, 0, 300, 300, way);
        CHECK(poulsback_context_viewport_reaches(&c));
        CHECK(poulsback_context_draw_viewport(&c, 0, words) == words);
        CHECK(!memcmp(&words[0], &c.viewport.translate[0], 4) &&
              !memcmp(&words[1], &c.viewport.scale[0], 4));
        CHECK(!memcmp(&words[3], &c.viewport.scale[1], 4));
        unsigned before_mask = calls;
        CHECK(!draw_mask(&c, false) && calls == before_mask && !c.mask_cut);
    }
    scene(&c, 256, 256);
    viewport(&c, 100, 120, 300, 300, true);
    CHECK(poulsback_context_viewport_reaches(&c));
    CHECK(!draw_mask(&c, false));
    pixels(&c, mask, 100, 120, 256, 256);
    viewport(&c, 0, 0, 256, 256, true);
    CHECK(poulsback_context_viewport_reaches(&c));
    viewport(&c, 256, 0, 64, 64, true);
    CHECK(!poulsback_context_viewport_reaches(&c));
    viewport(&c, 0, 256, 64, 64, true);
    CHECK(!poulsback_context_viewport_reaches(&c));
    c.viewport.scale[0] = 50, c.viewport.translate[0] = -50;
    c.viewport.scale[1] = 50, c.viewport.translate[1] = 50;
    CHECK(!poulsback_context_viewport_reaches(&c));
    c.viewport.scale[0] = 50, c.viewport.translate[0] = -49;
    CHECK(poulsback_context_viewport_reaches(&c));
    c.viewport.scale[0] = 0.25f, c.viewport.translate[0] = 1;
    CHECK(!poulsback_context_viewport_reaches(&c));
    stencil_capacity(true);
    stencil_capacity(false);
    use_writer(true);
    region_box();
    zfree_use();
    zfree_ask();
    use_writer(false);
    mask_none();
    whole_clear_no_room();
    mask_boxes();
    mask_box_costs();
    offsets();
    puts(
        "PASS viewport/scissor coverage, atomic preflight, fatal commit failures, clear/stencil resets and orientation");
    printf("poulsback-viewport-mask: %u checks\n", checks);
    return 0;
}
