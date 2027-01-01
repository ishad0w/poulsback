// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The PBE words of a target (sgx535_frame_target). Besides them, the frame writer's GPU-free edges
 * run, on its included source: a frame ends only into attachments that hold it, a reset of the
 * kinds waits for the GPU before it drops anything, a CPU draw refuses a closed frame or a mesh it
 * cannot write, and abort closes the open frame; the prepared groups are taken through their
 * cursor, a refused CPU draw takes back its ISP record, and a prepare past GROUPS new groups keeps
 * the ones it resolved. A shape that no frame can draw is refused before it takes memory, and the
 * emitter's POULSBACK_SELFCHECK finds a part out of place. A background is bound only into buffers
 * of its own in their address windows, in every build; one that cannot be bound fails the job, or
 * as a continuation is left out of it. The functions of poulsback_frame_gpu.c that the writer links
 * against are stand-ins: every draw needs the room plan, which admits everything, the ISP record
 * takes STATE_STREAM and STATE_PDS bytes, and the program preparation must not run. The suite also
 * ties the builders' copies of the kernel's VA layout and of SUBMIT_2D's surface limits to their
 * owners. */
#define POULSBACK_SELFCHECK 0
#include "poulsback_frame.c"
#include "poulsback_vm_layout.h"
#include "sgx535_frame_emit.h"
#include "sgx535_2d_encoder.h"
#include "sgx535_pds_use_link.h"
#include <stdio.h>

/* The writer's copy of the kernel's per-file SGX VA layout (poulsback_vm_layout.h, which the Mesa
 * build does not carry) is the kernel's; vm_layout covers the code windows. */
_Static_assert(SGX535_FRAME_PDS_EXEC_BASE == POULSBACK_VM_PDS_EXEC_BASE, "PDS_EXEC_BASE");
/* SUBMIT_2D's published surface limits are the 2D encoder's (this is the raster suite built with the
 * UAPI headers). */
_Static_assert(POULSBACK_2D_MAX_DIM == SGX535_2D_RASTER_MAX_EXTENT, "2D surface extent");
_Static_assert(POULSBACK_2D_STRIDE_ALIGN == SGX535_2D_RASTER_STRIDE_ALIGN, "2D stride alignment");

bool poulsback_frame_space_plan(const struct poulsback_frame_writer *w,
                                const struct poulsback_frame_space *in,
                                struct poulsback_frame_plan *out)
{
    (void)w;
    (void)in;
    *out = (struct poulsback_frame_plan){0};
    return true;
}
bool poulsback_frame_space_quick(const struct poulsback_frame_writer *w,
                                 const struct poulsback_frame_space *in, uint32_t *stream_bytes,
                                 uint32_t *gpu_pds_bytes)
{
    (void)w;
    (void)in;
    *stream_bytes = *gpu_pds_bytes = 0;
    return false;
}
int poulsback_frame_programs_prepare(struct poulsback_frame_writer *w,
                                     const struct poulsback_frame_plan *plan)
{
    (void)w;
    (void)plan;
    abort();
}
enum { STATE_STREAM = 48, STATE_PDS = 64 };
int poulsback_frame_cpu_state(struct poulsback_frame_writer *w,
                              const struct poulsback_frame_vertices *in, struct draw *x)
{
    (void)in;
    w->vertex_bytes += STATE_STREAM;
    w->gpu_pds_bytes += STATE_PDS;
    x->state.count = 1;
    return 0;
}

