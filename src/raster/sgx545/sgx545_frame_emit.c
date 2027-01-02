// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX545's words of a described frame (sgx_frame_core.h). */
#include "sgx545_pixel_pds.h"
#include "poulsback_selfcheck.h"
#include "sgx_bytes.h"
#include "sgx_limm_fields.h"
#include "sgx_mte_state.h"
#include "sgx_pds_words.h"
#include "sgx_vertex_pds.h"
#include "sgx545_texture_words.h"
#include "sgx_frame_core.h"
#include <string.h>

/* ---- programs ---- */

#define CODE_WINDOW 0x80000u
/* A code bank for each 512 KiB window: four of pixel tasks from the first on, four of vertex tasks
 * from the tenth. The code pages of 32 KiB are the SGX535's rule and no program crosses one. */
static uint32_t use_link(const struct poulsback_frame_bo *bo, uint32_t offset, uint32_t pixel)
{
    const uint64_t at = bo->gpu_va - SGX_FRAME_CODE_VA + offset;
    if (bo->gpu_va < SGX_FRAME_CODE_VA || at >= 4u * CODE_WINDOW || (at & 7u) || offset >= bo->size)
        return SGX_FRAME_NO_LINK;
    return ((pixel ? 0u : 10u) + (uint32_t)at / CODE_WINDOW) | (uint32_t)at % CODE_WINDOW / 8u << 4;
}
/* The LINKS of the COUNT programs at the places AT of BO; false: one has none. */
static bool use_links(const struct poulsback_frame_bo *bo, const uint32_t *at, uint32_t count,
                      uint32_t pixel, uint32_t *links)
{
    bool all = true;
    for (uint32_t i = 0; i < count; i++)
        all &= (links[i] = use_link(bo, at[i], pixel)) != SGX_FRAME_NO_LINK;
    return all;
}
/* The first word of a program at VA. A program opens with a phase word; where that names another
 * phase (its wait, 10:8, is not 7) it has that one's place in the program, and the core wants the
 * place in the bank, both in instructions. No later instruction names a place of a phase. */
static uint32_t first_word(const uint32_t *words, uint64_t va)
{
    const bool names = (words[1] & 0xfff7d000u) == 0xfa440000u && (words[1] >> 8 & 7u) != 7u;
    return words[0] + (names ? (uint32_t)(va - SGX_FRAME_CODE_VA) % CODE_WINDOW / 8u : 0u);
}
/* The program that sends a record of COUNT dwords: a phase of its own, the move to the outputs, the
 * emit to the vertex buffer, the wait for the output partition and the emit to the TA, which frees
 * it. */
#define EMIT_INSTRUCTIONS 5u
static void emit_program(uint32_t count, uint32_t words[2u * EMIT_INSTRUCTIONS])
{
    const uint32_t program[2u * EMIT_INSTRUCTIONS] = {
        0,           0xfa440700u, 0xa0000000u, 0x28a10001u | (count - 1u) << 12,
        0xa0000000u, 0xfb23c000u, 0,           0xff200000u,
        0xa0200000u, 0xfb274000u};
    memcpy(words, program, sizeof(program));
}
static void emit_programs(uint32_t *words)
{
    for (uint32_t count = 1; count <= SGX_MTE_EMIT_COUNT; count++)
        emit_program(count, words + 2u * EMIT_INSTRUCTIONS * (count - 1u));
}
_Static_assert(EMIT_INSTRUCTIONS *SGX_MTE_EMIT_COUNT == SGX_FRAME_EMIT_INSTRUCTIONS,
               "the writer's room for them");

/* ---- a draw ---- */

static uint32_t least(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}
static uint32_t up(uint32_t n, uint32_t to)
{
    return (n + to - 1u) & ~(to - 1u);
}
/* An INDEXLIST: words 2 and 3 hold the vertices of a task and of an output partition, each less 1
 * at 31:28. The vertex side has 2368 dwords of attributes, the CONSTANTS among them in steps of
 * 64. A task's vertices take at most a third of what is left over 894 of them and half of the 768
 * temporaries, a partition's at most 128 dwords of outputs, which fit beside any inputs. Word 4 is
 * the size of an output vertex, the partition's vertices up to four, an input vertex and the vertex
 * program's data, the sizes in fours. */
#define ATTRIBUTE_STORE 2368u
#define TRIANGLES 0x80400000u
#define LIST_WORDS 5u
static void index_list(uint32_t head, uint32_t options, uint64_t indices,
                       const struct sgx_frame_vertex_task *v, uint32_t constants,
                       uint32_t list[LIST_WORDS])
{
    const uint32_t in = up(v->inputs, 4), out = up(v->outputs, 4);
    const uint32_t store = ATTRIBUTE_STORE - up(constants, 64);
    uint32_t vertices = least(16, (store - 894u) / (3u * in));
    if (v->temps > 24u)
        vertices = least(vertices, 384u / v->temps);
    uint32_t partition = vertices;
    if (out > 8u)
        partition = least(partition, 128u / out);
    sgx_frame_list(head, options, indices, v, vertices, partition, list);
    list[4] = out / 4u << 24 | least(partition - 1u, 3) << 22 | in / 4u << 7 | v->data_words / 4u;
}
/* The control word, bits 1:0 the cull mode, 8:7 where a colour is flat: 3 its last vertex. */
#define CONTROL 0x220u
#define CONTROL_ON_SCREEN (1u << 6) /* no viewport */
#define CONTROL_FLAT (3u << 7)
/* Output I after the position is one for each vertex, as all but a flat colour are. */
#define CONTROL_OUTPUT(i) (1u << (10u + 2u * (i)))
/* An output's three bits of the sizes, by its dwords. */
static const uint8_t output_size[5] = {0, 1, 2, 3, 5};
#define OUTPUT_SIZES 10u
_Static_assert(POULSBACK_FRAME_TCS <= OUTPUT_SIZES, "one word of sizes and one of control");

/* The selection of a position alone. */
#define POSITION_ALONE 0x00043000u
/* Word B of an object that writes every channel, and a pixel task's sizes without constants and
 * attributes. */
