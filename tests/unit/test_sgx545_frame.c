// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX545's words of a frame (src/raster/sgx545/sgx545_frame_emit.c) against worked examples. CPU
 * only. */
#include "poulsback_frame_private.h"
#include "poulsback_regtable.h"
#include "poulsback_vm_layout.h"
#include "sgx_limm_fields.h"
#include "sgx_use_encode.h"
#include "test_frame_fakes.h"

static const struct sgx_frame_core *const core = &sgx545_frame_core;

static void links(void)
{
    struct poulsback_frame_bo bo = {.gpu_va = SGX_FRAME_CODE_VA, .size = 0x8000};
    CHECK(core->use_link(&bo, 0, 0) == 0xa && core->use_link(&bo, 0, 1) == 0);
    CHECK(core->use_link(&bo, 0x100, 0) == 0x20a);
    bo.gpu_va += 0x188000;
    CHECK(core->use_link(&bo, 8, 0) == 0x1001d && core->use_link(&bo, 8, 1) == 0x10013);
    CHECK(core->use_link(&bo, 4, 0) == SGX_FRAME_NO_LINK);
    CHECK(core->use_link(&bo, 0x8000, 0) == SGX_FRAME_NO_LINK);
    bo.gpu_va = SGX_FRAME_CODE_VA + 0x200000;
    CHECK(core->use_link(&bo, 0, 0) == SGX_FRAME_NO_LINK);
}
/* A kind has the same parts with a colour as without one, an unknown core has no writer, and the
 * kernel puts every image where a client may sample it. */
static void record(void)
{
    static const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    for (uint32_t i = 0; i < SGX_FRAME_PARTS; i++)
        CHECK(core->part[i].bytes[0] == core->part[i].bytes[1]);
    CHECK(poulsback_frame_writer_create(&ops, SGX_USE_CORES, &w) == -EINVAL);
    CHECK(core->texture_from == poulsback_vm_sgx545.images.start);
    CHECK(!sgx535_frame_core.texture_from);
}
static void state_programs(void)
{
    static const uint32_t sixteen[10] = {0,          0xfa440700, 0xa0000000, 0x28a1f001,
                                         0xa0000000, 0xfb23c000, 0,          0xff200000,
                                         0xa0200000, 0xfb274000};
    uint32_t words[2u * SGX_FRAME_EMIT_INSTRUCTIONS], entry[2];
    CHECK(core->emit_instructions == SGX_FRAME_EMIT_INSTRUCTIONS);
    core->emit_programs(words);
    CHECK(!memcmp(words + 150, sixteen, sizeof(sixteen)));
    for (uint32_t count = 1; count <= 16u; count++)
        CHECK(words[10u * (count - 1u) + 3u] == (0x28a10001u | (count - 1u) << 12));
    /* a program is EMIT_STEP on in the task's address, which counts instructions from bit 4 */
    CHECK(core->emit_step == 5u << 4);
    sgx_frame_state_entry(core, 0x0f100000, 14, false, entry);
    CHECK(entry[0] == 0x40f10000 && entry[1] == 0x0a022404);
    sgx_frame_state_entry(core, 0x0f100180, 4, false, entry);
    CHECK(entry[0] == 0x40f10018 && entry[1] == 0x0a022401);
    sgx_frame_state_entry(core, 0x0f100200, 2, true, entry);
    CHECK(entry[0] == 0x60f10020 && entry[1] == 0x0a022401);
}
/* The end program is what the compiler's encoder makes of its five instructions. */
static void end_program(void)
{
    static const struct sgx_use_instruction in[] = {
        {.opcode = SGX_USE_PHASE, .wait = SGX_USE_WAIT_LAST},
        {.opcode = SGX_USE_TEST,
         .alu = SGX_USE_ALU_XOR,
         .test = SGX_USE_TEST_NE,
         .src = {{0}, {SGX_USE_IMM, 0, 0}, {SGX_USE_IMM, 0, 0}}},
        {.opcode = SGX_USE_LD, .pred = 1, .src = {{SGX_USE_PA, 0, 0}, {SGX_USE_IMM, 0, 0}}},
        {.opcode = SGX_USE_WDF},
        {.opcode = SGX_USE_NOP, .end = 1}};
    enum { COUNT = sizeof(in) / sizeof(in[0]) };
    uint32_t words[2 * COUNT], count = 0;
    for (uint32_t i = 0; i < COUNT; i++) {
        struct sgx_use_instruction one = in[i];
        one.core = SGX_USE_SGX545;
        CHECK(sgx_use_append(words, &count, COUNT, &one) == SGX_USE_OK);
    }
    CHECK(core->end_instructions == COUNT);
    CHECK(!memcmp(core->end_program, words, sizeof(words)));
}
static void lists(void)
{
    static const struct {
        uint32_t inputs, outputs, temps, constants, vertices, partition, sizes;
    } cases[] = {{4, 4, 0, 0, 16, 16, 0x01c00080},    {8, 8, 0, 0, 16, 16, 0x02c00100},
                 {10, 10, 8, 16, 16, 10, 0x03c00180}, {16, 20, 24, 64, 16, 6, 0x05c00200},
                 {40, 44, 40, 128, 9, 2, 0x0b400500}, {16, 8, 64, 128, 6, 6, 0x02c00200},
                 {32, 8, 0, 128, 14, 14, 0x02c00400}};
    struct poulsback_frame_gpu_draw d = {.count = 6, .index_address = 0x0f200010};
    const struct sgx_frame_constants constants = {0x0f100100, 8};
    uint32_t list[SGX_FRAME_GPU_LIST_WORDS];
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct sgx_frame_vertex_task v = {cases[i].inputs, cases[i].outputs, cases[i].temps,
                                                8, 0x0f100140};
        d.constant_count = cases[i].constants;
        CHECK(core->gpu_draw(&d, &v, &constants, list) == 7);
        CHECK(list[2] == 0x80400006 && list[3] == 0x0f200010);
        CHECK(list[4] == (cases[i].vertices - 1u) << 28);
        CHECK(list[5] == ((cases[i].partition - 1u) << 28 | 0x00f10014u));
        CHECK(list[6] == (cases[i].sizes | 2u));
    }
    /* the constants' entry, and the kinds of primitive */
    const struct sgx_frame_vertex_task v = {4, 4, 0, 8, 0x0f100140};
    d.constant_count = 16;
    core->gpu_draw(&d, &v, &constants, list);
    CHECK(list[0] == 0x40f10010 && list[1] == 0x0800e104);
    /* the core still has them */
    CHECK(core->gpu_draw(&d, &v, NULL, list) == 5 && list[0] == 0x80400006);
    const struct poulsback_frame_fragment base = {.base = true};
    d.lines = true, d.index32 = true, d.flat = true, d.fragment = &base;
    core->gpu_draw(&d, &v, &constants, list);
    CHECK(list[2] == 0x84400006 && list[4] == 0xf5000000);
    d.lines = false, d.index32 = false, d.edges = true;
    core->gpu_draw(&d, &v, &constants, list);
    CHECK(list[2] == 0x94400006 && list[4] == 0xf4000000);
    d.edges = d.flat = false, d.points = true;
    core->gpu_draw(&d, &v, &constants, list);
    CHECK(list[2] == 0x88400006 && list[4] == 0xf0000000);
}
static void output_words(void)
{
    const struct poulsback_frame_shape s = {.cull = POULSBACK_FRAME_CULL_CCW};
    struct poulsback_frame_fragment f = {.base = true};
    struct poulsback_frame_gpu_draw d = {.tc_count = 1, .tc = {2}};
    const uint32_t smooth = 0x07c00800, flat = 0x05c00800; /* set 1 */
    uint32_t w[SGX_FRAME_OUTPUT_WORDS];
    /* a position and a coordinate */
    CHECK(core->outputs(&s, &d, w) == 6 && w[0] == 0x00063000 && w[1] == 2 && w[2] == 0x622);
    /* a colour before it, smooth and flat */
    d = (struct poulsback_frame_gpu_draw){
        .fragment = &f, .color = true, .tc_count = 2, .tc = {4, 2}};
    CHECK(core->outputs(&s, &d, w) == 10 && w[0] == 0x000a3800 && w[1] == 0x15 && w[2] == 0x1622);
    d.flat = true;
    CHECK(core->outputs(&s, &d, w) == 10 && w[0] == 0x000a3800 && w[1] == 0x15 && w[2] == 0x13a2);
    /* the colour alone, and with a point's size, which has no entry of its own */
    d.tc_count = 0, d.flat = false;
    CHECK(core->outputs(&s, &d, w) == 8 && w[0] == 0x00083800 && w[1] == 5 && w[2] == 0x622);
    d.points = true;
    CHECK(core->outputs(&s, &d, w) == 9 && w[0] == 0x00093900 && w[1] == 5 && w[2] == 0x622);
    /* a colour that is the first coordinate, smooth and flat; a program to take it is a must */
    f = (struct poulsback_frame_fragment){.iteration_count = 1, .iteration = {0x07c00800}};
    d = (struct poulsback_frame_gpu_draw){.fragment = &f, .color = true};
    CHECK(core->outputs(&s, &d, w) == 8 && w[0] == 0x00083000 && w[1] == 5 && w[2] == 0x622);
    d.fragment = NULL;
    CHECK(!core->outputs(&s, &d, w));
    /* a flat colour that is not BASE: no program can take the only set, or a flat one of several */
    d.fragment = &f, d.flat = true;
    CHECK(core->outputs(&s, &d, w) == 8 && w[0] == 0x00083000 && w[1] == 5 && w[2] == 0x222);
    CHECK(!core->pixel_inputs(&smooth, 1, w) && !core->pixel_inputs(&flat, 1, w));
    /* a program that iterates nothing leaves it as in a smooth draw */
    f.iteration_count = 0;
    CHECK(core->outputs(&s, &d, w) == 8 && w[0] == 0x00083000 && w[1] == 5 && w[2] == 0x622);
    CHECK(core->pixel_inputs(NULL, 0, w));
    f.iteration_count = 1;
    d.tc_count = 2, d.tc[0] = 4, d.tc[1] = 2;
    CHECK(core->outputs(&s, &d, w) == 10 && w[0] == 0x000a3000 && w[1] == 0x15 && w[2] == 0x1622);
    CHECK(core->pixel_inputs(&smooth, 1, w) && !core->pixel_inputs(&flat, 1, w));
    /* nor is a flat draw without a program a fault here */
    d.flat = true, d.color = false, d.fragment = NULL;
    CHECK(core->outputs(&s, &d, w) == 10);
    /* BASE that the program takes flat in a smooth draw */
    f = (struct poulsback_frame_fragment){
        .base = true, .iteration_count = 1, .iteration = {0x05c10000}};
    d = (struct poulsback_frame_gpu_draw){.fragment = &f, .color = true};
    CHECK(core->outputs(&s, &d, w) == 8 && w[0] == 0x00083800 && w[1] == 5 && w[2] == 0x3a2);
    /* two flat colours, alone and before a coordinate; each is one of the coordinates by name */
    f = (struct poulsback_frame_fragment){.base = 2};
    d = (struct poulsback_frame_gpu_draw){
        .fragment = &f, .color = true, .flat = true, .tc_count = 2, .tc = {4, 4, 2}};
    CHECK(core->outputs(&s, &d, w) == 12 && w[0] == 0x000c3c00 && w[1] == 0x2d && w[2] == 0x3a2);
    d.tc_count = 3;
    CHECK(core->outputs(&s, &d, w) == 14 && w[0] == 0x000e3c00 && w[1] == 0xad && w[2] == 0x43a2);
    CHECK(core->pixel_inputs((const uint32_t[]){0x05c10000, 0x05c10800, 0x07400800}, 3, w));
    CHECK(!sgx535_frame_core.outputs(&s, &d, w));
    d.tc_count = 1;
    CHECK(!core->outputs(&s, &d, w));
    d.tc_count = 0;
    CHECK(!core->outputs(&s, &d, w));
    d.tc_count = 2, d.tc[1] = 3;
    CHECK(!core->outputs(&s, &d, w));
    d.tc[1] = 4, f.base = 3;
    CHECK(!core->outputs(&s, &d, w));
    /* every coordinate there is */
    d = (struct poulsback_frame_gpu_draw){.tc_count = POULSBACK_FRAME_TCS,
                                          .tc = {1, 2, 3, 4, 1, 2, 3, 4, 1, 4}};
    CHECK(core->outputs(&s, &d, w) == 29 && w[0] == 0x001d3000 && w[2] == 0x15555622);
    CHECK(w[1] == (1u | 2u << 3 | 3u << 6 | 5u << 9 | 1u << 12 | 2u << 15 | 3u << 18 | 5u << 21 |
                   1u << 24 | 5u << 27));
    /* no colour to be the first, and one of three components */
    f = (struct poulsback_frame_fragment){.base = true};
    d = (struct poulsback_frame_gpu_draw){.fragment = &f};
    CHECK(!core->outputs(&s, &d, w));
    d.color = true, d.tc_count = 1, d.tc[0] = 3;
    CHECK(!core->outputs(&s, &d, w));
}
/* The distances of clip planes: a dword each behind the coordinates, one size for up to four. */
static void plane_words(void)
{
    static const uint8_t size[9] = {0, 1, 2, 3, 5, 5 | 1 << 3, 5 | 2 << 3, 5 | 3 << 3, 5 | 5 << 3};
    const struct poulsback_frame_shape s = {.cull = POULSBACK_FRAME_CULL_CCW};
    struct poulsback_frame_fragment f = {.base = 0};
    struct poulsback_frame_gpu_draw d = {.fragment = &f};
    uint32_t w[SGX_FRAME_OUTPUT_WORDS];
    for (uint32_t n = 1; n <= 8; n++) {
        d.clip_planes = (uint8_t)n;
        CHECK(core->outputs(&s, &d, w) == 4 + n && w[1] == size[n] && w[2] == 0x222);
        CHECK(w[0] == ((0x00043000u + (n << 16)) | ((1u << n) - 1u)));
    }
    /* before a point's size */
    d.clip_planes = 1, d.points = true;
    CHECK(core->outputs(&s, &d, w) == 6 && w[0] == 0x00063101 && w[1] == 1 && w[2] == 0x222);
    /* behind a coordinate, which alone an iteration can take */
    d.points = false, d.tc_count = 1, d.tc[0] = 2;
    CHECK(core->outputs(&s, &d, w) == 7 && w[0] == 0x00073001 && w[1] == 0x0a && w[2] == 0x622);
    CHECK(core->pixel_inputs((const uint32_t[]){0x07400800}, 1, w));
    CHECK(!core->pixel_inputs((const uint32_t[]){0x07001000}, 1, w));
    CHECK(!core->pixel_inputs((const uint32_t[]){0x05001000}, 1, w));
    /* behind a flat colour, by itself and as the first of the coordinates */
    f.base = 1, d.color = true, d.flat = true, d.tc_count = 0, d.clip_planes = 5;
    CHECK(core->outputs(&s, &d, w) == 13 && w[0] == 0x000d381f && w[1] == 0x6d && w[2] == 0x3a2);
    d.tc_count = 2, d.tc[0] = 4, d.tc[1] = 2;
    CHECK(core->outputs(&s, &d, w) == 15 && w[0] == 0x000f381f && w[1] == 0x355 && w[2] == 0x13a2);
    /* as many sizes as there are, and one more */
    f.base = 0;
    d = (struct poulsback_frame_gpu_draw){.fragment = &f, .tc_count = 9, .clip_planes = 4};
    memset(d.tc, 1, sizeof(d.tc));
    CHECK(core->outputs(&s, &d, w) == 17 && w[1] == (0111111111 | 5u << 27));
    d.clip_planes = 5;
    CHECK(!core->outputs(&s, &d, w));
    d.tc_count = 10, d.clip_planes = 1;
    CHECK(!core->outputs(&s, &d, w));
}