static unsigned checks;
#define CHECK(expression)                                                                          \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(expression)) {                                                                       \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression);                       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define BGRA POULSBACK_FRAME_TARGET_B8G8R8A8
#define R565 POULSBACK_FRAME_TARGET_R5G6B5
#define MONO8 POULSBACK_FRAME_TARGET_A8
static const struct {
    uint32_t width, height, level_width, level_height, row;
    enum poulsback_frame_target format;
    bool twiddled, tail;
    uint32_t words[4];
} rows[] = {
    /* rows: their length in pairs of pixels less one, wider than the frame or its own */
    {64, 64, 0, 0, 64, BGRA, false, false, {0x001f8000u, 0x1234000u, 0, 0x0003f03fu}},
    {65, 31, 0, 0, 96, BGRA, false, false, {0x002f8000u, 0x1234000u, 0, 0x0001e040u}},
    {64, 64, 0, 0, 64, R565, false, false, {0x301f8000u, 0x1234000u, 0, 0x0003f03fu}},
    {64, 64, 0, 0, 128, MONO8, false, false, {0x803f8000u, 0x1234000u, 0, 0x0003f03fu}},
    {2048, 2048, 0, 0, 2048, BGRA, false, false, {0x03ff8000u, 0x1234000u, 0, 0x007ff7ffu}},
    /* twiddled: the level's size */
    {16, 16, 16, 16, 16, BGRA, true, false, {0x08078000u, 0x1234000u, 0x00000000u, 0x0000f00fu}},
    {16, 16, 16, 16, 16, R565, true, false, {0x38078000u, 0x1234000u, 0x00000000u, 0x0000f00fu}},
    {32, 32, 32, 32, 32, BGRA, true, false, {0x080f8000u, 0x1234000u, 0x11000000u, 0x0001f01fu}},
    {64, 32, 64, 32, 64, BGRA, true, false, {0x081f8000u, 0x1234000u, 0x21000000u, 0x0001f03fu}},
    /* a frame that covers a part of its level */
    {20, 17, 64, 128, 64, BGRA, true, false, {0x081f8000u, 0x1234000u, 0x23000000u, 0x00010013u}},
    /* a sub-tile level (8 and below) takes one tile and has no size */
    {8, 8, 8, 8, 8, BGRA, true, true, {0x08038000u, 0x1234000u, 0, 0x00007007u}},
    {4,
     4,
     4,
     4,
     4,
     POULSBACK_FRAME_TARGET_A4R4G4B4,
     true,
     true,
     {0x58018000u, 0x1234000u, 0, 0x00003003u}},
    {1, 1, 1, 1, 1, BGRA, true, true, {0x08008000u, 0x1234000u, 0, 0}},
};

static int idle_result;
static unsigned idle_calls;
static int idle(void *data)
{
    (void)data;
    ++idle_calls;
    return idle_result;
}

static void writer_edges(void)
{
    static struct poulsback_frame_writer w = {.core = &sgx535_frame_core};
    static struct state fs;
    static struct group a, b;
    static const struct poulsback_frame_shape shape; /* no deindexed mesh, no size */
    static const uint32_t clip[12];
    const struct poulsback_frame_vertices in = {.count = 3, .clip = clip};
    w.ops.idle = idle;
    a.built = b.built = true;
    fs.groups[0] = &a, fs.groups[1] = &b, fs.group_count = 2;
    fs.arena[0].count = 2, fs.arena[0].current = 1, fs.arena[0].used = 64;
    fs.arena[ARENAS - 1].used = 8;
    /* a failed wait keeps every kind's state and arena */
    idle_result = -EIO;
    CHECK(state_reset_kinds(&w, &fs) == -EIO && idle_calls == 1);
    CHECK(a.built && b.built);
    CHECK(fs.arena[0].current == 1 && fs.arena[0].used == 64 && fs.arena[ARENAS - 1].used == 8);
    /* after the wait: no kind built, every arena from its first chunk (its chunks kept),
     * the groups kept */
    idle_result = 0;
    CHECK(!state_reset_kinds(&w, &fs) && idle_calls == 2);
    CHECK(!a.built && !b.built);
    CHECK(fs.group_count == 2 && fs.groups[0] == &a && fs.groups[1] == &b);
    for (unsigned i = 0; i < ARENAS; i++)
        CHECK(!fs.arena[i].current && !fs.arena[i].used);
    CHECK(fs.arena[0].count == 2);
    CHECK(poulsback_frame_draw(&w, &shape, &in) == -EINVAL);
    w.open = true, w.draw_count = 2;
    CHECK(poulsback_frame_open(&w) && poulsback_frame_draws(&w) == 2);
    CHECK(poulsback_frame_draw(&w, &shape, &in) == -EOPNOTSUPP);
    CHECK(poulsback_frame_draws(&w) == 2);
    poulsback_frame_abort(&w);
    CHECK(!poulsback_frame_open(&w) && !poulsback_frame_draws(&w));
    CHECK(poulsback_frame_draw(&w, &shape, &in) == -EINVAL);
    CHECK(idle_calls == 2);
}

/* A solid 64 x 64 frame's draw, its first colour word RED. */
static struct poulsback_frame_shape window_shape(uint32_t red)
{
    return (struct poulsback_frame_shape){.width = 64, .height = 64, .colour = {red}};
}