#define COLOUR_CHANNELS 0xf0u
#define NO_ATTRIBUTES 0x00030000u

/* Whether D's pixels take the last vertex's colours. Only those of BASE can be flat. */
static bool flat_colour(const struct poulsback_frame_gpu_draw *d)
{
    const struct poulsback_frame_fragment *f = d->fragment;
    return f && f->base && (d->flat || sgx545_pixel_pds_flat(f->iteration, f->iteration_count));
}
/* The draw's colours, when the program iterates one or both, come first after the position, then the
 * texture coordinates and the point's size. A colour that is neither BASE nor among the coordinates
 * is the first of them, four dwords; in a flat draw it is flat for a program that iterates, so that
 * none takes it from there (pixel_inputs). */
static inline __attribute__((always_inline)) uint32_t
plain_outputs(const struct poulsback_frame_shape *s, const struct poulsback_frame_gpu_draw *d,
              uint32_t words[SGX_FRAME_OUTPUT_WORDS])
{
    static const uint32_t colours[3] = {0, 1u << 11, 1u << 11 | 1u << 10};
    uint32_t dwords = 4, n = 0, sizes = 0, control = CONTROL | s->cull;
    uint32_t base;
    if ((d->color && !d->fragment) || !sgx_frame_base(d, 2, &base))
        return 0;
    const bool flat = flat_colour(d);
    if (flat)
        control |= CONTROL_FLAT;
    if (d->color && !d->tc_count) {
        dwords += 4u;
        sizes = output_size[4];
        control |= flat || (d->flat && d->fragment->iteration_count) ? 0u : CONTROL_OUTPUT(0);
    }
    for (; n < d->tc_count; n++) {
        if (!d->tc[n] || d->tc[n] > 4u)
            return 0;
        dwords += d->tc[n];
        sizes |= (uint32_t)output_size[d->tc[n]] << 3u * n;
        control |= flat && n < base ? 0u : CONTROL_OUTPUT(n);
    }
    dwords += d->points;
    words[SGX_FRAME_SELECTION] =
        dwords << 16 | 3u << 12 | colours[base] | (d->points ? 1u << 8 : 0u);
    words[SGX_FRAME_SIZES] = sizes;
    words[SGX_FRAME_CONTROL] = control;
    return dwords;
}
/* The same with the distances of the clip planes. They stand between the coordinates and the point's
 * size. Up to four share a size, behind those of the coordinates, and are not marked as smooth, so
 * that no iteration takes one. */
static __attribute__((noinline)) uint32_t plane_outputs(const struct poulsback_frame_shape *s,
                                                        const struct poulsback_frame_gpu_draw *d,
                                                        uint32_t words[SGX_FRAME_OUTPUT_WORDS])
{
    const uint32_t dwords = plain_outputs(s, d, words);
    uint32_t n = d->color && !d->tc_count ? 1u : d->tc_count;
    if (!dwords)
        return 0;
    for (uint32_t left = d->clip_planes; left; left -= least(left, 4), n++) {
        if (n == OUTPUT_SIZES)
            return 0;
        words[SGX_FRAME_SIZES] |= (uint32_t)output_size[least(left, 4)] << 3u * n;
    }
    words[SGX_FRAME_SELECTION] += d->clip_planes << 16 | ((1u << d->clip_planes) - 1u);
    return dwords + d->clip_planes;
}
/* A draw without planes pays this one test for them. */
static uint32_t outputs(const struct poulsback_frame_shape *s,
                        const struct poulsback_frame_gpu_draw *d,
                        uint32_t words[SGX_FRAME_OUTPUT_WORDS])
{
    return d->clip_planes ? plane_outputs(s, d, words) : plain_outputs(s, d, words);
}
static bool pixel_inputs(const uint32_t *iteration, uint32_t count, const uint32_t *words)
{
    static const uint32_t position[SGX_FRAME_OUTPUT_WORDS] = {POSITION_ALONE, 0, CONTROL};
    if (!words)
        words = position;
    return sgx545_pixel_pds_inputs(iteration, count, words[SGX_FRAME_SELECTION],
                                   words[SGX_FRAME_SIZES], words[SGX_FRAME_CONTROL]);
}
/* A flat value comes from the last vertex, a line's too, as CONTROL_FLAT says. */
#define LIST_FLAT (2u << 25)
/* The entry that loads the constants for every pipe, then the list. */
static void constants_entry(uint64_t pds, uint32_t data_words, uint32_t count, uint32_t words[2])
{
    words[0] = SGX_FRAME_STATE_ENTRY | (uint32_t)(pds >> 4);
    words[1] = data_words / 4u << 26 | 0xe100u | (count + 3u) / 4u;
}
static uint32_t gpu_draw(const struct poulsback_frame_gpu_draw *d,
                         const struct sgx_frame_vertex_task *v,
                         const struct sgx_frame_constants *constants,
                         uint32_t list[SGX_FRAME_GPU_LIST_WORDS])
{
    uint32_t n = 0;
    if (constants) {
        constants_entry(constants->pds, constants->data_words, d->constant_count, list);
        n = 2;
    }
    index_list(TRIANGLES | sgx_frame_list_kind(d),
               (d->index32 ? 1u << 24 : 0u) | (flat_colour(d) ? LIST_FLAT : 0u), d->index_address,
               v, d->constant_count, list + n);
    return n + LIST_WORDS;
}

/* ---- a frame's lasting words ---- */