/* ---- what a draw sends of what the core may still have ---- */

enum {
    STATE = 1,
    OWN_STATE = 2,
    CONSTANTS = 4,
    LIST = 8,
    CPU_LIST = 16,
    CLEAN = 32,
    LIST_WORDS = 5
};
/* beside KEPT_KIND and KEPT_STATE */
enum { SAME_CONSTANTS = 4 };
/* A buffer whose programs are not held against the SGX535's code check. */
static int alloc(void *data, uint32_t bo_class, uint64_t bytes, struct poulsback_frame_bo *out)
{
    const int ret = fake_alloc(data, bo_class, bytes, out);
    free(fakes[fake_count - 1u].stored);
    fakes[fake_count - 1u].stored = NULL;
    out->code = NULL;
    return ret;
}
/* The plain program, for USE. */
static struct poulsback_frame_gpu_program program_of(enum sgx_use_core use)
{
    struct poulsback_frame_gpu_program p = program(false, 7);
    p.core = (uint8_t)use;
    return p;
}

static uint32_t stream_words; /* of the draws, in the stream that stream_parts() read last */
/* The parts of the stream of the frame's draws, one word of the enum's bits for each. */
static uint32_t stream_parts(struct poulsback_frame_writer *w, uint32_t *parts, uint32_t most)
{
    const struct poulsback_frame_buffer
        target = {.handle = 1, .stride = 256, .gpu_va = 0x68100000u, .size = 1u << 20},
        depth = {.handle = 2, .size = 1u << 20, .no_depth_store = true, .nostore_split = true};
    static struct poulsback_frame_job job;
    const uint32_t *at = NULL, draws = w->draw_count;
    uint32_t n = 0;
    CHECK(!poulsback_frame_end(w, &target, &depth, &job) && draws <= most);
    for (uint32_t i = 0; i < job.ta_count; i++)
        if (job.ta[i].offset == 0x238)
            at = (const uint32_t *)(const void *)(w->pds.map + job.ta[i].bo_offset +
                                                  4u * core->header_words);
    CHECK(at);
    const uint32_t *const first = at;
    for (memset(parts, 0, most * 4u); n < draws;) {
        if (at[0] >> 30 == 1u) {
            const bool constants = (at[1] & 7u << 13) == 7u << 13;
            const uint32_t own = w->draws[n].kept == KEPT_KIND ? OWN_STATE : STATE;
            const uint32_t part = constants ? CONSTANTS : parts[n] & own ? OWN_STATE : own;
            CHECK(!(parts[n] & (part | CONSTANTS)));
            parts[n] |= part;
            at += 2;
        } else if (at[0] & 1u << 23) { /* the triangle after points: a list that sets the count */
            CHECK(parts[n] == (STATE | CONSTANTS) && w->draws[n].kept == AFTER_POINTS);
            CHECK(!memcmp(at - 4, w->fs->words.after_points, 4u * core->after_points_words));
            parts[n] = CLEAN, at += LIST_WORDS + 1u;
        } else {
            CHECK(at[0] >> 30 == 2u);
            parts[n] |= w->draws[n].gpu ? LIST : CPU_LIST;
            n++, at += LIST_WORDS;
        }
    }
    CHECK(at[0] >> 29 == 3u);
    stream_words = (uint32_t)(at - first);
    return n;
}
static void changes(void)
{
    static const struct poulsback_frame_bo_ops ops = {NULL, alloc, fake_free, fake_idle};
    static const uint32_t data[2][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
    static const uint32_t clip[12] = {0, 0,           0, 0x3f800000u, 0, 0,
                                      0, 0x3f800000u, 0, 0,           0, 0x3f800000u};
    static const struct {
        uint32_t constants, own, count, cull;
        enum { TRIANGLES, BY_CPU, DOTS, LINES } kind;
        uint32_t parts, kept; /* all parts, and which it need not send */
    } draws[] = {
        {0, 0, 3, 0, TRIANGLES, STATE, 0},
        {0, 0, 6, 0, TRIANGLES, STATE, SAME_CONSTANTS | KEPT_KIND | KEPT_STATE},
        {1, 0, 6, 0, TRIANGLES, STATE, KEPT_KIND | KEPT_STATE},
        {1, 1, 6, 0, TRIANGLES, STATE | OWN_STATE, SAME_CONSTANTS | KEPT_KIND},
        {1, 1, 3, 0, TRIANGLES, STATE | OWN_STATE, SAME_CONSTANTS | KEPT_KIND | KEPT_STATE},
        {0, 2, 3, 0, TRIANGLES, STATE | OWN_STATE, KEPT_KIND},
        /* the draw before sent another ISP word, which this one leaves to the group */
        {0, 0, 3, 0, TRIANGLES, STATE, SAME_CONSTANTS},
        {0, 0, 3, 1, TRIANGLES, STATE, SAME_CONSTANTS},
        {0, 0, 3, 1, BY_CPU, STATE | CONSTANTS | CPU_LIST, 0},
        {0, 0, 3, 1, TRIANGLES, STATE, 0},
        /* groups that the next draw sends, too, and one that it does not */
        {0, 1, 3, 1, TRIANGLES, STATE | OWN_STATE, SAME_CONSTANTS | KEPT_KIND},
        {0, 3, 3, 1, TRIANGLES, STATE | OWN_STATE, SAME_CONSTANTS | KEPT_KIND},
        {0, 1, 3, 1, TRIANGLES, STATE | OWN_STATE, SAME_CONSTANTS},
        /* points, more of them, and what follows: only the first triangles have CLEAN before them, and
         * they send everything */
        {0, 1, 2, 1, DOTS, STATE | OWN_STATE, SAME_CONSTANTS | KEPT_KIND},
        {0, 1, 5, 1, DOTS, STATE | OWN_STATE, SAME_CONSTANTS | KEPT_KIND | KEPT_STATE},
        {0, 0, 3, 1, TRIANGLES, CLEAN | STATE, 0},
        {0, 0, 3, 1, TRIANGLES, STATE, SAME_CONSTANTS | KEPT_KIND | KEPT_STATE},
        {0, 1, 1, 1, DOTS, STATE | OWN_STATE, SAME_CONSTANTS | KEPT_KIND},
        {0, 0, 3, 1, BY_CPU, STATE | CONSTANTS | CPU_LIST, 0},
        {0, 1, 3, 1, TRIANGLES, CLEAN | STATE | OWN_STATE, 0},
        /* lines need it, too */
        {0, 1, 1, 1, DOTS, STATE | OWN_STATE, SAME_CONSTANTS | KEPT_KIND},
        {0, 0, 2, 1, LINES, CLEAN | STATE, 0},
        /* none at the end, nor in the next frame, which opens with a triangle */
        {0, 1, 1, 1, DOTS, STATE | OWN_STATE, SAME_CONSTANTS | KEPT_KIND},
    };
    enum { DRAWS = sizeof(draws) / sizeof(draws[0]) };
    const struct poulsback_frame_vertices v = {.count = 3, .clip = clip};
    const struct poulsback_frame_fragment own[] = {
        {.id = 8, .isp_groups = 1, .isp = {0x100}, .core = SGX_USE_SGX545},
        {.id = 9, .isp_groups = 1, .isp = {0x200}, .core = SGX_USE_SGX545},
        {.id = 9, .generation = 1, .isp_groups = 3, .isp = {0x200, 0xf0}, .core = SGX_USE_SGX545}};
    const struct poulsback_frame_gpu_program p = program_of(SGX_USE_SGX545);
    struct poulsback_frame_bo pds, vertices, background[2];
    struct poulsback_frame_writer *w;
    fake_reset();
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX545, &w));
    CHECK(w->core == core);
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &vertices));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &background[0]));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &background[1]));
    /* each frame starts anew */
    for (uint32_t frame = 0; frame < 2; frame++) {
        uint32_t parts[DRAWS];
        poulsback_frame_begin(w, &pds, &vertices, &background[0], &background[1]);
        for (uint32_t i = 0; i < DRAWS; i++) {
            struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
            const struct poulsback_frame_gpu_draw d = {
                .program = &p,
                .fragment = draws[i].own ? &own[draws[i].own - 1u] : NULL,
                .element_count = 1,
                .element = {{7, 0x68000000u, 4, 16}},
                .constants = data[draws[i].constants],
                .constant_count = 4,
                .constants_serial = 1u + draws[i].constants,
                .index_handle = 7,
                .index_address = 0x68010000u,
                .count = draws[i].count,
                .points = draws[i].kind == DOTS,
                .lines = draws[i].kind == LINES};
            s.cull = draws[i].cull;
            CHECK(!(draws[i].kind == BY_CPU ? prepared_draw(w, &s, &v)
                                            : prepared_draw_gpu(w, &s, &d)));
        }
        CHECK(stream_parts(w, parts, DRAWS) == DRAWS);
        CHECK(w->place[0].id == NOP_END_ID);
        CHECK(!memcmp(w->program[w->place[0].chunk].map + w->place[0].offset, core->end_program,
                      sizeof(core->end_program)));
        for (uint32_t i = 0; i < DRAWS; i++) {
            const uint32_t kept = draws[i].kept;
            uint32_t want = draws[i].parts | (draws[i].kind == BY_CPU ? 0u : CONSTANTS | LIST);
            want &= ~(kept & SAME_CONSTANTS ? CONSTANTS : 0u);
            want &= ~(kept & KEPT_STATE ? STATE | OWN_STATE : kept & KEPT_KIND ? STATE : 0u);
            CHECK(parts[i] == want);
        }
    }
    /* the words of whole frames: a first draw is one of 11, a draw like the one before of 5, points
     * after triangles of 7, and triangles after points of 11 behind the 10 of their own */
    static const struct {
        const char *draws; /* P: points, T: triangles */
        uint32_t clean, words;
    } frames[] = {{"TT", 0, 11 + 5},
                  {"TPP", 0, 11 + 7 + 5},
                  {"PPTT", 1, 11 + 5 + 10 + 11 + 5},
                  {"PTPT", 2, 11 + 10 + 11 + 7 + 10 + 11},
                  {"PTPTP", 2, 11 + 10 + 11 + 7 + 10 + 11 + 7}};
    const struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    struct poulsback_frame_gpu_draw turns[2]; /* triangles, points */
    for (uint32_t i = 0; i < 2; i++)
        turns[i] = (struct poulsback_frame_gpu_draw){.program = &p,
                                                     .fragment = &own[i],
                                                     .element_count = 1,
                                                     .element = {{7, 0x68000000u, 4, 16}},
                                                     .constants = data[0],
                                                     .constant_count = 4,
                                                     .constants_serial = 1,
                                                     .index_handle = 7,
                                                     .index_address = 0x68010000u,
                                                     .count = 3,
                                                     .points = i};
    uint32_t parts[POULSBACK_FRAME_MAX_DRAWS], count, clean;
    for (uint32_t f = 0; f < sizeof(frames) / sizeof(frames[0]); f++) {
        poulsback_frame_begin(w, &pds, &vertices, &background[0], &background[1]);
        for (count = 0; frames[f].draws[count]; count++)
            CHECK(!prepared_draw_gpu(w, &s, &turns[frames[f].draws[count] == 'P']));
        CHECK(stream_parts(w, parts, POULSBACK_FRAME_MAX_DRAWS) == count);
        for (clean = 0; count--;)
            clean += (parts[count] & CLEAN) != 0;
        CHECK(clean == frames[f].clean && stream_words == frames[f].words);
    }
    /* Each draw is charged as one that sends everything. The triangle after points may pass the
     * window's end, but not in the middle of a list. */
    static const uint32_t window[] = {52, 104, 196, 248}; /* after each draw */
    const struct poulsback_frame_prepare pair[2] = {{.shape = &s, .gpu = &turns[0]},
                                                    {.shape = &s, .gpu = &turns[0]}};
    poulsback_frame_begin(w, &pds, &vertices, &background[0], &background[1]);
    for (uint32_t i = 0; i < 4; i++) {
        CHECK(!prepared_draw_gpu(w, &s, &turns[i % 2u]));
        CHECK(w->window_bytes == window[i]);
        CHECK(w->after_points_bytes == (i < 2 ? 0 : 40u) && w->points == i % 2u);
        for (uint32_t n = 1; n <= 2; n++) {
            const struct poulsback_frame_space list = {
                .items = pair, .item_count = n, .objects = n};
            const uint32_t most = TA_WINDOW - n * WINDOW_GPU_DRAW - (n > 1 && w->points ? 40u : 0);
            const uint32_t now = w->window_bytes;
            uint32_t bytes[2];
            w->window_bytes = most;
            CHECK(poulsback_frame_room(w, &list));
            w->window_bytes = most + 1u;
            CHECK(!poulsback_frame_room(w, &list));
            w->window_bytes = TA_WINDOW + 40u;
            CHECK(!poulsback_frame_room(w, &list));
            CHECK(!poulsback_frame_space_quick(w, &list, &bytes[0], &bytes[1]));
            w->window_bytes = now;
        }
    }
    /* one of points and triangles in turn that takes all that it can has room for its stream */
    poulsback_frame_begin(w, &pds, &vertices, &background[0], &background[1]);
    for (count = 0;; count++) {
        const struct poulsback_frame_gpu_draw *const d = &turns[!(count % 2u)];
        const struct poulsback_frame_prepare item = {.shape = &s, .gpu = d};
        const struct poulsback_frame_space one = {.items = &item, .item_count = 1, .objects = 1};
        if (!poulsback_frame_room(w, &one))
            break;
        CHECK(!prepared_draw_gpu(w, &s, d));
    }
    CHECK(count > 100 && stream_parts(w, parts, POULSBACK_FRAME_MAX_DRAWS) == count);
    for (uint32_t i = 2; i < count; i++)
        CHECK((parts[i] & CLEAN) == (i % 2u ? CLEAN : 0u));
    poulsback_frame_writer_destroy(w);
}
/* A refused draw between two draws of the same constants: the program of its own that it built takes
 * no later draw's place. */