/* A prepared operation's draws take their groups through a cursor of the next untaken entry: in
 * order each lookup starts at its own entry; out of order the cursor stays at the first untaken. A
 * draw without an entry voids those still untaken. */
static void resolved_cursor(void)
{
    static struct poulsback_frame_writer w = {.core = &sgx535_frame_core};
    static struct group g[3];
    static struct poulsback_frame_shape shapes[3];
    w.prepared = true;
    for (unsigned i = 0; i < 3; i++)
        w.resolved[i].shape = &shapes[i], w.resolved[i].g = &g[i];
    w.resolved_count = 3;
    CHECK(poulsback_frame_resolved(&w, &shapes[1]) == &g[1] && !w.resolved_next);
    CHECK(poulsback_frame_resolved(&w, &shapes[0]) == &g[0] && w.resolved_next == 2);
    CHECK(poulsback_frame_resolved(&w, &shapes[2]) == &g[2] && w.resolved_next == 3);
    CHECK(!poulsback_frame_resolved(&w, &shapes[0]));
    for (unsigned i = 0; i < 3; i++)
        w.resolved[i].shape = &shapes[i];
    w.resolved_count = 3, w.resolved_next = 0;
    CHECK(poulsback_frame_resolved(&w, &shapes[0]) == &g[0] && w.resolved_next == 1);
    CHECK(!poulsback_frame_resolved(&w, &shapes[0]) && !w.resolved_count && !w.resolved_next);
    CHECK(!poulsback_frame_resolved(&w, &shapes[1]));
}

/* A CPU draw refused after its own ISP record (no room for its vertices) leaves the stream and PDS
 * cursors where they were (poulsback_frame.h: a refusal leaves the frame as it was). */
static void cpu_draw_refusal(void)
{
    static struct poulsback_frame_writer w = {.core = &sgx535_frame_core};
    static struct state fs;
    static struct group g;
    static uint8_t stream[64];
    static const uint32_t clip[12], isp[6] = {1};
    static struct poulsback_frame_shape shape;
    const struct poulsback_frame_vertices in = {
        .count = 3, .clip = clip, .isp = isp, .isp_groups = 1};
    shape = window_shape(0);
    g.built = true;
    w.open = w.prepared = true, w.fs = &fs;
    w.resolved[0].shape = &shape, w.resolved[0].g = &g, w.resolved_count = 1;
    w.vertices.map = stream, w.vertices.size = sizeof(stream);
    CHECK(poulsback_frame_draw(&w, &shape, &in) == -E2BIG);
    CHECK(!w.vertex_bytes && !w.gpu_pds_bytes && !w.draw_count);
    /* the refused draw took its item: a second one was not prepared */
    CHECK(poulsback_frame_draw(&w, &shape, &in) == -EOPNOTSUPP);
}

/* A prepare of more distinct shapes than GROUPS at a frame's first operation: the first GROUPS make
 * groups, the next answers NO_FIT and every group resolved so far stays (no reset frees them). */
static void prepare_past_groups(void)
{
    enum { ITEMS = GROUPS + 44u };
    static struct poulsback_frame_writer w = {.core = &sgx535_frame_core};
    static struct state fs;
    static struct poulsback_frame_shape shapes[ITEMS];
    static struct poulsback_frame_prepare items[ITEMS];
    struct poulsback_frame_space space = {.items = items, .item_count = ITEMS, .objects = ITEMS};
    w.ops.idle = idle;
    w.open = true, w.fs = &fs;
    fs.width = fs.height = 64, fs.built = true;
    for (uint32_t i = 0; i < ITEMS; i++) {
        shapes[i] = window_shape(i);
        items[i].shape = &shapes[i];
    }
    CHECK(poulsback_frame_prepare(&w, &space, items, ITEMS) == POULSBACK_PREPARE_NO_FIT);
    CHECK(fs.group_count == GROUPS && !w.prepared);
    for (uint32_t i = 0; i < GROUPS; i++) {
        CHECK(fs.groups[i]->shape.colour[0] == i);
        free(fs.groups[i]);
    }
}

static unsigned alloc_calls;
static int no_memory(void *data, uint32_t class, uint64_t bytes, struct poulsback_frame_bo *out)
{
    (void)data;
    (void)class;
    (void)bytes;
    (void)out;
    ++alloc_calls;
    return -ENOMEM;
}
/* A prepare refuses a solid colour that is not finite, and a size past 2048 pixels, before it makes
 * a group or takes memory. The nearest shape that it takes goes on to the first allocation. */