/* Places in the state's BOs. A PDS program starts on 32 bytes, a record on 16. */
enum {
    NO_CONSTANTS_PDS = 0,
    IDLE_PDS = 32,
    OPEN_VERTEX_PDS = 64,
    END_TASK = 128,
    END_RECORD = 176,
    AFTER_POINTS_TASK = 192,
    AFTER_POINTS_RECORD = 240
};
enum { COPY = 0, IDLE = 64, OPEN_EMIT = 96, DRAW_EMIT = 160, END_EMIT = 224 };
enum { PASS_END = 0, NO_CONSTANTS = 32 };
#define OPEN_CORNERS 3u
#define OPEN_RECORD_WORDS 14u
#define DRAW_RECORD_WORDS 16u
#define VIEWPORT_AT 6u /* in it */
#define END_RECORD_WORDS 2u
/* the last phase of a program, its first word */
#define PHASE_HIGH 0xfa440700u
#define USE_END (1u << 18)
/* The fields of the end program's instructions. */
#define USE_OP(op) ((uint32_t)(op) << 27)
#define USE_TEST USE_OP(9)
#define USE_LOAD USE_OP(29)
#define USE_SPECIAL USE_OP(31)
#define USE_UNDER_P0 (1u << 24)
#define USE_COUNT_ONE (1u << 21)            /* of a load: a count, of one dword */
#define USE_ZEROS_LOW (2u << 30 | 2u << 28) /* src1 and src2 are #0, with both */
#define USE_ZEROS_HIGH (1u << 17 | 1u << 16)
#define TEST_XOR (3u << 18 | 2u << 14) /* of the low word */
#define TEST_NOT_ZERO (2u << 8 | 1u << 7)
#define TEST_ONE_LANE (1u << 12)
#define TEST_NO_RESULT (1u << 19 | 1u)     /* but the predicate, here p0 */
#define LOAD_AT_PA (1u << 2)               /* src0 is an attribute, here pa0 */
#define SPECIAL_WAIT (1u << 24 | 2u << 20) /* for the counter in 1:0 */
#define SPECIAL_NOP (5u << 6)
/* As a precaution, a task that computes nothing ends after what its PDS program loads into its
 * attributes. Behind the phase word it names a load of its own and waits for the counter of loads, 0.
 * The load never runs, since #0 never differs from itself, so its operands only have to be harmless:
 * one dword, the fewest, from the address in pa0, the attribute that every such task is given. */
#define WAIT_FOR_LOADS                                                                             \
    USE_ZEROS_LOW | TEST_XOR,                                                                      \
        USE_TEST | USE_ZEROS_HIGH | TEST_NO_RESULT | TEST_ONE_LANE | TEST_NOT_ZERO, USE_ZEROS_LOW, \
        USE_LOAD | USE_UNDER_P0 | USE_COUNT_ONE | USE_ZEROS_HIGH | LOAD_AT_PA, 0,                  \
        USE_SPECIAL | SPECIAL_WAIT
#define USE_FREE (1u << 21) /* of an emit's low word: the output partition is free after it */
#define TILE_TEMPS 4u
#define DEPTH_ONE 0x3f800000u
#define W_LIMIT 0x33d6bf95u /* 1e-7 */

/* The program that starts TASK once COUNT dwords from SOURCE are in its attributes; 0: at once. */
static uint32_t put_task(const struct poulsback_frame_bo *pds, uint32_t at, uint64_t source,
                         uint32_t count, const uint32_t task[3])
{
    struct sgx_vertex_secondary p;
    sgx_vertex_secondary_build(SGX_USE_SGX545, count, task, &p);
    if (count)
        p.words[p.source_word[0]] = (uint32_t)source;
    poulsback_frame_put(pds, at, p.words, 4u * p.word_count);
    return p.data_words;
}
/* The same for a pixel task at LINK without attributes; returns how a record names the program. */
static uint32_t put_pixel_task(const struct poulsback_frame_bo *pds, uint32_t at, uint32_t link)
{
    const uint32_t task[3] = {link, SGX545_PDS_TASK_PIXEL, 0};
    return sgx_frame_pds_word(pds->gpu_va + at, put_task(pds, at, 0, 0, task));
}
static void put_emit(const struct poulsback_frame_bo *code, uint32_t at, uint32_t count)
{
    uint32_t words[2u * EMIT_INSTRUCTIONS];
    emit_program(count, words);
    poulsback_frame_put(code, at, words, sizeof(words));
}
/* The program of pixels of one colour, packed as the target's back end takes it. */
static void put_colour(const struct poulsback_frame_bo *code, uint32_t at, uint32_t argb)
{
    uint32_t words[4] = {0, PHASE_HIGH};
    sgx_limm_compose(1, 0, argb, 1, words + 2);
    poulsback_frame_put(code, at, words, sizeof(words));
}
/* The record of COUNT dwords at RECORD, its task at TASK and the entry that runs it. */
static void put_state(const struct poulsback_frame_bo *pds, uint32_t task, uint32_t record,
                      const uint32_t *words, uint32_t count, uint32_t emit, bool last,
                      uint32_t entry[2])
{
    const uint32_t start[3] = {emit};
    poulsback_frame_put(pds, record, words, 4u * count);
    put_task(pds, task, pds->gpu_va + record, count, start);
    sgx_frame_state_entry(&sgx545_frame_core, pds->gpu_va + task, count, last, entry);
}
static void vertex_pds(uint64_t vertices, uint32_t link, uint32_t words[SGX_FRAME_VERTEX_PDS_WORDS])
{
    const struct sgx_vertex_pds_layout position = {1, {{0, 4, 16}}, {link}};
    struct sgx_vertex_pds p;
    sgx_vertex_pds_build(SGX_USE_SGX545, &position, &p);
    p.words[p.source_word[0]] = (uint32_t)vertices;
    memset(words, 0, 4u * SGX_FRAME_VERTEX_PDS_WORDS);
    memcpy(words, p.words, 4u * p.word_count);
}
#define VERTEX_PDS_DATA 8u

/* The record of a triangle on screen coordinates with WORD_A and the pixel task PROGRAM: all that
 * holds for the frame's tiles, which its draws keep, and a position alone. */