static void refused(enum sgx_use_core use)
{
    static const struct poulsback_frame_bo_ops ops = {NULL, alloc, fake_free, fake_idle};
    static const uint32_t data[2][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
    static const uint8_t order[] = {0, 1, 0, 1, 1};
    const struct poulsback_frame_fragment bad = {.id = 8, .isp_groups = 2, .core = (uint8_t)use};
    const struct poulsback_frame_gpu_program p = program_of(use);
    const struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    struct poulsback_frame_bo pds, vertices, background[2];
    struct poulsback_frame_writer *w;
    fake_reset();
    CHECK(!poulsback_frame_writer_create(&ops, use, &w));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &vertices));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &background[0]));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &background[1]));
    poulsback_frame_begin(w, &pds, &vertices, &background[0], &background[1]);
    for (uint32_t i = 0; i < sizeof(order); i++) {
        const uint32_t draws = w->draw_count, built = w->gpu_pds_bytes;
        const bool refuse = i == 1u;
        const struct poulsback_frame_gpu_draw d = {.program = &p,
                                                   .fragment = refuse ? &bad : NULL,
                                                   .element_count = 1,
                                                   .element = {{7, 0x68000000u, 4, 16}},
                                                   .constants = data[order[i]],
                                                   .constant_count = 4,
                                                   .constants_serial = 1u + order[i],
                                                   .index_handle = 7,
                                                   .index_address = 0x68010000u,
                                                   .count = 3};
        CHECK(!prepared_draw_gpu(w, &s, &d) == !refuse);
        CHECK(w->draw_count == draws + !refuse && (!refuse || w->gpu_pds_bytes == built));
        if (refuse)
            continue;
        const uint8_t *load = fake_bytes(w->secondary.at.pds, 4), *loaded;
        uint32_t source;
        CHECK(load);
        memcpy(&source, load, 4);
        loaded = fake_bytes(source, 16);
        CHECK(loaded && !memcmp(loaded, data[order[i]], 16));
        CHECK(w->secondary.serial == d.constants_serial);
    }
    poulsback_frame_writer_destroy(w);
}

/* ---- a whole frame ---- */

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define WIDTH 256u
#define HEIGHT 240u
#define TARGET_VA 0x68100000u
static void words_at(uint64_t va, uint32_t *words, uint32_t count)
{
    const uint8_t *bytes = fake_bytes(va, 4u * count);
    CHECK(bytes);
    memcpy(words, bytes, 4u * (size_t)count);
}
static void same(uint64_t va, const uint32_t *words, uint32_t count)
{
    uint32_t found[64];
    CHECK(count <= COUNT(found));
    words_at(va, found, count);
    for (uint32_t i = 0; i < count; i++)
        if (found[i] != words[i])
            fprintf(stderr, "word %u of %#llx: %08x, not %08x\n", i, (unsigned long long)va,
                    found[i], words[i]);
    CHECK(!memcmp(found, words, 4u * (size_t)count));
}
#define SAME(va, ...)                                                                              \
    same(va, (const uint32_t[]){__VA_ARGS__}, COUNT(((const uint32_t[]){__VA_ARGS__})))