static void shape_refusals(void)
{
    static const uint32_t bad[] = {0x7f800000u, 0xff800000u, 0x7fc00000u}; /* +-infinity, a NaN */
    static const uint32_t sizes[][2] = {{2049, 64}, {64, 2049}, {0, 64}, {64, 0}, {2048, 2048}};
    struct poulsback_frame_shape shape = window_shape(0x7f7fffffu); /* the largest F32 */
    const struct poulsback_frame_prepare item = {.shape = &shape};
    const struct poulsback_frame_space space = {.items = &item, .item_count = 1, .objects = 1};
    static struct poulsback_frame_writer w = {.core = &sgx535_frame_core};
    static struct state fs;
    w.ops.alloc = no_memory, w.ops.idle = idle;
    w.open = true, w.fs = &fs;
    fs.width = fs.height = 64, fs.built = true;
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        for (unsigned c = 0; c < 4; c++) {
            shape = window_shape(0);
            shape.colour[c] = bad[i];
            CHECK(poulsback_frame_prepare(&w, &space, &item, 1) == -EOPNOTSUPP);
            CHECK(!fs.group_count && !alloc_calls && !w.prepared);
        }
    shape = window_shape(0x7f7fffffu);
    CHECK(poulsback_frame_prepare(&w, &space, &item, 1) == -ENOMEM);
    CHECK(fs.group_count == 1 && alloc_calls == 1);
    free(fs.groups[0]);

    w.fs = NULL, alloc_calls = 0;
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        const bool fits = sizes[i][0] == 2048;
        shape = (struct poulsback_frame_shape){.width = sizes[i][0], .height = sizes[i][1]};
        CHECK(poulsback_frame_prepare(&w, &space, &item, 1) == (fits ? -ENOMEM : -EOPNOTSUPP));
        CHECK(alloc_calls == fits && !w.states[0] == !fits);
    }
    state_free(&w, w.states[0]);
}

/* The emitter, built with POULSBACK_SELFCHECK, refuses parts that do not fit their buffer, are not
 * aligned or lie on each other, and a cull mode that does not exist. */
static void misplaced_parts(void)
{
    enum { BYTES = 4096 };
    static uint8_t memory[2][BYTES];
    const struct poulsback_frame_bo pds = {.gpu_va = 0x20000000u, .size = BYTES, .map = memory[0]};
    const struct poulsback_frame_bo code = {.gpu_va = 0x40000000u, .size = BYTES, .map = memory[1]};
    const struct sgx535_frame_state state = {.copy = 1, .draw_emit = 1, .halt = 1};
    struct poulsback_frame_shape shape = window_shape(0);
    struct sgx535_frame_place at[SGX535_FRAME_PARTS] = {{0}}, moved[SGX535_FRAME_PARTS];
    struct sgx535_frame_kind kind;
    for (uint32_t i = 0; i < SGX535_FRAME_PARTS; i++) {
        enum sgx535_frame_memory which;
        uint32_t bytes, alignment;
        if (sgx_frame_part(&sgx535_frame_core, i, false, false, &which, &bytes, &alignment))
            at[i] = (struct sgx535_frame_place){which == SGX535_FRAME_PDS ? &pds : &code, 256u * i};
    }
    CHECK(sgx535_frame_core.kind(&state, &shape, at, &kind));
    shape.cull = POULSBACK_FRAME_CULL_CCW + 1;
    CHECK(!sgx535_frame_core.kind(&state, &shape, at, &kind));
    shape.cull = POULSBACK_FRAME_CULL_CCW;
    CHECK(sgx535_frame_core.kind(&state, &shape, at, &kind));
    const uint32_t wrong[] = {at[SGX535_FRAME_TASK].offset + 96u, /* inside the task */
                              at[SGX535_FRAME_RECORD].offset + 8u, BYTES - 16u};
    for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        memcpy(moved, at, sizeof(moved));
        moved[SGX535_FRAME_RECORD].offset = wrong[i];
        CHECK(!sgx535_frame_core.kind(&state, &shape, moved, &kind));
    }
    memcpy(moved, at, sizeof(moved));
    moved[SGX535_FRAME_PROGRAM].bo = NULL;
    CHECK(!sgx535_frame_core.kind(&state, &shape, moved, &kind));
}

/* A background's parts lie in their buffers, and each buffer is whole pages of its own handle in
 * its role's address window. A refusal writes nothing. */