static void screen_record(const struct sgx_frame_state *s, uint32_t word_a, uint32_t program,
                          uint32_t state[OPEN_RECORD_WORDS])
{
    const uint32_t words[OPEN_RECORD_WORDS] = {
        1u << SGX_MTE_ISPA | 1u << SGX_MTE_ISPB | 1u << SGX_MTE_PDS | 1u << SGX_MTE_RGNCLIP |
            1u << SGX_MTE_WRAP | 1u << SGX_MTE_OUTSELECTS | 1u << SGX_MTE_WCLAMP |
            1u << SGX_MTE_MTECTRL | 1u << SGX_MTE_TEXSIZE | 1u << SGX_MTE_TEXFLOAT,
        word_a,
        COLOUR_CHANNELS,
        s->no_constants,
        NO_ATTRIBUTES,
        program,
        s->clip[0],
        s->clip[1],
        0,
        POSITION_ALONE,
        W_LIMIT,
        CONTROL | CONTROL_ON_SCREEN};
    memcpy(state, words, sizeof(words));
}
/* After a point the core loses triangles that it cuts, until it has drawn one whole: of each draw
 * the second and later ones that a plane, the view's depth or the guard band cuts. This one covers
 * the target's first pixel. It has to lie in the view: one beside it does not help, though one in the
 * view but outside its clip rectangle does. No pixel passes its depth test (24:22 never), and it
 * writes no colour (21) and no depth (20). */
#define SHOWS_NOWHERE 0x00300200u
/* The frame state's vertices: the opening's corners, both triangles' indices, and from row 4 on the
 * corners of the one after points. */
struct triangles {
    uint32_t opening[OPEN_CORNERS][4];
    uint16_t index[OPEN_CORNERS + 1u], small_index[OPEN_CORNERS + 1u];
    uint32_t small[OPEN_CORNERS][4];
};
_Static_assert(offsetof(struct triangles, small) == 4u * 16u, "its indices");

/* A stream opens with one triangle over the whole target, in the colour of the background: a tile
 * without an object would keep what the target holds. The second one stands after points. */
static bool frame_state(const struct poulsback_frame_bo bo[SGX_FRAME_MEMORIES], uint32_t width,
                        uint32_t height, bool colours, struct sgx_frame_state *s)
{
    const struct poulsback_frame_bo *pds = &bo[SGX_FRAME_PDS], *mesh = &bo[SGX_FRAME_VERTICES],
                                    *vertex = &bo[SGX_FRAME_VERTEX_CODE],
                                    *fragment = &bo[SGX_FRAME_FRAGMENT_CODE];
    const uint32_t w = uint_f32(2u * width), h = uint_f32(2u * height), one = DEPTH_ONE;
    const uint32_t two = uint_f32(2);
    const struct triangles triangles = {{{0, 0, one, one}, {w, 0, one, one}, {0, h, one, one}},
                                        {0, 1, 2},
                                        {4, 5, 6},
                                        {{0, 0, one, one}, {two, 0, one, one}, {0, two, one, one}}};
    /* the position to the outputs and to the vertex buffer, and in a phase of its own, which follows
     * the culling, to the TA */
    uint32_t copy[] = {3,           0xfa440200u, 0xa0000000u, 0x28a13001u, 0xa0000000u,
                       0xfb27d400u, 0,           PHASE_HIGH,  0xa0200000u, 0xfb275400u};
    static const uint32_t idle_program[2] = {0, 0xfa4c0700u}; /* a last phase that ends at once */
    static const uint32_t pass_end[4] = {0, PHASE_HIGH, 0, 0xf8308000u | USE_END};
    static const uint32_t nothing[4] = {0, PHASE_HIGH, 0, 0xf8000140u | USE_END};
    /* the box of the render in 32 x 32 pixels, each less 1 */
    const uint32_t end[END_RECORD_WORDS] = {
        1u << SGX_MTE_TERMINATE, ((width + 31u) / 32u - 1u) << 16 | ((height + 31u) / 32u - 1u)};
    uint32_t program[SGX_FRAME_VERTEX_PDS_WORDS], small[OPEN_RECORD_WORDS];
    static const uint32_t vertex_at[] = {COPY, IDLE, OPEN_EMIT, DRAW_EMIT, END_EMIT},
                          fragment_at[] = {PASS_END, NO_CONSTANTS};
    uint32_t v[5], f[2];
    if (!use_links(vertex, vertex_at, 5, 0, v) || !use_links(fragment, fragment_at, 2, 1, f))
        return false;
    const uint32_t idle = v[1], end_emit = v[4], no_constants = f[1];
    /* the opening's record is a task's of its own frame (open) */
    *s = (struct sgx_frame_state){.colours = colours,
                                  .copy = v[0],
                                  .open_emit = v[2],
                                  .draw_emit = v[3],
                                  .pass_end = f[0],
                                  .clip = {(width + 31u) / 32u - 1u, (height + 15u) / 16u - 1u}};
    copy[0] = first_word(copy, vertex->gpu_va + COPY);
    poulsback_frame_put(vertex, COPY, copy, sizeof(copy));
    poulsback_frame_put(vertex, IDLE, idle_program, sizeof(idle_program));
    put_emit(vertex, OPEN_EMIT, OPEN_RECORD_WORDS);
    put_emit(vertex, DRAW_EMIT, DRAW_RECORD_WORDS);
    put_emit(vertex, END_EMIT, END_RECORD_WORDS);
    poulsback_frame_put(fragment, PASS_END, pass_end, sizeof(pass_end));
    poulsback_frame_put(fragment, NO_CONSTANTS, nothing, sizeof(nothing));
    poulsback_frame_put(mesh, 0, &triangles, sizeof(triangles));
    /* a program without a task would stop the pixel tasks after a few tiles */
    s->no_constants = put_pixel_task(pds, NO_CONSTANTS_PDS, no_constants);
    const uint32_t idle_task[3] = {idle};
    constants_entry(pds->gpu_va + IDLE_PDS, put_task(pds, IDLE_PDS, 0, 0, idle_task), 0, s->idle);
    vertex_pds(mesh->gpu_va, s->copy, program);
    poulsback_frame_put(pds, OPEN_VERTEX_PDS, program, sizeof(program));
    /* after the state: the list, whose word 3 sets the count without a wrap, one vertex to a task
     * and to a partition */
    const uint32_t list[] = {TRIANGLES | 1u << 23 | OPEN_CORNERS,
                             (uint32_t)mesh->gpu_va + (uint32_t)offsetof(struct triangles, index),
                             1u << 26,
                             0x003fffffu,
                             (uint32_t)((pds->gpu_va + OPEN_VERTEX_PDS) >> 4),
                             1u << 24 | 1u << 7 | VERTEX_PDS_DATA / 4u};
    memcpy(s->mask + 2, s->idle, sizeof(s->idle));
    memcpy(s->mask + 4, list, sizeof(list));
    screen_record(s, SHOWS_NOWHERE, s->no_constants, small);
    memcpy(s->after_points, s->mask, sizeof(s->mask));
    s->after_points[5] = (uint32_t)mesh->gpu_va + (uint32_t)offsetof(struct triangles, small_index);
    put_state(pds, AFTER_POINTS_TASK, AFTER_POINTS_RECORD, small, OPEN_RECORD_WORDS, s->open_emit,
              false, s->after_points);
    /* the scene's last state goes through pipe 2 */
    put_state(pds, END_TASK, END_RECORD, end, END_RECORD_WORDS, end_emit, true, s->end);
    s->end[1] ^= 3u << 13;
    s->end[2] = s->idle[0] | 0x20000000u;
    s->end[3] = s->idle[1];
    s->end[4] = 0xc0000000u;
    return true;
}
/* The background's leaf of PDS: its pixel program, then the opening's record and task, whose pixels
 * run that program, too. */