/* Where a USE program is that a task's first word names. */
static uint64_t code_at(uint32_t link)
{
    const uint32_t bank = link & 15u;
    return SGX_FRAME_CODE_VA + (bank >= 10u ? bank - 10u : bank) * 0x80000u +
           (link >> 4 & 0xffffu) * 8u;
}
/* The task of a PDS program that loads COUNT dwords from *SOURCE, or none, and starts it. */
static uint64_t task_at(uint64_t pds, uint32_t count, uint64_t *source, uint32_t second)
{
    uint32_t w[11];
    CHECK(!(pds & 31u));
    if (!count) {
        words_at(pds, w, 6);
        CHECK(w[1] == second && !w[2] && !w[3] && w[4] == 0x07000345 && w[5] == 0xaf000000);
        return code_at(w[0]);
    }
    words_at(pds, w, 11);
    CHECK(w[1] == count - 1u && !w[2] && !w[3] && w[5] == second && !w[6] && !w[7]);
    CHECK(w[8] == 0x07030223 && w[9] == 0x07040345 && w[10] == 0xaf000000);
    *source = w[0];
    return code_at(w[4]);
}
static uint64_t pds_at(uint32_t word)
{
    CHECK(word >> 26 == 1u);
    return SGX_FRAME_PDS_EXEC_BASE + ((uint64_t)(word & 0xffffffu) << 4);
}
/* The record of COUNT dwords that a STATE entry's task sends. */
static uint64_t record_at(const uint32_t entry[2], uint32_t count, bool last)
{
    uint64_t record = 0;
    CHECK(entry[0] >> 28 == (last ? 6u : 4u));
    CHECK(entry[1] == (0x0a020400u | (last ? 2u : 1u) << 13 | (count + 3u) / 4u));
    SAME(task_at((uint64_t)(entry[0] & 0x0fffffffu) << 4, count, &record, 0), 0, 0xfa440700,
         0xa0000000, 0x28a10001 | (count - 1u) << 12, 0xa0000000, 0xfb23c000, 0, 0xff200000,
         0xa0200000, 0xfb274000);
    return record;
}
/* The entry of a draw without constants: it runs a task, too. */
static void idle_entry(const uint32_t entry[2], bool last)
{
    CHECK(entry[0] >> 28 == (last ? 6u : 4u) && entry[1] == 0x0400e100);
    SAME(task_at((uint64_t)(entry[0] & 0x0fffffffu) << 4, 0, NULL, 0), 0, 0xfa4c0700);
}
/* A pixel state's three words: no constants, whose program starts a task that ends, no attributes
 * and a program of one colour. */
static void colour_state(const uint32_t state[3], uint32_t argb)
{
    SAME(task_at(pds_at(state[0]), 0, NULL, 4), 0, 0xfa440700, 0, 0xf8040140);
    CHECK(state[1] == 0x00030000);
    SAME(task_at(pds_at(state[2]), 0, NULL, 4), 0, 0xfa440700, argb & 0x1fffffu,
         0xfca40001 | (argb >> 21 & 0x1fu) << 4 | argb >> 26 << 12);
}
static uint64_t reg_at(const struct poulsback_frame_job *job, const struct poulsback_submit_reg *r)
{
    for (uint32_t i = 0; i < fake_count && r->bo; i++)
        if (fakes[i].handle == job->bos[r->bo - 1u].handle)
            return fakes[i].va + r->bo_offset;
    return 0;
}
/* The kernel takes the COUNT registers REGS of JOB, by its own table for this core, and misses none. */
static void admitted(const struct poulsback_frame_job *job, enum poulsback_reg_phase phase,
                     const struct poulsback_submit_reg *regs, uint32_t count)
{
    const struct poulsback_reg_table *const table = &poulsback_registers_sgx545[phase];
    uint32_t seen = 0, value;
    for (uint32_t i = 0; i < count; i++) {
        const struct poulsback_reg_request r = {.offset = regs[i].offset,
                                                .value = regs[i].value,
                                                .has_va = regs[i].bo != 0,
                                                .va = reg_at(job, &regs[i]),
                                                .raster_only = job->raster_only};
        CHECK(poulsback_reg_resolve(table, &r, &seen, &value) == POULSBACK_REG_OK);
    }
    CHECK(poulsback_reg_complete(table, seen));
}
/* JOB's registers; SAMPLED: its background is a texture, drawn in every tile. */
static void registers(const struct poulsback_frame_job *job, bool sampled, uint64_t *stream,
                      uint64_t *event, uint64_t *object)
{
    enum { PLANES = 1 << 20 | (WIDTH / 32 - 1) << 3 }; /* given, neither loaded nor stored */
    static const uint32_t ta[][2] = {
        {0x238, 0}, {0x218, 0x01400000}, {0x23c, 0xa2}, {0x240, 0x358637bd}, {0x244, 0x358637bd}};
    static const uint32_t raster[][2] = {
        {0x414, 0xf0000}, {0xa5c, 0}, {0x4c4, 0}, {0xcb0, 0},      {0x400, 0x80},
        {0x41c, 0},       {0x420, 0}, {0x424, 0}, {0x480, PLANES}, {0x484, 0},
        {0x488, 0},       {0x48c, 0}, {0x490, 0}, {0x4bc, 0x300},  {0x4b8, 0x3f800000},
        {0x4dc, 0},       {0xa60, 4}, {0xa64, 1}};
    CHECK(job->ta_count == (job->raster_only ? 0 : COUNT(ta)) &&
          job->raster_count == COUNT(raster));
    if (!job->raster_only)
        admitted(job, POULSBACK_REG_TA, job->ta, job->ta_count);
    admitted(job, POULSBACK_REG_RASTER, job->raster, job->raster_count);
    for (uint32_t i = 0; i < job->ta_count; i++)
        CHECK(job->ta[i].offset == ta[i][0] && job->ta[i].value == ta[i][1] &&
              !job->ta[i].bo == (ta[i][0] != 0x238));
    *stream = job->ta_count ? reg_at(job, &job->ta[0]) : 0;
    for (uint32_t i = 0; i < COUNT(raster); i++) {
        const uint32_t offset = raster[i][0];
        const bool plane = offset == 0x484 || offset == 0x488;
        const bool address =
            offset == 0xcb0 || offset == 0x4c4 || offset == 0xa5c || (plane && !job->raster_only);
        const uint32_t more = !sampled          ? 0
                              : offset == 0x414 ? 0x100
                              : offset == 0x4c4 ? 1u << 25
                                                : 0;
        /* the raster alone has its own start and names no planes */
        const uint32_t start = !job->raster_only ? 0
                               : offset == 0x4bc ? 0x100
                               : offset == 0x480 ? PLANES
                                                 : 0;
        CHECK(job->raster[i].offset == offset &&
              job->raster[i].value == ((raster[i][1] | more) ^ start) &&
              !job->raster[i].bo == !address);
        if (offset == 0x4c4 || offset == 0xa5c)
            *(offset == 0xa5c ? event : object) = reg_at(job, &job->raster[i]);
    }
}
struct scene {
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, vertices, code, object;
};
static void scene_new(struct scene *s)
{
    static const struct poulsback_frame_bo_ops ops = {NULL, alloc, fake_free, fake_idle};
    fake_reset();
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX545, &s->w));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &s->pds));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &s->vertices));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &s->code));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &s->object));
}
static const uint32_t corners[12] = {0, 0,           0, 0x3f800000u, 0, 0,
                                     0, 0x3f800000u, 0, 0,           0, 0x3f800000};
static struct poulsback_frame_shape scene_shape(bool no_depth)
{
    struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    s.width = WIDTH, s.height = HEIGHT, s.no_depth = no_depth;
    /* one of the two kinds of frame drops back faces */
    s.cull = no_depth ? POULSBACK_FRAME_CULL_CCW : POULSBACK_FRAME_CULL_NONE;
    return s;
}
static int scene_begin(struct scene *s, bool no_depth)
{
    const struct poulsback_frame_vertices v = {.count = 3, .clip = corners};
    const struct poulsback_frame_shape draw = scene_shape(no_depth);
    poulsback_frame_begin(s->w, &s->pds, &s->vertices, &s->code, &s->object);
    return prepared_draw(s->w, &draw, &v);
}
static int scene_end(struct scene *s, bool no_depth, const struct poulsback_frame_buffer *target,
                     const struct poulsback_frame_buffer *depth, struct poulsback_frame_job *job)
{
    CHECK(!scene_begin(s, no_depth));
    return poulsback_frame_end(s->w, target, depth, job);
}
static const struct poulsback_frame_buffer bgra8 = {
    .handle = 1, .stride = 4u * WIDTH, .gpu_va = TARGET_VA, .size = 1u << 20};
static const struct poulsback_frame_buffer kept = {
    .handle = 2, .size = 1u << 20, .no_depth_store = true, .nostore_split = true};

/* The groups of state that the core keeps, for the next frame too, whichever client's it is: all but
 * the scene's end. The third raster word and the back faces' three are read only for an object whose
 * first word asks for them. So a frame sends all the others before its first draw. */
enum {
    ASKED_FOR = 1 << SGX_MTE_ISPC | 1 << SGX_MTE_BF_ISPA | 1 << SGX_MTE_BF_ISPB |
        1 << SGX_MTE_BF_ISPC,
    KEPT_GROUPS = ((1 << SGX_MTE_GROUPS) - 1) & ~(ASKED_FOR | 1 << SGX_MTE_TERMINATE)
};
/* The tasks that the PDS program WORDS, 16 of data and 16 of code, starts for the inputs IR: the first
 * two words of each to TASKS. Returns their number. It knows no more than that program needs. */
static uint32_t pds_tasks(const uint32_t words[32], const uint32_t ir[2], uint32_t tasks[][2])
{
    uint32_t ds[2][64] = {{0}}, count = 0, pc = 0;
    bool p0 = false;
    for (uint32_t i = 0; i < 16; i++) /* rows of two, the banks in turn */
        ds[i >> 1 & 1][i >> 2 << 1 | (i & 1)] = words[i];
    for (uint32_t steps = 0; steps < 64 && pc < 16; steps++) {
        const uint32_t w = words[16 + pc++], when = w >> 24 & 7;
        CHECK(when == 0 || when == 7); /* under p0, or always */
        if (!when && !p0)
            continue;
        /* the first source: an input or bank 0; the second one: bank 1 */
        const uint32_t n = w >> 17 & 63, a = w >> 23 & 1 ? ir[n & 1] : ds[0][n],
                       b = ds[1][w >> 10 & 63];
        uint32_t *const to = &ds[w >> 6 & 1][w & 63];
        switch (w >> 27) {
        case 0x18: /* or */
            *to = a | b;
            break;
        case 0x19: /* and */
            *to = a & b;
            break;
        case 0x1e: /* shl */
            *to = ds[w >> 22 & 1][w >> 16 & 63] << (w >> 8 & 31);
            break;
        case 0x10: /* tstz p0 */
            p0 = !a;
            break;
        case 0x12: /* bra */
            pc = w & 0x7ffff;
            break;
        case 0x15: /* halt */
            return count;
        default: /* movs doutu: two of a pair of bank 0 and a pair of bank 1 */
            CHECK(w >> 27 == 0 && (w & 0x80000f) == 5 && count < 2);
            for (uint32_t i = 0; i < 2; i++) {
                const uint32_t from = w >> (11 - 2 * i) & 3;
                tasks[count][i] = ds[from >> 1][(w >> (from > 1 ? 13 : 18) & 31) << 1 | (from & 1)];
            }
            count++;
        }
    }
    CHECK(!"the program halts");
    return 0;
}
/* What each combination of the events' bits starts: one with a pass's end its task alone, another one
 * with a tile's end the store for the tile's place, and the rest nothing. Those that have been seen are
 * a pass's end, a tile's and that with the last tile's bit. A pass's end with a tile's would leave
 * the tile unstored. */