static void background_buffers(void)
{
    enum { PAGE = 4096, CODE = 0, PDS, OBJECT, KINDS };
    static uint8_t memory[KINDS][2 * PAGE];
    static const uint8_t untouched[2 * PAGE];
    const struct poulsback_frame_bo good[KINDS] = {
        {.handle = 1, .gpu_va = 0x40000000u, .size = PAGE, .map = memory[CODE]},
        {.handle = 2, .gpu_va = 0x20000000u, .size = PAGE, .map = memory[PDS]},
        {.handle = 3, .gpu_va = 0x32000000u, .size = PAGE, .map = memory[OBJECT]}};
    static const struct {
        bool fits;
        unsigned kind;
        uint32_t handle;
        uint64_t gpu_va, size;
        uint32_t code_at, pds_at;
    } cases[] = {
        {true, CODE, 1, 0x40000000u, PAGE, PAGE - 32, PAGE - 96},
        /* the parts: aligned, inside */
        {false, CODE, 1, 0x40000000u, PAGE, 16, 0},
        {false, CODE, 1, 0x40000000u, PAGE, PAGE, 0},
        {false, CODE, 1, 0x40000000u, PAGE, 0, 16},
        {false, CODE, 1, 0x40000000u, PAGE, 0, PAGE - 64},
        /* whole pages at a page */
        {false, OBJECT, 3, 0x32000000u, 64, 0, 0},
        {false, OBJECT, 3, 0x32000000u, PAGE + 64, 0, 0},
        {false, OBJECT, 3, 0x32000040u, PAGE, 0, 0},
        /* the windows' first and last pages */
        {false, CODE, 1, 0x40000000u - PAGE, PAGE, 0, 0},
        {false, PDS, 2, 0x20000000u - PAGE, PAGE, 0, 0},
        {true, PDS, 2, 0x30000000u - PAGE, PAGE, 0, 0},
        {false, PDS, 2, 0x30000000u - PAGE, 2 * PAGE, 0, 0},
        {false, PDS, 2, 0x30000000u, PAGE, 0, 0},
        {false, OBJECT, 3, 0x32000000u - PAGE, PAGE, 0, 0},
        {true, OBJECT, 3, 0x40000000u - PAGE, PAGE, 0, 0},
        {false, OBJECT, 3, 0x40000000u - PAGE, 2 * PAGE, 0, 0},
        {false, OBJECT, 3, 0x132000000u, PAGE, 0, 0},
        /* a handle for each */
        {false, CODE, 0, 0x40000000u, PAGE, 0, 0},
        {false, CODE, 2, 0x40000000u, PAGE, 0, 0},
        {false, CODE, 3, 0x40000000u, PAGE, 0, 0},
        {false, PDS, 3, 0x20000000u, PAGE, 0, 0},
    };
    struct poulsback_frame_background b = {.colour = 0xff00ff00u};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct poulsback_frame_bo bo[KINDS];
        memcpy(bo, good, sizeof(bo));
        bo[cases[i].kind].handle = cases[i].handle;
        bo[cases[i].kind].gpu_va = cases[i].gpu_va, bo[cases[i].kind].size = cases[i].size;
        memset(memory, 0, sizeof(memory));
        CHECK(sgx535_frame_core.background(NULL, &b, 64, 64, &bo[CODE], cases[i].code_at, &bo[PDS],
                                           cases[i].pds_at, &bo[OBJECT]) == cases[i].fits);
        for (unsigned k = 0; k < KINDS; k++)
            CHECK(!memcmp(memory[k], untouched, sizeof(untouched)) == !cases[i].fits);
    }
    /* a texture starts on a multiple of 4 bytes */
    b.sampled = true;
    for (uint32_t low = 0; low < 5; low++) {
        b.texture.word[2] = 0xc0000000u + low;
        CHECK(sgx535_frame_core.background(NULL, &b, 64, 64, &good[CODE], 0, &good[PDS], 0,
                                           &good[OBJECT]) == !(low & 3u));
    }
    /* and has three words */
    b.texture = (struct sgx_texture_words){{0, 0, 0xc0000000u, 1}};
    CHECK(!sgx535_frame_core.background(NULL, &b, 64, 64, &good[CODE], 0, &good[PDS], 0,
                                        &good[OBJECT]));
}

/* A target that a background samples shares no handle or byte with the background's buffers and
 * lies below 4 GiB: else a loading frame ends in an error, and a cleared one without a
 * continuation. So does a frame whose background buffers do not fit. */