enum { OPEN_RECORD = 64, OPEN_TASK = 128 };
static void open(const struct sgx_frame_state *s, bool depth_clear, bool loaded,
                 const struct poulsback_frame_bo *pds, uint32_t pds_at,
                 uint32_t header[SGX_FRAME_HEADER_WORDS])
{
    uint32_t state[OPEN_RECORD_WORDS];
    /* depth: always, and written for a clear only (24:22, 20); no pixels over the target's old
     * picture (21), whose program reads what this triangle lacks */
    screen_record(s, (depth_clear ? 0x01c00200u : 0x01d00200u) | (loaded ? 1u << 21 : 0u),
                  loaded ? s->no_constants : sgx_frame_pds_word(pds->gpu_va + pds_at, 4), state);
    memcpy(header, s->mask, sizeof(s->mask));
    put_state(pds, pds_at + OPEN_TASK, pds_at + OPEN_RECORD, state, OPEN_RECORD_WORDS, s->open_emit,
              false, header);
}

/* ---- the frame writer's own kinds of draw ---- */

static void cpu_draw(const struct sgx_frame_state *s, const struct sgx_frame_kind *kind,
                     uint32_t count, uint64_t vertices, uint64_t indices, uint64_t pds,
                     uint32_t program[SGX_FRAME_VERTEX_PDS_WORDS],
                     uint32_t list[SGX_FRAME_CPU_LIST_WORDS])
{
    const struct sgx_frame_vertex_task v = {
        .inputs = 4, .outputs = 4, .pds = pds, .data_words = VERTEX_PDS_DATA};
    sgx_frame_vertex_pds(kind, vertices, program);
    memcpy(list, s->idle, sizeof(s->idle));
    /* sixteen vertices of a position fit beside any constants */
    index_list(TRIANGLES | count, 0, indices, &v, 0, list + 2);
}
static uint32_t channel(uint32_t word)
{
    float value;
    memcpy(&value, &word, 4);
    return value >= 1.0f ? 255u : value > 0.0f ? (uint32_t)(value * 255.0f + 0.5f) : 0u;
}
static bool frame_kind(const struct sgx_frame_state *s, const struct poulsback_frame_shape *shape,
                       const struct sgx_frame_place at[SGX_FRAME_PARTS],
                       struct sgx_frame_kind *kind)
{
    const struct sgx_frame_place *program = &at[SGX_FRAME_PROGRAM],
                                 *pixel = &at[SGX_FRAME_PIXEL_PDS], *task = &at[SGX_FRAME_TASK],
                                 *record = &at[SGX_FRAME_RECORD];
    /* a draw with inputs brings its program and outputs (sends_colour) and never runs this one */
    static const uint32_t none[4];
    const uint32_t *c = shape->shade == POULSBACK_FRAME_SOLID ? shape->colour : none;
    if (POULSBACK_SELFCHECK && !sgx_frame_kind_placed(&sgx545_frame_core, shape, false, at))
        return false;
    const uint32_t link = use_link(program->bo, program->offset, 1);
    const uint64_t record_va = record->bo->gpu_va + record->offset;
    const uint32_t start[3] = {s->draw_emit};
    if (link == SGX_FRAME_NO_LINK)
        return false;
    put_colour(program->bo, program->offset,
               channel(c[3]) << 24 | channel(c[0]) << 16 | channel(c[1]) << 8 | channel(c[2]));
    uint32_t state[DRAW_RECORD_WORDS] = {
        1u << SGX_MTE_ISPA | 1u << SGX_MTE_ISPB | 1u << SGX_MTE_PDS | 1u << SGX_MTE_VIEWPORT |
            1u << SGX_MTE_OUTSELECTS | 1u << SGX_MTE_MTECTRL | 1u << SGX_MTE_TEXSIZE |
            1u << SGX_MTE_TEXFLOAT,
        /* depth LESS and written, or ALWAYS and not (24:22, 20) */
        shape->no_depth ? 0x01d00200u : 0x00400200u, COLOUR_CHANNELS, s->no_constants,
        NO_ATTRIBUTES, put_pixel_task(pixel->bo, pixel->offset, link),
        [VIEWPORT_AT + 6u] = POSITION_ALONE, CONTROL | shape->cull};
    sgx_frame_viewport(uint_f32(shape->width), uint_f32(shape->height), state + VIEWPORT_AT);
    poulsback_frame_put(record->bo, record->offset, state, sizeof(state));
    put_task(task->bo, task->offset, record_va, DRAW_RECORD_WORDS, start);
    sgx_frame_state_entry(&sgx545_frame_core, task->bo->gpu_va + task->offset, DRAW_RECORD_WORDS,
                          false, kind->entry);
    vertex_pds(0, s->copy, kind->vertex_pds);
    return true;
}

/* ---- the end of a tile ---- */

/* A place for each of some targets in the slot's code, so that targets which take turns change no
 * code. */
#define TILE_PLACES 3584u
/* In the store's second word: the target's pixels lie in tiles of 16 x 16, the tiles in rows, and a
 * pixel's number in its tile has Y's bits in the even places and X's in the odd ones. A row has as
 * many tiles as the stored pixels need, whatever the row's length in the store says, so the frame has
 * the level's size. */