static void tile_events(const uint32_t program[32])
{
    enum { X = 127, Y = 254 }; /* the last half of a tile of 2048 x 2048 pixels */
    const uint32_t store = program[0], pass_end = program[4];
    static const struct {
        uint32_t event, place; /* the place as the store has it, 0: another task or none */
        bool pass;
    } rows[] = {{0x000, 0, false}, {0x002, 0x008fe3f8, false},
                {0x004, 0, false}, {0x006, 0x00cfe3f8, false},
                {0x008, 0, true},  {0x00a, 0, true},
                {0x00c, 0, true},  {0x00e, 0, true},
                {0x100, 0, false}, {0x102, 0x008fe3f8, false},
                {0x104, 0, false}, {0x106, 0x00cfe3f8, false},
                {0x108, 0, true},  {0x10a, 0, true},
                {0x10c, 0, true},  {0x10e, 0, true}};
    for (uint32_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        /* the bits without a meaning here are set */
        const uint32_t ir[2] = {0xfff80000u | Y << 9 | X, 0xfffffef1u | rows[i].event};
        uint32_t tasks[2][2];
        const uint32_t count = pds_tasks(program, ir, tasks);
        CHECK(count == (rows[i].pass || rows[i].place));
        if (count)
            CHECK(tasks[0][0] == (rows[i].pass ? pass_end : store) && tasks[0][1] == rows[i].place);
    }
}
static void whole_frame(bool no_depth)
{
    static struct poulsback_frame_job job;
    struct scene s;
    uint64_t stream, event, object, record;
    uint32_t w[24], list[6], state[16], program[32];
    scene_new(&s);
    CHECK(!scene_end(&s, no_depth, &bgra8, &kept, &job));
    CHECK(job.width == WIDTH && job.height == HEIGHT && !job.raster_only && !job.continuation);
    registers(&job, false, &stream, &event, &object);
    CHECK(!(stream & 15u) && !(event & 31u) && !(object & 15u));

    /* the stream: the opening triangle, the draw, the end */
    words_at(stream, w, 24);
    record = record_at(w, 14, false);
    words_at(record, state, 14);
    CHECK(state[0] == 0xdec3 && state[1] == (no_depth ? 0x01d00200u : 0x01c00200u));
    CHECK(state[2] == 0xf0);
    colour_state(state + 3, 0xff102030);
    const uint32_t opened = state[0];
    SAME(record + 24, WIDTH / 32u - 1u, HEIGHT / 16u - 1u, 0, 0x43000, 0x33d6bf95, 0x260, 0, 0);
    idle_entry(w + 2, false);
    memcpy(list, w + 4, sizeof(list));
    CHECK(list[0] == 0x80c00003 && list[2] == 0x04000000 && list[3] == 0x003fffff &&
          list[5] == 0x01000082);
    SAME(list[1], 0x00010000);
    words_at((uint64_t)list[4] << 4, program, 12);
    SAME(program[0], 0, 0, 0x3f800000, 0x3f800000, 0x44000000, 0, 0x3f800000, 0x3f800000, 0,
         0x43f00000, 0x3f800000, 0x3f800000);
    CHECK(program[1] == 3 && program[2] == 16 && !program[3] && !program[5] && !program[6] &&
          !program[7]);
    CHECK(program[8] == 0x67800072 && program[9] == 0x2f032343 && program[10] == 0x030403e5 &&
          program[11] == 0xaf000000);
    const uint64_t copy = code_at(program[4]);
    SAME(copy, (uint32_t)(copy + 24u - SGX_FRAME_CODE_VA) % 0x80000u / 8u, 0xfa440200, 0xa0000000,
         0x28a13001, 0xa0000000, 0xfb27d400, 0, 0xfa440700, 0xa0200000, 0xfb275400);

    /* the triangle after points: the same with a record of its own, which no pixel passes and whose
     * triangle covers the first pixel */
    const uint32_t *const after = s.w->fs->words.after_points;
    const uint64_t shows_nowhere = record_at(after, 14, false);
    uint32_t own[14];
    words_at(shows_nowhere, own, 14);
    CHECK(own[0] == opened && own[1] == 0x00300200 && own[2] == 0xf0);
    CHECK(own[3] == state[3] && own[4] == 0x00030000 && own[5] == own[3]);
    SAME(shows_nowhere + 24, WIDTH / 32u - 1u, HEIGHT / 16u - 1u, 0, 0x43000, 0x33d6bf95, 0x260, 0,
         0);
    idle_entry(after + 2, false);
    CHECK(after[4] == list[0] && after[5] == list[1] + 8u && !memcmp(after + 6, list + 2, 16));
    SAME(after[5], 0x00050004, 6);
    SAME(program[0] + 64u, 0, 0, 0x3f800000, 0x3f800000, 0x40000000, 0, 0x3f800000, 0x3f800000, 0,
         0x40000000, 0x3f800000, 0x3f800000);

    record = record_at(w + 10, 16, false);
    words_at(record, state, 16);
    /* the groups by name, too: one that this record forgets has the opening's words, not the draw's */
    CHECK(state[0] == 0xd543 && (opened | state[0]) == KEPT_GROUPS);
    CHECK(state[1] == (no_depth ? 0x01d00200u : 0x00400200u) && state[2] == 0xf0);
    colour_state(state + 3, 0xffff0080);
    SAME(record + 24, 0x43000000, 0x43000000, 0x42f00000, 0xc2f00000, 0x3f000000, 0x3f000000,
         0x43000, no_depth ? 0x222 : 0x220);
    idle_entry(w + 12, false);
    CHECK(w[14] == 0x80400003 && w[16] == 0xf0000000 && w[17] >> 28 == 15u && w[18] == 0x01c00082);
    SAME(w[15], 0x00010000);
    words_at((uint64_t)(w[17] & 0x0fffffffu) << 4, program, 12);
    CHECK(program[0] == s.vertices.gpu_va && code_at(program[4]) == copy);

    record = record_at(w + 19, 2, true);
    SAME(record, 0x2000, (WIDTH / 32u - 1u) << 16 | ((HEIGHT + 31u) / 32u - 1u));
    idle_entry(w + 21, true);
    CHECK(w[23] == 0xc0000000);

    /* the background: the colour of the opening triangle, by the same program */
    words_at(object, state, 3);
    colour_state(state, 0xff102030);
    SAME(object + 12, 0, 0, 0, 0, 0, 0, 0x800fff80, 0xfff, 0xff803f80, 0x10ff800f, 0x3f800000,
         0x8010ef80, 0xfff, 0x3f80);

    /* the end of a tile */
    words_at(event, program, 32);
    static const uint32_t rest[] = {8,          2,          0,          0,          0x7ffff,
                                    4,          0,          0,          0x00800000, 0,
                                    0,          0,          0,          0,          0xcf820030,
                                    0x87600000, 0x90000005, 0x070402a5, 0xaf000000, 0xcf820430,
                                    0x87600000, 0x9000000f, 0xcf800830, 0xcf820c31, 0xf7300330,
                                    0xf7311470, 0xc760c030, 0xc7601070, 0x070304a5, 0xaf000000};
    tile_events(program);
    const uint32_t store = program[0], pass_end = program[4];
    program[4] = 0;
    CHECK(!program[1] && !memcmp(program + 2, rest, sizeof(rest)));
    /* the store lies behind the places of the clear colours' programs */
    CHECK(code_at(store) >= s.code.gpu_va + 3584u && code_at(store) < s.code.gpu_va + 4096u);
    CHECK(store >> 24 == 1u && !(pass_end >> 24));
    SAME(code_at(pass_end), 0, 0xfa440700, 0, 0xf8348000);
    SAME(code_at(store), 0, 0xfa440700, 0, 0xfc200000, 0x2f00ff, 0xfc200070, 0x5f8000, 0xfc200030,
         0x700000, 0xfc21a000, 0x20200080, 0xfb210100, 0x20208180, 0xfb250040);
    poulsback_frame_writer_destroy(s.w);
}
/* The value and the place of the register at OFFSET. */
static struct poulsback_submit_reg raster_reg(const struct poulsback_frame_job *job,
                                              uint32_t offset)
{
    for (uint32_t i = 0; i < job->raster_count; i++)
        if (job->raster[i].offset == offset)
            return job->raster[i];
    CHECK(false);
    return job->raster[0];
}
/* Depth and stencil in memory: what is loaded and stored, from where and to where. */
static void depth_planes(void)
{
    enum { BO = 5, SCRATCH = 7, STENCIL = 0x40000, SCRATCH_STENCIL = 0x50000 };
    static const struct {
        bool load, store, load_scratch, store_scratch, stencil, all;
        uint32_t word;
    } cases[] = {
        {false, true, false, false, false, true, 0x00140004},
        {false, true, false, false, true, true, 0x00160004},
        {true, true, false, false, false, true, 0x00144006},
        {true, true, false, false, true, true, 0x00166006},
        {true, false, false, false, false, true, 0x00104002},
        {true, false, false, false, true, true, 0x00106002},
        {false, true, false, false, true, false, 0x00160000},
        {false, true, false, true, true, true, 0x00160004},
        {true, true, true, false, true, true, 0x00166006},
        {false, false, false, false, true, true, 0},
    };
    const struct sgx_frame_places at = {.pds = 1, .object = 2};
    static struct poulsback_frame_job job;
    for (size_t k = 0; k < 2 * COUNT(cases); k++) {
        const size_t i = k / 2;
        const bool sampled = k % 2, load = cases[i].load, store = cases[i].store,
                   s = cases[i].stencil;
        struct poulsback_frame_desc d = {.sampled = sampled,
                                         .zs = {.pitch = 640,
                                                .load = load,
                                                .store = store,
                                                .store_untouched = cases[i].all,
                                                .load_scratch = cases[i].load_scratch,
                                                .store_scratch = cases[i].store_scratch,
                                                .scratch_stencil = s,
                                                .bo = BO,
                                                .scratch_bo = SCRATCH,
                                                .scratch_stencil_at = SCRATCH_STENCIL,
                                                .stencil_at = s ? STENCIL : 0}};
        const uint32_t from = cases[i].load_scratch ? SCRATCH : BO;
        const uint32_t to = cases[i].store_scratch ? SCRATCH : BO;
        CHECK(core->registers(&d, &at, &job));
        /* rows of 640 pixels: 20 times 32, less one */
        CHECK(raster_reg(&job, 0x480).value == (1u << 20 | cases[i].word | 19u << 3));
        /* the picture and the depth each ask for the tiles without an object */
        CHECK(raster_reg(&job, 0x414).value == (load || sampled ? 0xf0100u : 0xf0000u));
        /* the draw mask's buffer has to lie in the same window, with planes or without */
        CHECK(raster_reg(&job, 0xcb0).bo == BO);
        const struct poulsback_submit_reg want[] = {
            {0x484, 0, from, 0},
            {0x488, 0, to, 0},
            {0x48c, s ? 1u << 31 : 0, s ? from : 0,
             s ? (from == BO ? STENCIL : SCRATCH_STENCIL) : 0},
            {0x490, s ? 1u << 31 : 0, s ? to : 0, s ? (to == BO ? STENCIL : SCRATCH_STENCIL) : 0}};
        for (size_t n = 0; n < COUNT(want); n++) {
            const struct poulsback_submit_reg got = raster_reg(&job, want[n].offset);
            CHECK(!memcmp(&got, &want[n], sizeof(got)));
        }
        d.zs.tiled = true;
        CHECK(!core->registers(&d, &at, &job));
        /* the raster alone neither loads nor stores planes, and names none */
        d.zs.tiled = false, d.raster_only = true;
        CHECK(core->registers(&d, &at, &job) == (!load && !store));
        if (!load && !store)
            CHECK(!raster_reg(&job, 0x480).value && !raster_reg(&job, 0x484).bo &&
                  !raster_reg(&job, 0x490).value && raster_reg(&job, 0xcb0).bo == at.object);
    }
}
/* The polygon offset that a frame begins with is its own: the next one has none. */
static void depth_offset(void)
{
    static const uint32_t offset[3] = {0xffffff6a, 0x40200000, 0x3f000000};
    static struct poulsback_frame_job job;
    struct scene s;
    scene_new(&s);
    CHECK(!scene_begin(&s, false));
    poulsback_frame_offset(s.w, offset);
    /* another one's object is no draw: its units are neither a test nor a write of depth */
    const struct poulsback_frame_shape shape = scene_shape(false);
    for (uint32_t units = 0; units < 2; units++) {
        const uint32_t isp[6] = {units ? 0x0effffc0 : 0x0e0000c0, 0x3f800000, 0};
        const struct poulsback_frame_vertices v = {
            .count = 3, .clip = corners, .isp = isp, .isp_groups = 7};
        s.w->use.zs = s.w->use.zs_written = false;
        CHECK(!prepared_draw(s.w, &shape, &v) && !s.w->use.zs && !s.w->use.zs_written);
    }
    CHECK(!poulsback_frame_end(s.w, &bgra8, &kept, &job));
    for (uint32_t i = 0; i < 3; i++)
        CHECK(raster_reg(&job, 0x41c + 4 * i).value == offset[i]);
    CHECK(!scene_end(&s, false, &bgra8, &kept, &job));
    for (uint32_t i = 0; i < 3; i++)
        CHECK(!raster_reg(&job, 0x41c + 4 * i).value);
    poulsback_frame_writer_destroy(s.w);
}
/* A frame stores its depth and stencil only where the buffer has the room. */
static void depth_room(void)
{
    enum { DEPTH = 256 * 256 * 4 }; /* 240 rows take the room of 256 */
    struct poulsback_frame_buffer d = {.handle = 2, .size = 1u << 21};
    static struct poulsback_frame_job job;
    struct scene s;
    scene_new(&s);
    d.stencil_at = DEPTH;
    CHECK(!scene_end(&s, false, &bgra8, &d, &job));
    CHECK(raster_reg(&job, 0x480).value == (0x00160004u | (WIDTH / 32u - 1u) << 3));
    CHECK(raster_reg(&job, 0x490).bo_offset == DEPTH);
    d.stencil_at = DEPTH - 16;
    CHECK(scene_end(&s, false, &bgra8, &d, &job));
    d.stencil_at = DEPTH + 8;
    CHECK(scene_end(&s, false, &bgra8, &d, &job));
    d.stencil_at = DEPTH, d.size = DEPTH + DEPTH / 4u - 1u;
    CHECK(scene_end(&s, false, &bgra8, &d, &job));
    poulsback_frame_writer_destroy(s.w);
}
/* The background at OBJECT whose program hands on the texels of WORDS, sampled from (0, 0) to the
 * corner RIGHT, BOTTOM; ONE_BYTE: the lowest byte of each, four times. */