static void background_targets(void)
{
    static uint8_t pds[POULSBACK_FRAME_PDS_BYTES], code[8192], object[4096];
    static struct state fs;
    static struct poulsback_frame_writer w = {.core = &sgx535_frame_core, .fs = &fs};
    static struct poulsback_frame_job job;
    const struct poulsback_frame_bo
        code_bo = {.handle = 1, .gpu_va = 0x40000000u, .size = 8192, .map = code},
        object_bo = {.handle = 3, .gpu_va = 0x32000000u, .size = 4096, .map = object};
    const struct poulsback_frame_bo far = {
        .handle = 3, .gpu_va = 0x50000000u, .size = 4096, .map = object};
    static const struct {
        bool apart;
        uint32_t handle;
        uint64_t gpu_va;
    } cases[] = {
        {true, 4, 0xc0000000u},
        {false, 0, 0xc0000000u},
        {false, 1, 0xc0000000u},
        {false, 2, 0xc0000000u},
        {false, 3, 0xc0000000u},
        {true, 4, 0x40002000u},
        {false, 4, 0x40001000u}, /* the code's second page */
        {true, 4, 0x40000000u - 0x4000u},
        {false, 4, 0x40000000u - 0x3000u},
        {false, 4, 0x32000000u},
        {false, 4, 0x20000000u},
        {true, 4, 0x100000000u - 0x4000u},
        {false, 4, 0x100000000u - 0x3000u},
        {false, 4, 0x100000000u},
    };
    w.pds = (struct poulsback_frame_bo){
        .handle = 2, .gpu_va = 0x20000000u, .size = sizeof(pds), .map = pds};
    job.width = job.height = 64;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct poulsback_frame_buffer target = {
            .handle = cases[i].handle, .gpu_va = cases[i].gpu_va, .stride = 256, .size = 0x4000};
        w.load_code = &code_bo, w.load_object = &object_bo;
        CHECK(job_background(&w, &target, &job, false, 64) == (cases[i].apart ? 0 : -EOPNOTSUPP));
        w.load_code = w.load_object = NULL;
        w.cont_code = &code_bo, w.cont_object = &object_bo;
        job.bo_count = 5, job.continuation = 0;
        CHECK(!continuation(&job, &w, &target, 1, 64));
        CHECK(job.bo_count == (cases[i].apart ? 7u : 5u) && !job.continuation == !cases[i].apart);
    }
    const struct poulsback_frame_buffer target = {
        .handle = 4, .gpu_va = 0xc0000000u, .stride = 256, .size = 0x4000};
    w.cont_object = &far, job.bo_count = 5, job.continuation = 0;
    CHECK(!continuation(&job, &w, &target, 1, 64) && job.bo_count == 5 && !job.continuation);
    w.background_code = code_bo, w.background_object = far;
    CHECK(job_background(&w, &target, &job, false, 64) == -EOPNOTSUPP);
    w.background_object = object_bo;
    CHECK(!job_background(&w, &target, &job, false, 64));
    /* a raster-only frame's texture */
    w.sample.words.word[2] = 0xc0000004u;
    CHECK(!job_background(&w, &target, &job, true, 64));
    w.sample.words.word[2] |= 2u;
    CHECK(job_background(&w, &target, &job, true, 64) == -EOPNOTSUPP);
}

/* A program in each code window starts through that window's vertex or pixel USE bank. */
static void vm_layout(void)
{
    for (uint32_t k = 0; k < POULSBACK_VM_CODE_WINDOWS; k++)
        for (uint32_t dm = 0; dm < 2; dm++) {
            const uint64_t va = POULSBACK_VM_CODE_VA + (uint64_t)(k + 1u) * POULSBACK_VM_CODE_BANK;
            const struct poulsback_frame_bo bo = {.gpu_va = va - 4096u, .size = 4096u};
            const struct sgx535_use_code_bank_input code = {
                (uint32_t)bo.gpu_va, 4096u, (uint32_t)bo.gpu_va + 48u, 3u + 2u * k + dm, dm};
            struct sgx535_pds_use_link_projection link;
            CHECK(sgx535_pds_use_link_project(&code, &link) == SGX535_PDS_USE_LINK_OK);
            CHECK(sgx535_frame_core.use_link(&bo, 48u, dm) == link.address_fields);
        }
}