#define STORE_TILED (1u << 23)
#define TILE_PLACE 64u
/* The program of an event has what has come about in its input 1, and the place in input 0: X in 8:0,
 * in 16 pixels, and Y in 18:9, in 8. Each half of a tile, 16 x 16 pixels, has an end of its own. */
#define EVENT_TILE (1u << 1)
#define EVENT_LAST (1u << 2) /* with EVENT_TILE, in both halves of a frame's last tile */
#define EVENT_PASS (1u << 3)
#define EVENT_PLACE 0x7ffffu
/* Of the store's second word, which has the place from bit 3 on and the last tile at 22. */
#define STORE_TASK (1u << 23)
static bool tile_end(const struct sgx_frame_state *s, const struct poulsback_frame_desc *d,
                     const struct poulsback_frame_bo *pds, uint32_t event_at,
                     const struct poulsback_frame_bo *code)
{
    /* The pixels' form in memory, by the target's: whole pixels, then one byte of them, which NUMBER
     * names as the SGX535's SRCSEL does (0 the alpha, 1 the red), and their lower two, where a
     * program for R8G8 leaves red and green. */
    static const uint8_t form[] = {0, 3, 4, 5, 8, 8, 0x1b}, number[] = {0, 0, 0, 0, 0, 1, 0};
    const struct poulsback_frame_surface *t = &d->target;
    if (!t->address || t->address > UINT32_MAX || t->format >= sizeof(form))
        return false;
    const uint32_t code_at =
        TILE_PLACES + TILE_PLACE * ((uint32_t)t->address * UINT32_C(0x9e3779b1) >> 29);
    const uint32_t link = use_link(code, code_at, 1);
    if (link == SGX_FRAME_NO_LINK)
        return false;
    /* r0 and r1: the first and the last pixel that is stored, y above x; r2: the pairs of pixels in
     * a row less one, stored; r3: the address */
    uint32_t use[14] = {0, PHASE_HIGH};
    const uint32_t r[4] = {t->left, (d->height - 1u) << 16 | (d->width - 1u),
                           (t->row - 1u) / 2u << 16 | 0x8000u, (uint32_t)t->address};
    for (uint32_t i = 0; i < 4; i++)
        sgx_limm_compose_flags(0, i, r[i], 0, 0, 0, use + 2u + 2u * i);
    use[10] = 0x20000080u | USE_FREE;
    use[11] = 0xfb210100u;
    use[12] = 0x20008180u | (uint32_t)form[t->format] << 22 | USE_FREE;
    use[13] =
        0xfb210040u | (uint32_t)number[t->format] << 3 | USE_END | (t->twiddled ? STORE_TILED : 0u);
    /* A pass that needs its end, as that of a program that discards, goes on only when a task has run
     * for it: PASS_END. It is asked first, as a frame of many such passes has more of their ends than
     * of tiles'. The end of a tile starts the store. The recorded events were for one of the two;
     * one with neither starts nothing. */
    const uint32_t program[32] = {
        link | sgx545_pds_task_temps(TILE_TEMPS), /* ds0[0], and ds0[1] is 0 */
        [2] = EVENT_PASS,                         /* ds1[0] */
        [3] = EVENT_TILE,                         /* ds1[1] */
        [4] = s->pass_end,                        /* ds0[2], and ds0[3] is 0 */
        [6] = EVENT_PLACE,                        /* ds1[2] */
        [7] = EVENT_LAST,                         /* ds1[3] */
        [10] = STORE_TASK,                        /* ds1[4] */
        [16] =                                    /* the code, behind as much data as 0xa60 says */
        0xcf820030,                               /* and ds0[48], ir1, ds1[0] */
        0x87600000,                               /* tstz p0, ds0[48] */
        0x90000005,                               /* p0 bra 5 */
        0x070402a5,                               /* movs doutu, ds0[2], ds0[3], ds0[3], ds0[3] */
        0xaf000000,                               /* halt */
        0xcf820430,                               /* 5: and ds0[48], ir1, ds1[1] */
        0x87600000,                               /* tstz p0, ds0[48] */
        0x9000000f,                               /* p0 bra 15 */
        0xcf800830,                               /* and ds0[48], ir0, ds1[2] */
        0xcf820c31,                               /* and ds0[49], ir1, ds1[3] */
        0xf7300330,                               /* shl ds0[48], ds0[48], #3 */
        0xf7311470,                               /* shl ds1[48], ds0[49], #20 */
        0xc760c030,                               /* or ds0[48], ds0[48], ds1[48] */
        0xc7601070,                               /* or ds1[48], ds0[48], ds1[4] */
        0x070304a5,                               /* movs doutu, ds0[0], ds1[48], ds0[1], ds0[1] */
        0xaf000000,                               /* 15: halt */
    };
    _Static_assert(sizeof(use) <= TILE_PLACE && sizeof(program) <= SGX_FRAME_EVENT_BYTES,
                   "the event's places");
    poulsback_frame_put(code, code_at, use, sizeof(use));
    poulsback_frame_put(pds, event_at, program, sizeof(program));
    return true;
}

/* ---- the background and the registers ---- */

#define ONE_SET 0x202u /* the object's second word of raster state: one set of coordinates */
#define OBJECT_ONE_SET (1u << 25)