static void sampled_background(uint64_t object, const struct sgx_texture_words *words,
                               uint32_t right, uint32_t bottom, bool one_byte)
{
    uint32_t state[3], program[16];
    words_at(object, state, 3);
    SAME(task_at(pds_at(state[0]), 0, NULL, 4), 0, 0xfa440700, 0, 0xf8040140);
    CHECK(state[1] == 0x18030001 && state[2] >> 26 == 3u);
    /* its corners are the target's own: a pixel's middle is a texel's middle */
    SAME(object + 12, 0, 0, right, 0, 0, bottom, 0, 0x202, 0, 0, 0, 0, 0x00100000, 0x1000, 0x3f80,
         0x11000010, 0x3f800000, 0x0010f000, 0x1000, 0x3f80);
    words_at(SGX_FRAME_PDS_EXEC_BASE + ((uint64_t)(state[2] & 0xffffffu) << 4), program, 16);
    /* its temporaries, in fours, and a place of its own: targets that take turns change no code */
    CHECK(program[0] >> 24 == one_byte && code_at(program[0]) % 4096u == (one_byte ? 32u : 0u));
    if (one_byte)
        SAME(code_at(program[0]), 0, 0xfa440700, 0xa0040000, 0x40a101bc, 0x00040000, 0x40801c19,
             0x00040000, 0x40841c25);
    else
        SAME(code_at(program[0]), 0, 0xfa440700, 0xa0000000, 0x28a50001);
    CHECK(program[1] == 0x02000004 && !program[2] && program[3] == 0x46012001);
    CHECK(!memcmp(program + 6, words->word, 12) && program[9] == (words->word[3] | 0x00800000));
    CHECK(program[12] == 0x07000365 && program[13] == 0x070418a2 && program[14] == 0x07083624 &&
          program[15] == 0xaf000000);
}
/* A frame over the target's old picture: the background samples the target, and the opening
 * triangle leaves its pixels. */
static void old_picture(void)
{
    static struct poulsback_frame_job job;
    static const struct sgx_texture_words rows = {{0x003e0e90, 0xcc0ff0ef, TARGET_VA, 0x00000800}};
    const struct poulsback_frame_vertices v = {.count = 3, .clip = corners};
    struct poulsback_frame_bo own, picture;
    uint64_t stream, event, object;
    uint32_t w[2], state[14];
    struct scene s;
    for (unsigned pass = 0; pass < 2; pass++) {
        const bool load = pass == 0;
        const struct poulsback_frame_shape draw = scene_shape(load);
        scene_new(&s);
        CHECK(!alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &own));
        CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &picture));
        poulsback_frame_begin(s.w, &s.pds, &s.vertices, &s.code, &s.object);
        if (load)
            poulsback_frame_load(s.w, &own, &picture);
        else
            poulsback_frame_continuation(s.w, &own, &picture);
        CHECK(!prepared_draw(s.w, &draw, &v));
        CHECK(!poulsback_frame_end(s.w, &bgra8, &kept, &job));
        registers(&job, load, &stream, &event, &object);
        CHECK(load == (object == picture.gpu_va) && job.continuation >> 24 == 2u);
        CHECK(job.bos[(job.continuation & 0xffffffu) - 1u].handle == picture.handle);
        sampled_background(picture.gpu_va, &rows, 0x3f800000, 0x3f800000, false);
        words_at(stream, w, 2);
        words_at(record_at(w, 14, false), state, 14);
        CHECK(state[1] == (load ? 0x01f00200u : 0x01c00200u));
        if (load)
            CHECK(state[5] == state[3]);
        else
            colour_state(state + 3, 0xff102030);
        poulsback_frame_writer_destroy(s.w);
    }
}
/* A frame that goes on over its target and its depth: both are read in every tile, and the opening
 * triangle writes neither. */
static void old_picture_and_depth(void)
{
    static struct poulsback_frame_job job;
    const struct poulsback_frame_vertices v = {.count = 3, .clip = corners};
    const struct poulsback_frame_shape draw = scene_shape(false);
    const struct poulsback_frame_buffer depth = {
        .handle = 2, .size = 1u << 21, .stencil_at = 256 * 256 * 4};
    struct poulsback_frame_bo own, picture;
    uint32_t w[2], state[2];
    struct scene s;
    scene_new(&s);
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &own));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &picture));
    poulsback_frame_begin(s.w, &s.pds, &s.vertices, &s.code, &s.object);
    poulsback_frame_load(s.w, &own, &picture);
    CHECK(!prepared_draw(s.w, &draw, &v));
    CHECK(!poulsback_frame_end(s.w, &bgra8, &depth, &job));
    admitted(&job, POULSBACK_REG_RASTER, job.raster, job.raster_count);
    CHECK(raster_reg(&job, 0x480).value == (0x00166006u | (WIDTH / 32u - 1u) << 3));
    CHECK(raster_reg(&job, 0x414).value == 0xf0100 && raster_reg(&job, 0x4bc).value == 0x300);
    const struct poulsback_submit_reg object = raster_reg(&job, 0x4c4);
    CHECK(object.value == 1u << 25 && job.bos[object.bo - 1u].handle == picture.handle);
    CHECK(job.bos[raster_reg(&job, 0xcb0).bo - 1u].handle == depth.handle);
    words_at(reg_at(&job, &job.ta[0]), w, 2);
    words_at(record_at(w, 14, false), state, 2);
    CHECK(state[1] == 0x01f00200u);
    poulsback_frame_writer_destroy(s.w);
}
/* The pixels' form is in the last message, 27:22, and in its second word the byte of a pixel that a
 * one-byte form takes, 5:3, and bit 23 for a tiled target. A split scene goes on over every form.
 * What this core cannot do yet is refused. */
