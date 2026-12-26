// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer's PBE words (pbe_words). The writer's source is included because it builds
 * only inside the Mesa driver (the driver's own build sets SELFCHECK to 0). Besides them, the
 * writer's GPU-free edges run: a template reset waits for the GPU before it drops anything, a CPU
 * draw refuses a closed frame or a mesh it cannot write, and abort closes the open frame; the
 * prepared groups are taken through their cursor, a refused CPU draw takes back its ISP record,
 * and a prepare past GROUPS new groups keeps the ones it resolved. The functions of
 * poulsback_frame_gpu.c that the writer links against are stand-ins: every draw needs the room
 * plan, which admits everything, the ISP record takes STATE_STREAM and STATE_PDS bytes, and the
 * program preparation must not run. The suite also ties the builders' copies of the kernel's VA
 * layout and of SUBMIT_2D's surface limits to their owners. */
#define POULSBACK_SELFCHECK 0
#include "poulsback_frame.c"
#include "poulsback_vm_layout.h"
#include "sgx535_2d_encoder.h"
#include <stdio.h>

/* The builders' copies of the kernel's per-file SGX VA layout (poulsback_vm_layout.h, which the Mesa
 * build does not carry) are the kernel's values. */
_Static_assert(PDS_EXEC_BASE == POULSBACK_VM_PDS_EXEC_BASE, "PDS_EXEC_BASE");
_Static_assert(PARAMETER_VA == POULSBACK_VM_PARAM_VA && PARAMETER_VA == POULSBACK_VM_3D_REQ_BASE,
               "parameter buffer");
_Static_assert(CODE_VA == POULSBACK_VM_CODE_VA, "code windows");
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

static const struct {
    uint32_t width, height, level_width, level_height, stride, bytes, packmode;
    bool twiddled, tail;
    uint32_t words[4];
} rows[] = {
    /* rows: the stride in pairs of pixels less one, wider than the frame or its own */
    {64, 64, 0, 0, 256, 4, 0, false, false, {0x001f8000u, 0x1234000u, 0, 0x0003f03fu}},
    {65, 31, 0, 0, 384, 4, 0, false, false, {0x002f8000u, 0x1234000u, 0, 0x0001e040u}},
    {64, 64, 0, 0, 128, 2, 3, false, false, {0x301f8000u, 0x1234000u, 0, 0x0003f03fu}},
    {64, 64, 0, 0, 128, 1, 8, false, false, {0x803f8000u, 0x1234000u, 0, 0x0003f03fu}},
    {2048, 2048, 0, 0, 8192, 4, 0, false, false, {0x03ff8000u, 0x1234000u, 0, 0x007ff7ffu}},
    /* twiddled: the level's width, whatever the stride */
    {16, 16, 0, 0, 128, 4, 0, true, false, {0x08078000u, 0x1234000u, 0x00000000u, 0x0000f00fu}},
    {16, 16, 0, 0, 128, 2, 3, true, false, {0x38078000u, 0x1234000u, 0x00000000u, 0x0000f00fu}},
    {32, 32, 0, 0, 128, 4, 0, true, false, {0x080f8000u, 0x1234000u, 0x11000000u, 0x0001f01fu}},
    {64, 32, 0, 0, 256, 4, 0, true, false, {0x081f8000u, 0x1234000u, 0x21000000u, 0x0001f03fu}},
    /* a frame that covers a part of its level */
    {20, 17, 64, 128, 256, 4, 0, true, false, {0x081f8000u, 0x1234000u, 0x23000000u, 0x00010013u}},
    /* a sub-tile level (8 and below) takes one tile and has no size */
    {8, 8, 0, 0, 128, 4, 0, true, true, {0x08038000u, 0x1234000u, 0, 0x00007007u}},
    {4, 4, 0, 0, 128, 2, 5, true, true, {0x58018000u, 0x1234000u, 0, 0x00003003u}},
    {1, 1, 0, 0, 128, 4, 0, true, true, {0x08008000u, 0x1234000u, 0, 0}},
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
    static struct poulsback_frame_writer w;
    static struct state fs;
    static struct group a, b;
    static const poulsback_frame_shape shape; /* no deindexed mesh, no size */
    static const uint32_t clip[12];
    const struct poulsback_frame_vertices in = {.count = 3, .clip = clip};
    w.ops.idle = idle;
    a.t.built = b.t.built = true;
    fs.groups[0] = &a, fs.groups[1] = &b, fs.group_count = 2;
    fs.arena[0].count = 2, fs.arena[0].current = 1, fs.arena[0].used = 64;
    fs.arena[ARENAS - 1].used = 8;
    /* a failed wait keeps every template and arena */
    idle_result = -EIO;
    CHECK(state_reset_templates(&w, &fs) == -EIO && idle_calls == 1);
    CHECK(a.t.built && b.t.built);
    CHECK(fs.arena[0].current == 1 && fs.arena[0].used == 64 && fs.arena[ARENAS - 1].used == 8);
    /* after the wait: no template built, every arena from its first chunk (its chunks kept),
     * the groups kept */
    idle_result = 0;
    CHECK(!state_reset_templates(&w, &fs) && idle_calls == 2);
    CHECK(!a.t.built && !b.t.built);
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

/* A deindexed 64 x 64 window mesh of uniform colour UNIFORM. */
static void window_shape(poulsback_frame_shape *s, const uint32_t *uniform)
{
    memset(s, 0, sizeof(*s));
    s->scene.foreground.version = SGX535_WINDOW_MESH_CLIP_VERSION;
    s->scene.foreground.order = SGX535_WINDOW_MESH_DEINDEXED;
    s->scene.foreground.width = s->scene.foreground.height = 64;
    s->scene.foreground.uniform_word_count = 1;
    s->scene.foreground.uniforms = uniform;
}

/* A prepared operation's draws take their groups through a cursor of the next untaken entry: in
 * order each lookup starts at its own entry; out of order the cursor stays at the first untaken. A
 * draw without an entry voids those still untaken. */
static void resolved_cursor(void)
{
    static struct poulsback_frame_writer w;
    static struct group g[3];
    static poulsback_frame_shape shapes[3];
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
    static struct poulsback_frame_writer w;
    static struct state fs;
    static struct group g;
    static uint8_t stream[64];
    static const uint32_t clip[12], isp[6] = {1}, uniform[1];
    static poulsback_frame_shape shape;
    const struct poulsback_frame_vertices in = {
        .count = 3, .clip = clip, .isp = isp, .isp_groups = 1};
    window_shape(&shape, uniform);
    g.t.built = true;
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
    static struct poulsback_frame_writer w;
    static struct state fs;
    static poulsback_frame_shape shapes[ITEMS];
    static uint32_t uniforms[ITEMS];
    static struct poulsback_frame_prepare items[ITEMS];
    struct poulsback_frame_space space = {.items = items, .item_count = ITEMS, .objects = ITEMS};
    w.ops.idle = idle;
    w.open = true, w.fs = &fs;
    fs.width = fs.height = 64, fs.built = true;
    for (uint32_t i = 0; i < ITEMS; i++) {
        uniforms[i] = i;
        window_shape(&shapes[i], &uniforms[i]);
        items[i].shape = &shapes[i];
    }
    CHECK(poulsback_frame_prepare(&w, &space, items, ITEMS) == POULSBACK_PREPARE_NO_FIT);
    CHECK(fs.group_count == GROUPS && !w.prepared);
    for (uint32_t i = 0; i < GROUPS; i++) {
        CHECK(fs.groups[i]->uniforms[0] == i);
        free(fs.groups[i]);
    }
}

/* Each code window's vertex and pixel USE bank (code_bank), from the kernel's layout. */
static void vm_layout(void)
{
    for (uint32_t k = 0; k < POULSBACK_VM_CODE_WINDOWS; k++)
        for (uint32_t dm = 0; dm < 2; dm++) {
            const uint64_t va = POULSBACK_VM_CODE_VA + (uint64_t)k * POULSBACK_VM_CODE_BANK;
            CHECK(code_bank(va, dm) == 3u + 2u * k + dm);
            CHECK(code_bank(va + POULSBACK_VM_CODE_BANK - 4u, dm) == 3u + 2u * k + dm);
        }
}

int main(void)
{
    vm_layout();
    writer_edges();
    resolved_cursor();
    cpu_draw_refusal();
    prepare_past_groups();
    static struct state fs;
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        const struct poulsback_frame_buffer target = {.gpu_va = 0x1234000u,
                                                      .stride = rows[i].stride,
                                                      .twiddled = rows[i].twiddled,
                                                      .level_width = rows[i].level_width,
                                                      .level_height = rows[i].level_height};
        uint32_t words[4];
        fs.width = rows[i].width;
        fs.height = rows[i].height;
        pbe_words(&fs, &target, rows[i].bytes, rows[i].packmode, rows[i].tail, words);
        for (unsigned k = 0; k < 4; k++)
            CHECK(words[k] == rows[i].words[k]);
    }
    printf("poulsback frame pbe: %u checks PASS\n", checks);
    return 0;
}