static void background_rows(uint64_t va, uint32_t width, uint32_t height,
                            struct sgx_texture_words *words)
{
    static const struct sgx_texture_sampler nearest = {
        .wrap = {SGX_WRAP_CLAMP_TO_EDGE, SGX_WRAP_CLAMP_TO_EDGE}};
    struct sgx_texture_layout layout;
    /* no such rows: no address, which a background refuses */
    if (sgx545_texture_layout_init(&layout, SGX_TEXTURE_2D, SGX_TEXEL_B8G8R8A8_UNORM, width, height,
                                   1, 0, true) != SGX_TEXTURE_OK ||
        sgx545_texture_words(&layout, &nearest, &(struct sgx_texture_view){0}, (uint32_t)va,
                             words) != SGX_TEXTURE_OK)
        *words = (struct sgx_texture_words){0};
}
/* The background's pixel program for the texture of B, at PDS_AT, and how the object names it. */
static bool put_sample(const struct poulsback_frame_bo *pds, uint32_t pds_at, uint32_t link,
                       const struct poulsback_frame_background *b, uint32_t name[2])
{
    const struct sgx_pixel_pds_request r = {.link = link,
                                            .temps = b->replicate,
                                            .iteration_count = 1,
                                            .iteration = {SGX545_PIXEL_PDS_SCREEN_TEXTURE},
                                            .texture_mask = 1,
                                            .texture = {b->texture}};
    struct sgx_pixel_pds p;
    if (!b->texture.word[2] || !sgx545_pixel_pds_build(&r, &p) || 4u * p.word_count > OPEN_RECORD ||
        !sgx545_pixel_pds_state(1, r.temps, 0, &name[0]))
        return false;
    poulsback_frame_put(pds, pds_at, p.words, 4u * p.word_count);
    name[1] = sgx_frame_pds_word(pds->gpu_va + pds_at, p.data_words);
    return true;
}
static bool background(const struct sgx_frame_state *s, const struct poulsback_frame_background *b,
                       uint32_t width, uint32_t height, const struct poulsback_frame_bo *code,
                       uint32_t code_at, const struct poulsback_frame_bo *pds, uint32_t pds_at,
                       const struct poulsback_frame_bo *object)
{
    const uint32_t link = use_link(code, code_at, 1);
    /* The corners' x and y in 24 bits, 1/256 of a pixel from -4096 on. A colour's object lies half a
     * pixel up and left. A texture's does not: a pixel takes its coordinates at its middle, and that
     * is the texel's middle, too. */
    const uint32_t start = (4096u << 8) - (b->sampled ? 0u : 128u), right = start + (width << 8),
                   bottom = start + (height << 8), depth = DEPTH_ONE;
    uint32_t words[23] = {s->no_constants, NO_ATTRIBUTES}, n = 3;
    if (link == SGX_FRAME_NO_LINK || (b->sampled && (b->texture.word[2] & 3u)) ||
        /* 32: the longest program, and the step between a continuation's two */
        !sgx_frame_background_placed(code, code_at, 32, pds, pds_at, OPEN_TASK + 44u, object))
        return false;
    if (b->sampled) {
        /* mov.end o0, pa0: the texel as it was read */
        static const uint32_t hand_on[4] = {0, PHASE_HIGH, 0xa0000000u, 0x28a10001u | USE_END};
        /* unpckf32u8.scale r0, pa0.0, then pcku8f32.scale o0, r0, r0 for the bytes 1 and 2 and,
         * with .end, for 0 and 3: the same byte again, as the compiler packs a colour */
        static const uint32_t replicate[8] = {0,           PHASE_HIGH,           0xa0040000u,
                                              0x40a101bcu, 0x00040000u,          0x40801c19u,
                                              0x00040000u, 0x40801c25u | USE_END};
        /* the coordinates at the top left, the top right and the bottom left */
        const float uv[6] = {b->uv[0], b->uv[2], b->uv[1], b->uv[2], b->uv[0], b->uv[3]};
        if (!put_sample(pds, pds_at, link, b, words + 1))
            return false;
        poulsback_frame_put(code, code_at, b->replicate ? replicate : hand_on,
                            b->replicate ? sizeof(replicate) : sizeof(hand_on));
        memcpy(words + n, uv, sizeof(uv));
        n += 6u;
        words[n + 1u] = ONE_SET;
    } else {
        put_colour(code, code_at, b->colour);
        words[2] = put_pixel_task(pds, pds_at, link);
    }
    n += 6u; /* the raster state */
    /* 80 bits each: y, x and the depth without gaps */
    const uint32_t corners[8] = {start | start << 24,
                                 start >> 8 | depth << 16,
                                 depth >> 16 | start << 16,
                                 start >> 16 | right << 8,
                                 depth,
                                 bottom | start << 24,
                                 start >> 8 | depth << 16,
                                 depth >> 16};
    memcpy(words + n, corners, sizeof(corners));
    poulsback_frame_put(object, 0, words, 4u * (n + 8u));
    return true;
}

#define VALUE SGX_FRAME_VALUE
#define ADDRESS SGX_FRAME_ADDRESS
#define STENCIL(offset, side)                                                                      \
    {offset, (side).stencil_at ? ZS_STENCIL_BASE : 0u, (side).stencil_at ? (side).bo : 0u,         \
     (side).stencil_at}
/* The planes of depth and stencil in memory: 32-bit floats and, apart, a byte of stencil for each
 * pixel, both in rows of whole 32 pixels. */
#define ZS_PLANE (1u << 20)
#define ZS_LOAD 0x4002u /* in every tile */
#define ZS_LOAD_STENCIL 0x2000u
#define ZS_STORE 0x40000u
#define ZS_STORE_UNTOUCHED 4u /* in every tile */
#define ZS_STORE_STENCIL 0x20000u
#define ZS_STENCIL_BASE (1u << 31)
/* One side of the planes, the loads or the stores: the buffer and where its stencil begins, 0
 * without one. A side that the job does not use has its bases, too, for a render in parts. */
struct zs_side {
    uint32_t bo, stencil_at;
};
static struct zs_side zs_side(const struct poulsback_frame_zs *zs, bool scratch)
{
    if (scratch)
        return (struct zs_side){zs->scratch_bo, zs->scratch_stencil ? zs->scratch_stencil_at : 0};
    return (struct zs_side){zs->bo, zs->stencil_at};
}
static uint32_t zs_control(const struct poulsback_frame_zs *zs, struct zs_side load,
                           struct zs_side store)
{
    uint32_t v = ZS_PLANE | (zs->pitch / 32u - 1u) << 3;
    if (zs->load)
        v |= ZS_LOAD | (load.stencil_at ? ZS_LOAD_STENCIL : 0u);
    if (zs->store)
        v |= ZS_STORE | (zs->store_untouched ? ZS_STORE_UNTOUCHED : 0u) |
             (store.stencil_at ? ZS_STORE_STENCIL : 0u);
    return v;
}