static void targets(void)
{
    static const uint8_t bytes[] = {4, 2, 2, 2, 1, 1, 2}, form[] = {0, 3, 4, 5, 8, 8, 0x1b},
                         number[] = {0, 0, 0, 0, 0, 1, 0}, texel[] = {12, 5, 4, 2, 0, 0, 7};
    static struct poulsback_frame_job job;
    uint64_t stream, event, object;
    struct scene s;
    scene_new(&s);
    for (uint8_t f = 0; f < COUNT(bytes); f++) {
        struct poulsback_frame_buffer t = bgra8;
        t.format = f, t.stride = bytes[f] * WIDTH;
        for (uint32_t tiled = 0; tiled < 2; tiled++) {
            uint32_t link, last[2];
            t.twiddled = tiled, t.level_width = tiled ? 256 : 0, t.level_height = t.level_width;
            /* A8, R8 and R8G8 are rows alone */
            const bool has = !tiled || f < POULSBACK_FRAME_TARGET_A8;
            CHECK(!scene_end(&s, true, &t, &kept, &job) == has);
            if (!has)
                continue;
            registers(&job, false, &stream, &event, &object);
            words_at(event, &link, 1);
            words_at(code_at(link) + 48, last, 2);
            CHECK(last[0] == (0x20208180u | (uint32_t)form[f] << 22));
            CHECK(last[1] == (0xfb250040u | (uint32_t)number[f] << 3 | tiled << 23));
            struct poulsback_frame_bo own, picture;
            CHECK(!alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &own));
            CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &picture));
            CHECK(!scene_begin(&s, true));
            poulsback_frame_continuation(s.w, &own, &picture);
            CHECK(!poulsback_frame_end(s.w, &t, &kept, &job));
            CHECK(job.continuation >> 24 == 2u &&
                  job.bos[(job.continuation & 0xffffffu) - 1u].handle == picture.handle);
            if (tiled)
                continue;
            /* the target's own rows, whose length in DWORDs less one is in 11:9 and from 17 on */
            const struct sgx_texture_words rows = {
                {0x00000e90u | (bytes[f] * WIDTH / 32u - 1u) << 17,
                 0xc00ff0efu | (uint32_t)texel[f] << 24, TARGET_VA, 0x00000800}};
            sampled_background(picture.gpu_va, &rows, 0x3f800000, 0x3f800000, bytes[f] == 1);
        }
    }
    struct poulsback_frame_buffer t = bgra8, d = kept;
    t.gpu_va = 0; /* no colour */
    CHECK(scene_end(&s, true, &t, &kept, &job));
    d.tiled = true;
    CHECK(scene_end(&s, true, &bgra8, &d, &job));
    /* a region is rendered whole */
    t = bgra8, t.region_x = 64, t.region_y = 64, t.region_width = 64, t.region_height = 64;
    CHECK(!scene_end(&s, true, &t, &kept, &job) && job.width == WIDTH && job.height == HEIGHT);
    /* a program that takes what the vertex has not, or reads a texture */
    const struct poulsback_frame_gpu_program p = program_of(SGX_USE_SGX545);
    const struct poulsback_frame_shape solid = scene_shape(true);
    static const uint32_t data[4], words[2];
    struct poulsback_frame_fragment f = {.id = 8,
                                         .words = words,
                                         .instruction_count = 1,
                                         .primary = 4,
                                         .iteration_count = 1,
                                         .iteration = {0x07c00800},
                                         .isp_groups = 3,
                                         .isp = {0x01d00200, 0xf0},
                                         .core = SGX_USE_SGX545};
    struct poulsback_frame_gpu_draw draw = {.program = &p,
                                            .fragment = &f,
                                            .element_count = 1,
                                            .element = {{7, 0x68000000u, 4, 16}},
                                            .constants = data,
                                            .constant_count = 4,
                                            .index_handle = 7,
                                            .index_address = 0x68010000u,
                                            .count = 3};
    poulsback_frame_begin(s.w, &s.pds, &s.vertices, &s.code, &s.object);
    CHECK(prepared_draw_gpu(s.w, &solid, &draw) == -EOPNOTSUPP);
    draw.tc_count = 1, draw.tc[0] = 3, f.generation++;
    CHECK(prepared_draw_gpu(s.w, &solid, &draw) == -EOPNOTSUPP);
    draw.tc[0] = 4, f.generation++;
    CHECK(!prepared_draw_gpu(s.w, &solid, &draw));
    /* a texture read takes two dwords */
    f.iteration[0] = 0x06012201, f.texture_mask = 1, f.generation++;
    CHECK(!prepared_draw_gpu(s.w, &solid, &draw));
    draw.tc[0] = 1, f.generation++;
    CHECK(prepared_draw_gpu(s.w, &solid, &draw) == -EOPNOTSUPP);
    /* reads at the program's own coordinates, a pixel's and a vertex's */
    f.iteration[0] = 0x07c00800, f.texture_mask = 0, draw.tc[0] = 4;
    f.texture_bo_count = 1, f.texture_bo[0] = 9, f.generation++;
    CHECK(!prepared_draw_gpu(s.w, &solid, &draw));
    draw.texture_bo_count = 1, draw.texture_bo[0] = 9;
    CHECK(!prepared_draw_gpu(s.w, &solid, &draw));
    poulsback_frame_abort(s.w);
    poulsback_frame_writer_destroy(s.w);
}
/* A copy without a draw is a job of the raster alone. One whose target begins inside 64 bytes renders
 * the columns in front, too, and the store's first pixel leaves them out. An order of its tiles is one
 * more register of the job, which the kernel takes. */
static void copies(void)
{
    static const struct sgx_texture_sampler nearest = {
        .wrap = {SGX_WRAP_CLAMP_TO_EDGE, SGX_WRAP_CLAMP_TO_EDGE}};
    static const uint32_t orders[5][2] = {
        {0, 0},
        {POULSBACK_FRAME_ORDERED, 0x03},
        {POULSBACK_FRAME_ORDERED | POULSBACK_FRAME_FROM_RIGHT, 0x13},
        {POULSBACK_FRAME_ORDERED | POULSBACK_FRAME_FROM_BOTTOM, 0x23},
        {POULSBACK_FRAME_ORDERED | POULSBACK_FRAME_FROM_RIGHT | POULSBACK_FRAME_FROM_BOTTOM, 0x33}};
    static struct poulsback_frame_job job;
    struct sgx_texture_layout layout;
    struct poulsback_frame_copy copy = {
        .source = 2, .width = 64, .height = 32, .sample.uv = {0.0f, 0.5f, 0.0f, 0.5f}};
    CHECK(!core->texture_layout(&layout, SGX_TEXTURE_2D, SGX_TEXEL_B8G8R8A8_UNORM, 128, 64, 1, 0,
                                true) &&
          !core->texture_words(&layout, &nearest, &(struct sgx_texture_view){0}, 0x68300000,
                               &copy.sample.words));
    for (uint32_t x = 0; x < 34; x++) {
        const uint32_t left = x % 16u, width = copy.width + left;
        const struct poulsback_frame_buffer to = {.handle = 1,
                                                  .stride = 4u * WIDTH,
                                                  .gpu_va = TARGET_VA + 4u * x,
                                                  .size = (1u << 20) - 4u * x};
        uint64_t stream, event, object;
        uint32_t link, use[14], first[2], last[2], address[2], uv[6];
        float edge;
        struct scene s;
        copy.order = orders[x % 5u][0];
        scene_new(&s);
        poulsback_frame_begin(s.w, &s.pds, &s.vertices, &s.code, &s.object);
        CHECK(!poulsback_frame_end_copy(s.w, &copy, &to, &job));
        CHECK(job.raster_only && job.width == width && job.height == copy.height);
        if (copy.order) {
            admitted(&job, POULSBACK_REG_RASTER, job.raster, job.raster_count);
            const struct poulsback_submit_reg *const r = &job.raster[--job.raster_count];
            CHECK(r->offset == 0x404 && r->value == orders[x % 5u][1] && !r->bo);
        }
        registers(&job, true, &stream, &event, &object);
        words_at(event, &link, 1);
        words_at(code_at(link), use, COUNT(use));
        sgx_limm_compose_flags(0, 0, left, 0, 0, 0, first);
        sgx_limm_compose_flags(0, 1, (copy.height - 1u) << 16 | (width - 1u), 0, 0, 0, last);
        sgx_limm_compose_flags(0, 3, TARGET_VA + 4u * (x - left), 0, 0, 0, address);
        CHECK(!memcmp(use + 2, first, 8) && !memcmp(use + 4, last, 8) &&
              !memcmp(use + 8, address, 8));
        /* the first pixel that is stored has the source's first texel */
        words_at(object + 12, uv, COUNT(uv));
        memcpy(&edge, &uv[0], sizeof(edge));
        CHECK(edge == (float)left / -128.0f && uv[2] == 0x3f000000u);
        poulsback_frame_writer_destroy(s.w);
    }
}
/* A CPU draw with raster words of its own, as a clear of a part has: they follow the kind's state in a
 * record of the two words alone. */
static void own_words(void)
{
    static const uint32_t isp[6] = {0x01d00200, 0x70};
    const struct poulsback_frame_vertices v = {
        .count = 3, .clip = corners, .isp = isp, .isp_groups = 3};
    const struct poulsback_frame_shape draw = scene_shape(true);
    static struct poulsback_frame_job job;
    uint64_t stream, event, object;
    uint32_t w[26];
    struct scene s;
    scene_new(&s);
    poulsback_frame_begin(s.w, &s.pds, &s.vertices, &s.code, &s.object);
    CHECK(!prepared_draw(s.w, &draw, &v));
    CHECK(!poulsback_frame_end(s.w, &bgra8, &kept, &job));
    registers(&job, false, &stream, &event, &object);
    words_at(stream, w, COUNT(w));
    record_at(w + 10, 16, false);
    SAME(record_at(w + 12, 3, false), 3, 0x01d00200, 0x70);
    idle_entry(w + 14, false);
    CHECK(w[16] == 0x80400003 && w[25] == 0xc0000000);
    poulsback_frame_writer_destroy(s.w);
}
/* The program at VA opens with the phase word HIGH and names its second phase, two instructions on,
 * by the place in the bank. */
static void second_phase(uint64_t va, uint32_t high)
{
    uint32_t w[4];
    CHECK(va & 0x7ffffu);
    words_at(va, w, 4);
    CHECK(w[1] == high && w[0] == (uint32_t)(va & 0x7ffffu) / 8u + 2u);
    SAME((va & ~UINT64_C(0x7ffff)) + 8u * w[0], 0, 0xfa440700, 0, 0xf8040140);
}
/* Programs with two phases, placed behind others. A phase whose branches differ between instances
 * runs them one after the other: the first by bit 1 of the task's second word, the second by bit 13
 * of the opening phase word. The program's flag is the first one's and reaches the task whatever the
 * phase word says, which stays as it is. */