/* A frame ends only into attachments that hold it: every refused row is one step from an accepted
 * one. The frame is 64 x 64, its own pitch 256 bytes; DEPTH_BYTES is its depth's size. */
enum { VA = 0x40000000, DEPTH_BYTES = 0x4000 };
static const struct {
    bool fits;
    uint32_t bytes, depth_stride, depth_size;
    struct poulsback_frame_buffer target;
} ends[] = {
    /* the last row needs no padding */
    {true, 4, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 256, .size = 0x4000}},
    {false, 4, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 256, .size = 0x3fff}},
    {true, 4, 256, DEPTH_BYTES, {.gpu_va = VA, .stride = 512, .size = 63 * 512 + 256}},
    {false, 4, 256, DEPTH_BYTES, {.gpu_va = VA, .stride = 512, .size = 63 * 512 + 255}},
    {false, 4, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 512, .size = 0x8000}},
    {false, 4, 256, DEPTH_BYTES, {.gpu_va = VA, .stride = 128, .size = 0x8000}},
    {false, 4, 256, DEPTH_BYTES, {.gpu_va = VA, .stride = 320, .size = 0x8000}},
    {true, 4, 256, DEPTH_BYTES, {.gpu_va = VA, .stride = 8192, .size = 0x80000}},
    {false, 4, 256, DEPTH_BYTES, {.gpu_va = VA, .stride = 8320, .size = 0x90000}},
    /* the address: whole words below 4 GiB */
    {false, 4, 0, DEPTH_BYTES, {.gpu_va = VA + 1u, .stride = 256, .size = 0x4000}},
    {false, 4, 0, DEPTH_BYTES, {.gpu_va = 1ull << 32, .stride = 256, .size = 0x4000}},
    /* the 16-bit and MONO forms: whole rows of pixel pairs, 2048 pixels at most */
    {true, 2, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 132, .size = 132 * 64, .format = R565}},
    {false, 2, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 132, .size = 132 * 64 - 1, .format = R565}},
    {false, 2, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 130, .size = 0x4000, .format = R565}},
    {false, 2, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 124, .size = 0x4000, .format = R565}},
    {false, 2, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 0, .size = 0x4000, .format = R565}},
    {true, 1, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 2048, .size = 0x20000, .format = MONO8}},
    {false, 1, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 2050, .size = 0x21000, .format = MONO8}},
    {false, 1, 0, DEPTH_BYTES, {.gpu_va = VA, .stride = 64, .size = 0xfff, .format = MONO8}},
    /* a twiddled level: powers of two of at least 16 that hold the frame */
    {true, 4, 0, DEPTH_BYTES, {.gpu_va = VA, .size = 0x4000, .twiddled = true}},
    {false, 4, 0, DEPTH_BYTES, {.gpu_va = VA, .size = 0x3fff, .twiddled = true}},
    {false, 1, 0, DEPTH_BYTES, {.gpu_va = VA, .size = 0x4000, .twiddled = true, .format = MONO8}},
    {true,
     4,
     0,
     DEPTH_BYTES,
     {.gpu_va = VA, .size = 0x8000, .twiddled = true, .level_width = 128, .level_height = 64}},
    {false,
     4,
     0,
     DEPTH_BYTES,
     {.gpu_va = VA, .size = 0x8000, .twiddled = true, .level_width = 96, .level_height = 64}},
    {false,
     4,
     0,
     DEPTH_BYTES,
     {.gpu_va = VA, .size = 0x8000, .twiddled = true, .level_width = 64, .level_height = 96}},
    {false,
     4,
     0,
     DEPTH_BYTES,
     {.gpu_va = VA, .size = 0x8000, .twiddled = true, .level_width = 32, .level_height = 64}},
    {false,
     4,
     0,
     DEPTH_BYTES,
     {.gpu_va = VA, .size = 0x8000, .twiddled = true, .level_width = 64, .level_height = 32}},
    {false,
     4,
     0,
     DEPTH_BYTES,
     {.gpu_va = VA, .size = 0x8000, .twiddled = true, .level_width = 8, .level_height = 8}},
    /* the depth: its frame's bytes, and at a pitch of its own whole rows of that */
    {false, 4, 0, DEPTH_BYTES - 1, {.gpu_va = VA, .stride = 256, .size = 0x4000}},
    {true, 4, 512, 0x8000, {.gpu_va = VA, .stride = 256, .size = 0x4000}},
    {false, 4, 512, 0x7fff, {.gpu_va = VA, .stride = 256, .size = 0x4000}},
    {false, 4, 128, 0x8000, {.gpu_va = VA, .stride = 256, .size = 0x4000}},
    {false, 4, 320, 0x8000, {.gpu_va = VA, .stride = 256, .size = 0x4000}},
    {true, 4, 8192, 0x80000, {.gpu_va = VA, .stride = 256, .size = 0x4000}},
    {false, 4, 8320, 0x90000, {.gpu_va = VA, .stride = 256, .size = 0x4000}},
};