static bool registers(const struct poulsback_frame_desc *d, const struct sgx_frame_places *at,
                      struct poulsback_frame_job *job)
{
    const struct zs_side none = {0};
    const struct zs_side load = d->raster_only ? none : zs_side(&d->zs, d->zs.load_scratch);
    const struct zs_side store = d->raster_only ? none : zs_side(&d->zs, d->zs.store_scratch);
    const struct poulsback_submit_reg ta[] = {
        ADDRESS(0x238, at->pds, at->stream_at),
        VALUE(0x218, 0x01400000), /* the scene ends with this start */
        VALUE(0x23c, 0xa2),
        VALUE(0x240, 0x358637bd),
        VALUE(0x244, 0x358637bd),
    };
    const struct poulsback_submit_reg raster[] = {
        /* the job's own, then what every job has */
        /* Bit 8 has the tiles without an object drawn, too. The opening triangle leaves none, but
         * where it writes no pixels or no depth, the old ones have to come from memory in every
         * tile: either of the two asks for the bit. */
        VALUE(0x414, d->sampled || d->zs.load ? 0xf0100 : 0xf0000),
        ADDRESS(0xa5c, at->pds, at->event_at),
        {0x4c4, d->sampled ? OBJECT_ONE_SET : 0u, at->object, 0},
        /* the draw mask's buffer has to lie behind this address, too */
        ADDRESS(0xcb0, d->raster_only ? at->object : d->zs.bo, 0),
        VALUE(0x400, 0x80),
        /* the polygon offset until an object brings another (sgx545_isp_offset) */
        VALUE(0x41c, d->offset[0]),
        VALUE(0x420, d->offset[1]),
        VALUE(0x424, d->offset[2]),
        VALUE(0x480, d->raster_only ? 0u : zs_control(&d->zs, load, store)),
        ADDRESS(0x484, load.bo, 0),
        ADDRESS(0x488, store.bo, 0),
        STENCIL(0x48c, load),
        STENCIL(0x490, store),
        VALUE(0x4bc, d->raster_only ? 0x200 : 0x300), /* the start: of the raster alone */
        VALUE(0x4b8, DEPTH_ONE),
        VALUE(0x4dc, 0),
        VALUE(0xa60, 4), /* the event program's data, in fours */
        VALUE(0xa64, 1), /* its temporaries, in fours */
    };
    /* the raster alone names no planes */
    if (d->zs.tiled || (d->raster_only && (d->zs.load || d->zs.store)))
        return false;
    SGX_FRAME_REGISTERS(job, ta, ta);
    SGX_FRAME_REGISTERS(job, raster, raster);
    if (d->raster_only)
        job->ta_count = 0;
    /* The kernel's own words name an order for a job that names none. */
    _Static_assert(sizeof(raster) < sizeof(job->raster), "a register for the order");
    if (d->order)
        job->raster[job->raster_count++] = (struct poulsback_submit_reg)VALUE(
            0x404, 3u | (d->order & POULSBACK_FRAME_FROM_RIGHT ? 0x10u : 0u) |
                       (d->order & POULSBACK_FRAME_FROM_BOTTOM ? 0x20u : 0u));
    return true;
}

const struct sgx_frame_core sgx545_frame_core = {
    .use = SGX_USE_SGX545,
    .lacks = SGX_FRAME_LACKS_LEVEL_PARTS | SGX_FRAME_LACKS_DISCARDS,
    /* 32 bytes of data, pipe 1 */
    .state_entry = 2u << 26 | 0x02020400u | 1u << 13,
    .keeps_draw = true,
    .mask_in_depth = true,
    .stencil_apart = true,
    .offset_apart = true,
    .counts_apart = true,
    .edges_stay = true,
    .orders_tiles = true,
    .sends_colour = true,
    .output_groups = 1u << SGX_MTE_OUTSELECTS | 1u << SGX_MTE_MTECTRL | 1u << SGX_MTE_TEXSIZE |
                     1u << SGX_MTE_TEXFLOAT,
    .emit_instructions = SGX_FRAME_EMIT_INSTRUCTIONS,
    .emit_step = EMIT_INSTRUCTIONS << 4,
    .emit_programs = emit_programs,
    /* WAIT_FOR_LOADS, so that the task ends after its constants have arrived */
    .end_instructions = SGX_FRAME_END_INSTRUCTIONS,
    .end_program = {0, PHASE_HIGH, WAIT_FOR_LOADS, 0, USE_SPECIAL | SPECIAL_NOP | USE_END},
    .first_word = first_word,
    .use_link = use_link,
    .vertex_task = sgx545_vertex_task,
    .outputs = outputs,
    .gpu_draw = gpu_draw,
    .iterate = sgx545_pixel_pds_iterate,
    .point_place = SGX545_PIXEL_PDS_POINT_PLACE,
    .pixel_pds = sgx545_pixel_pds_build,
    .pixel_inputs = pixel_inputs,
    .pixel_word = sgx545_pixel_pds_state,
    .header_words = 10,
    .end_words = 5,
    .cpu_list_words = 2u + LIST_WORDS,
    .after_points_words = SGX_FRAME_AFTER_POINTS_WORDS,
    .part = {[SGX_FRAME_PROGRAM] = {SGX_FRAME_FRAGMENT_CODE, {16, 16}, 32},
             [SGX_FRAME_PIXEL_PDS] = {SGX_FRAME_PDS, {24, 24}, 32},
             [SGX_FRAME_TASK] = {SGX_FRAME_PDS, {44, 44}, 32},
             [SGX_FRAME_RECORD] = {SGX_FRAME_PDS, {64, 64}, 16}},
    .state = frame_state,
    .kind = frame_kind,
    .cpu_draw = cpu_draw,
    .open = open,
    .tile_end = tile_end,
    .background = background,
    .registers = registers,
    .texture_layout = sgx545_texture_layout_init,
    .texture_rows = sgx545_texture_layout_pitched,
    .texture_words = sgx545_texture_words,
    .texture_from = 0xf0000000u,
    .background_rows = background_rows,
};