static void programs(void)
{
    static const uint32_t data[4];
    static const uint32_t code_words[2][8] = {
        {2, 0xfa440100, 0, 0xf8000140, 0, 0xfa440700, 0, 0xf8040140},
        {2, 0xfa442100, 0, 0xf8000140, 0, 0xfa440700, 0, 0xf8040140}};
    const struct poulsback_frame_shape solid = scene_shape(true);
    struct scene s;
    scene_new(&s);
    poulsback_frame_begin(s.w, &s.pds, &s.vertices, &s.code, &s.object);
    for (uint32_t i = 0; i < 16; i++) {
        const bool vertex = i & 1u, pixel = i & 2u, vertex_next = i & 4u, pixel_next = i & 8u;
        const struct poulsback_frame_gpu_program p = {.id = 20 + vertex_next,
                                                      .words = code_words[vertex_next],
                                                      .instruction_count = 4,
                                                      .per_instance = vertex,
                                                      .core = SGX_USE_SGX545};
        const struct poulsback_frame_fragment f = {.id = 30 + pixel_next,
                                                   .generation = i,
                                                   .words = code_words[pixel_next],
                                                   .instruction_count = 4,
                                                   .per_instance = pixel,
                                                   .isp_groups = 3,
                                                   .isp = {0x01d00200, 0xf0},
                                                   .core = SGX_USE_SGX545};
        const struct poulsback_frame_gpu_draw d = {.program = &p,
                                                   .fragment = &f,
                                                   .element_count = 1,
                                                   .element = {{7, 0x68000000u, 4, 16}},
                                                   .constants = data,
                                                   .constant_count = 4,
                                                   .index_handle = 7,
                                                   .index_address = 0x68010000u,
                                                   .count = 3};
        uint32_t w[12], record[6];
        CHECK(!prepared_draw_gpu(s.w, &solid, &d));
        const struct draw *x = &s.w->draws[i];
        words_at((uint64_t)(x->tail[5] & 0x0fffffffu) << 4, w, 12);
        second_phase(code_at(w[4]), code_words[vertex_next][1]);
        CHECK((w[5] >> 1 & 1u) == vertex);
        /* the pixel state's record: its groups, two raster words, then the pixel task's program */
        words_at((uint64_t)(x->state.word[0] & 0x0fffffffu) << 4, w, 1);
        words_at(w[0], record, 6);
        words_at(pds_at(record[5]), w, 6);
        second_phase(code_at(w[0]), code_words[pixel_next][1]);
        CHECK((w[1] >> 1 & 1u) == pixel && (w[1] & 4u));
    }
    poulsback_frame_abort(s.w);
    poulsback_frame_writer_destroy(s.w);
}
/* Programs with one phase: no phase word speaks for it, so only the task can say that its branches
 * differ between instances. */
static void one_phase(void)
{
    static const uint32_t data[4], words[4] = {0, 0xfa440700, 0, 0xf8040140};
    const struct poulsback_frame_shape solid = scene_shape(true);
    struct scene s;
    scene_new(&s);
    poulsback_frame_begin(s.w, &s.pds, &s.vertices, &s.code, &s.object);
    for (uint32_t i = 0; i < 4; i++) {
        const bool vertex = i & 1u, pixel = i & 2u;
        const struct poulsback_frame_gpu_program p = {.id = 20,
                                                      .words = words,
                                                      .instruction_count = 2,
                                                      .per_instance = vertex,
                                                      .core = SGX_USE_SGX545};
        const struct poulsback_frame_fragment f = {.id = 30,
                                                   .generation = i,
                                                   .words = words,
                                                   .instruction_count = 2,
                                                   .per_instance = pixel,
                                                   .core = SGX_USE_SGX545,
                                                   .isp_groups = 3,
                                                   .isp = {0x01d00200, 0xf0}};
        const struct poulsback_frame_gpu_draw d = {.program = &p,
                                                   .fragment = &f,
                                                   .element_count = 1,
                                                   .element = {{7, 0x68000000u, 4, 16}},
                                                   .constants = data,
                                                   .constant_count = 4,
                                                   .index_handle = 7,
                                                   .index_address = 0x68010000u,
                                                   .count = 3};
        uint32_t w[6], record[6], placed[4];
        CHECK(!prepared_draw_gpu(s.w, &solid, &d));
        const struct draw *x = &s.w->draws[i];
        words_at((uint64_t)(x->tail[5] & 0x0fffffffu) << 4, w, 6);
        CHECK((w[5] >> 1 & 1u) == vertex);
        words_at(code_at(w[4]), placed, 4);
        CHECK(!memcmp(placed, words, sizeof(words)));
        words_at((uint64_t)(x->state.word[0] & 0x0fffffffu) << 4, w, 1);
        words_at(w[0], record, 6);
        words_at(pds_at(record[5]), w, 2);
        CHECK((w[1] >> 1 & 1u) == pixel && (w[1] & 4u));
        words_at(code_at(w[0]), placed, 4);
        CHECK(!memcmp(placed, words, sizeof(words)));
    }
    poulsback_frame_abort(s.w);
    poulsback_frame_writer_destroy(s.w);
}
/* The end that the compiler gives a vertex program: its first word names the last phase by the place
 * in the program, and in the frame by the place in the bank. */
static void vertex_end(void)
{
    static const uint32_t data[4];
    const struct poulsback_frame_shape solid = scene_shape(true);
    uint32_t words[10] = {0, 0, 0, 0xf8000140}, placed[10], w[5], count = 2;
    struct scene s;
    CHECK(sgx_use_append_emit(words, SGX_USE_SGX545, &count, 5) == SGX_USE_OK);
    CHECK(count == 5u && words[0] == 3u && words[7] == 0xfa440700u);
    const struct poulsback_frame_gpu_program p = {
        .id = 20, .words = words, .instruction_count = count, .core = SGX_USE_SGX545};
    const struct poulsback_frame_gpu_draw d = {.program = &p,
                                               .element_count = 1,
                                               .element = {{7, 0x68000000u, 4, 16}},
                                               .constants = data,
                                               .constant_count = 4,
                                               .index_handle = 7,
                                               .index_address = 0x68010000u,
                                               .count = 3};
    scene_new(&s);
    poulsback_frame_begin(s.w, &s.pds, &s.vertices, &s.code, &s.object);
    CHECK(!prepared_draw_gpu(s.w, &solid, &d));
    words_at((uint64_t)(s.w->draws[0].tail[5] & 0x0fffffffu) << 4, w, COUNT(w));
    const uint64_t va = code_at(w[4]);
    words_at(va, placed, COUNT(placed));
    CHECK(placed[0] == (uint32_t)(va & 0x7ffffu) / 8u + 3u);
    CHECK(!memcmp(placed + 1, words + 1, sizeof(words) - 4u));
    poulsback_frame_abort(s.w);
    poulsback_frame_writer_destroy(s.w);
}
/* Draws with a colour of each vertex, smooth and flat, and one without: each sends the outputs of its
 * own that its pixels take. The program must be the draw's, and as flat as the draw, which only the
 * colour as BASE can be. */
static void colours(void)
{
    static const uint32_t data[4], words[2];
    static const struct {
        enum poulsback_frame_shade shade;
        uint32_t iteration;
        bool own, base;
        int ret;
        uint32_t record, selection, control;
    } cases[] = {
        {POULSBACK_FRAME_SMOOTH, 0x07c00800, true, false, 0, 0xd443, 0x83000, 0x620},
        {POULSBACK_FRAME_SMOOTH, 0x07c10000, true, true, 0, 0xd443, 0x83800, 0x620},
        {POULSBACK_FRAME_FLAT, 0x05c10000, true, true, 0, 0xd443, 0x83800, 0x3a0},
        {POULSBACK_FRAME_SMOOTH, 0x05c10000, true, true, 0, 0xd443, 0x83800, 0x3a0},
        {POULSBACK_FRAME_FLAT, 0x07c10000, true, true, -EOPNOTSUPP, 0, 0, 0},
        {POULSBACK_FRAME_FLAT, 0x05c00800, true, false, -EOPNOTSUPP, 0, 0, 0},
        {POULSBACK_FRAME_FLAT, 0x07c00800, true, false, -EOPNOTSUPP, 0, 0, 0},
        {POULSBACK_FRAME_SMOOTH, 0x05c00800, true, false, -EOPNOTSUPP, 0, 0, 0},
        {POULSBACK_FRAME_SMOOTH, 0, false, false, -EINVAL, 0, 0, 0},
        {POULSBACK_FRAME_SOLID, 0, true, false, 0, 0x43, 0, 0},
    };
    const struct poulsback_frame_gpu_program p = program_of(SGX_USE_SGX545);
    struct scene s;
    scene_new(&s);
    poulsback_frame_begin(s.w, &s.pds, &s.vertices, &s.code, &s.object);
    for (uint32_t i = 0; i < COUNT(cases); i++) {
        struct poulsback_frame_shape look = scene_shape(true);
        const uint32_t draws = s.w->draw_count, iterations = cases[i].iteration != 0;
        const struct poulsback_frame_fragment f = {.id = 8,
                                                   .words = words,
                                                   .instruction_count = 1,
                                                   .primary = 4u * iterations,
                                                   .iteration_count = iterations,
                                                   .iteration = {cases[i].iteration},
                                                   .generation = i,
                                                   .base = cases[i].base,
                                                   .isp_groups = 3,
                                                   .isp = {0x01d00200, 0xf0},
                                                   .core = SGX_USE_SGX545};
        const struct poulsback_frame_gpu_draw d = {.program = &p,
                                                   .fragment = cases[i].own ? &f : NULL,
                                                   .element_count = 1,
                                                   .element = {{7, 0x68000000u, 4, 16}},
                                                   .constants = data,
                                                   .constant_count = 4,
                                                   .index_handle = 7,
                                                   .index_address = 0x68010000u,
                                                   .count = 3,
                                                   .color = iterations || !cases[i].own,
                                                   .flat = cases[i].shade == POULSBACK_FRAME_FLAT};
        uint32_t source, record[12];
        look.shade = cases[i].shade;
        CHECK(prepared_draw_gpu(s.w, &look, &d) == cases[i].ret);
        CHECK(s.w->draw_count == draws + !cases[i].ret);
        if (cases[i].ret)
            continue;
        const struct draw *x = &s.w->draws[draws];
        words_at((uint64_t)(x->state.word[0] & 0x0fffffffu) << 4, &source, 1);
        words_at(source, record, COUNT(record));
        CHECK(record[0] == cases[i].record && record[4] == (iterations ? 0x18030001u : 0x30000u));
        if (iterations) {
            CHECK(record[6] == cases[i].selection && record[7] == (cases[i].control | look.cull) &&
                  record[8] == 5);
            /* two rows of data: the task's three words, then the iterate word */
            CHECK(record[5] >> 26 == 2u);
            words_at(pds_at(record[5] - (1u << 26)), record, 4);
            CHECK(record[3] == (cases[i].iteration | 1u << 29));
        }
        /* an output vertex in fours of dwords, and where a flat value comes from */
        const uint32_t *list = x->tail + x->tail_words - LIST_WORDS;
        CHECK(list[4] >> 24 == 1u + iterations);
        CHECK((list[2] >> 25 & 3u) == (cases[i].control == 0x3a0 ? 2u : 0u));
    }
    poulsback_frame_abort(s.w);
    poulsback_frame_writer_destroy(s.w);
}
int main(void)
{
    links();
    record();
    state_programs();
    end_program();
    lists();
    output_words();
    plane_words();
    changes();
    for (enum sgx_use_core use = SGX_USE_SGX535; use < SGX_USE_CORES; use++)
        refused(use);
    whole_frame(false);
    whole_frame(true);
    depth_planes();
    depth_offset();
    depth_room();
    old_picture();
    old_picture_and_depth();
    targets();
    copies();
    own_words();
    programs();
    one_phase();
    vertex_end();
    colours();
    printf("PASS %u checks\n", checks);
    return 0;
}