static void attachments(void)
{
    static const struct state fs = {.width = 64, .height = 64, .stride = 256};
    bool mixed_pitch, mip_tail;
    CHECK(poulsback_frame_depth_bytes(64, 64) == DEPTH_BYTES);
    for (unsigned i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
        const struct poulsback_frame_buffer depth = {
            .gpu_va = VA, .stride = ends[i].depth_stride, .size = ends[i].depth_size};
        if (end_fits(&fs, &ends[i].target, &depth, ends[i].bytes, &mixed_pitch, &mip_tail) !=
            ends[i].fits) {
            fprintf(stderr, "attachment row %u\n", i);
            exit(1);
        }
        ++checks;
    }
    /* a frame without depth: a box of wider rows, its last row's padding not needed */
    static const struct state box = {.width = 64, .height = 64, .stride = 256, .no_depth = true};
    const struct poulsback_frame_buffer none = {.gpu_va = VA, .size = DEPTH_BYTES};
    static const struct {
        bool fits, mixed;
        struct poulsback_frame_buffer target;
    } boxes[] = {
        {true, false, {.gpu_va = VA, .stride = 256, .size = 0x4000}},
        {true, true, {.gpu_va = VA + 128, .stride = 5504, .size = 63 * 5504 + 256}},
        {false, true, {.gpu_va = VA + 128, .stride = 5504, .size = 63 * 5504 + 255}},
        {true, true, {.gpu_va = VA, .stride = 8192, .size = 0x80000}},
        {false, false, {.gpu_va = VA, .stride = 8320, .size = 0x90000}},
        {false, false, {.gpu_va = VA, .stride = 320, .size = 0x8000}},
        {false, false, {.gpu_va = VA, .stride = 128, .size = 0x8000}},
        {true, false, {.gpu_va = VA, .stride = 512, .size = 0x8000, .format = R565}},
    };
    for (unsigned i = 0; i < sizeof(boxes) / sizeof(boxes[0]); i++)
        CHECK(end_fits(&box, &boxes[i].target, &none, boxes[i].target.format ? 2 : 4, &mixed_pitch,
                       &mip_tail) == boxes[i].fits &&
              mixed_pitch == boxes[i].mixed);
    /* below 16 pixels only a square level, and the frame is all of it */
    static const struct state wide = {.width = 16, .height = 8}, tail = {.width = 8, .height = 8},
                              part = {.width = 4, .height = 4};
    const struct poulsback_frame_buffer depth = {.gpu_va = VA, .size = DEPTH_BYTES};
    struct poulsback_frame_buffer level = {.gpu_va = VA, .size = 0x4000, .twiddled = true};
    CHECK(!end_fits(&wide, &level, &depth, 4, &mixed_pitch, &mip_tail));
    CHECK(end_fits(&tail, &level, &depth, 4, &mixed_pitch, &mip_tail) && mip_tail);
    level.level_width = level.level_height = 8;
    CHECK(!end_fits(&part, &level, &depth, 4, &mixed_pitch, &mip_tail));
}

int main(void)
{
    vm_layout();
    attachments();
    writer_edges();
    resolved_cursor();
    cpu_draw_refusal();
    prepare_past_groups();
    shape_refusals();
    misplaced_parts();
    background_buffers();
    background_targets();
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        const struct poulsback_frame_desc d = {.width = rows[i].width,
                                               .height = rows[i].height,
                                               .target = {.address = 0x1234000u,
                                                          .format = rows[i].format,
                                                          .row = rows[i].row,
                                                          .twiddled = rows[i].twiddled,
                                                          .tail = rows[i].tail,
                                                          .width = rows[i].level_width,
                                                          .height = rows[i].level_height}};
        uint32_t words[4];
        sgx535_frame_target(&d, words);
        for (unsigned k = 0; k < 4; k++)
            CHECK(words[k] == rows[i].words[k]);
    }
    printf("poulsback frame pbe: %u checks PASS\n", checks);
    return 0;
}
