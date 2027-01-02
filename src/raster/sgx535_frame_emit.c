// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_frame_emit.h"
#include "sgx535_pds_use_link.h"
#include "sgx535_pds_words.h"
#include "sgx535_pixel_event.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_limm_fields.h"
#include "sgx535_mte_state.h"
#include "sgx535_vertex.h"
#include "sgx535_vertex_pds.h"
#include "sgx535_vertex_use.h"
#include "sgx535_window_programs.h"
#include "sgx535_bytes.h"
#include "poulsback_selfcheck.h"
#include "sgx535_zls.h"
#include <string.h>

/* ---- addresses in words ---- */

/* BYTES at OFFSET lie in BO, and their address is a multiple of ALIGNMENT. */
static bool placed(const struct poulsback_frame_bo *bo, uint32_t offset, uint32_t bytes,
                   uint32_t alignment)
{
    return offset <= bo->size && bytes <= bo->size - offset &&
           !((bo->gpu_va + offset) & (alignment - 1u));
}
/* BO is whole pages between LOW and HIGH, where the words that name it reach. */
static bool in_window(const struct poulsback_frame_bo *bo, uint32_t low, uint32_t high)
{
    return bo->handle && bo->size >= 4096u && !((bo->gpu_va | bo->size) & 4095u) &&
           bo->gpu_va >= low && bo->gpu_va < high && bo->size <= high - bo->gpu_va;
}

/* The DOUTU0 fields that start the USE program at OFFSET of BO, a vertex task's or a pixel task's
 * (PIXEL 1); SGX_FRAME_NO_LINK when the program does not lie in one 32 KiB code page. */
static uint32_t use_link(const struct poulsback_frame_bo *bo, uint32_t offset, uint32_t pixel)
{
    /* the code banks: a vertex and a pixel one for each 512 KiB window */
    const uint32_t bank = 3u + 2u * (uint32_t)((bo->gpu_va - SGX_FRAME_CODE_VA) / 0x80000u) + pixel;
    const struct sgx535_use_code_bank_input code = {(uint32_t)bo->gpu_va, (uint32_t)bo->size,
                                                    (uint32_t)bo->gpu_va + offset, bank, pixel};
    struct sgx535_pds_use_link_projection link;
    return sgx535_pds_use_link_project(&code, &link) == SGX535_PDS_USE_LINK_OK ? link.address_fields
                                                                               : SGX_FRAME_NO_LINK;
}

/* ---- state tasks ---- */

#define DRAW_RECORD_WORDS 16u
#define VIEWPORT_AT 5u /* in it */
#define TERMINATE_RECORD_WORDS 2u
#define DRAW_GROUPS                                                                                \
    (1u << SGX535_MTE_ISPA | 1u << SGX535_MTE_PDS | 1u << SGX535_MTE_VIEWPORT |                    \
     1u << SGX535_MTE_OUTSELECTS | 1u << SGX535_MTE_WCLAMP | 1u << SGX535_MTE_MTECTRL |            \
     1u << SGX535_MTE_TEXSIZE)
#define QUAD_GROUPS                                                                                \
    (1u << SGX535_MTE_ISPA | 1u << SGX535_MTE_ISPC | 1u << SGX535_MTE_PDS |                        \
     1u << SGX535_MTE_RGNCLIP | 1u << SGX535_MTE_OUTSELECTS | 1u << SGX535_MTE_MTECTRL |           \
     1u << SGX535_MTE_TEXSIZE)

/* The PDS program that DMAs a record of COUNT dwords at RECORD into a vertex task's attributes and
 * starts LINK, the USE program that emits it, once they are there. */
static void state_task(uint64_t record, uint32_t count, uint32_t link,
                       uint32_t words[SGX535_FRAME_TASK_BYTES / 4u])
{
    const uint32_t task[SGX535_FRAME_TASK_BYTES / 4u] = {(uint32_t)record,
                                                         0x80000000u | (count - 1u) << 21 |
                                                             (count - 1u),
                                                         SGX535_PDS_TASK_WAITS_DMA | link,
                                                         [12] = sgx535_pds_dma(0),
                                                         sgx535_pds_task(1, 2),
                                                         SGX535_PDS_HALT};
    memcpy(words, task, sizeof(task));
}
static void terminate(const struct sgx535_frame_state *s, uint32_t width, uint32_t height,
                      uint32_t tile_x, uint32_t tile_y, const struct poulsback_frame_bo *pds,
                      uint32_t task, uint32_t record, uint32_t end[SGX_FRAME_END_WORDS])
{
    /* the group TERMINATE alone: the render clip's box of 16-pixel tiles, the last column (23:16)
     * and row (7:0) past the first (31:24, 15:8) */
    const uint32_t words[TERMINATE_RECORD_WORDS] = {1u << SGX535_MTE_TERMINATE,
                                                    tile_x << 24 | (width + 15u) / 16u << 16 |
                                                        tile_y << 8 | (height + 15u) / 16u};
    uint32_t program[SGX535_FRAME_TASK_BYTES / 4u];
    state_task(pds->gpu_va + record, TERMINATE_RECORD_WORDS, s->terminate, program);
    poulsback_frame_put(pds, record, words, sizeof(words));
    poulsback_frame_put(pds, task, program, sizeof(program));
    sgx_frame_state_entry(&sgx535_frame_core, pds->gpu_va + task, TERMINATE_RECORD_WORDS, true,
                          end);
    end[2] = 0xc0000000u;
}

/* ---- index lists ---- */

/* An INDEXLIST's word 0 for triangles, over the vertex count */
#define SGX535_FRAME_TRIANGLES 0x81400000u
/* A list's words 2, 4 and 5 describe the draw's vertices. An output partition is 64
 * dwords of vertices in whole 16-byte units, at most 16: w4 PARTSIZE 31:28 is their number less 1,
 * w5 VERTEXSIZE 31:25 a vertex and w5 VTXADVANCE 24:23 min(PARTSIZE, 3). The MTE reads the vertices
 * at the output selects' size, so VERTEXSIZE and PARTSIZE must name the same size, or every vertex
 * after the first of a partition is read at the wrong offset.
 *
 * w2 31:28 is the maximum of input instances less 1: the conservative 458-PA allowance and the
 * vertex half of the 384-temporary store, at most 16. A partition never holds more vertices than
 * the declared instances (HW-SHADER-013): beside a raster the vertex tasks overran the attributes of
 * pixel tasks (the PBE wrote through garbage addresses), and an index list naming one vertex stalled
 * the TA. */
static void index_list(uint32_t head, uint32_t options, uint64_t indices,
                       const struct sgx535_frame_vertex_task *v,
                       uint32_t list[SGX535_FRAME_LIST_WORDS])
{
    const uint32_t size = (v->outputs + 3u) / 4u;
    uint32_t instances = 458u / v->inputs, partition = 16u / size;
    if (instances > 16u)
        instances = 16u;
    if (v->temps && instances > 192u / v->temps)
        instances = 192u / v->temps;
    if (partition > instances)
        partition = instances;
    sgx_frame_list(head, options, indices, v, instances, partition, list);
    list[4] = size << 25 | (partition < 4u ? partition - 1u : 3u) << 23 | v->inputs / 4u << 8 |
              v->data_words / 4u;
}

/* ---- the frame state ---- */

/* Places in the state's BOs. The quads are the two fullscreen objects that open a stream. A PDS
 * program and a USE program start on 32 bytes, a record on 16. */
enum {
    QUAD_VERTEX_PDS = 64,
    HALT = 192,
    TERMINATE_RECORD = 208,
    MASK_TASK = 224,
    TERMINATE_TASK = 352,
    MASK_RECORD = 640,
    CLEAR_PIXEL_PDS = 896,
    CLEAR_TASK = 960,
    CLEAR_RECORD = 1024
};
enum { DRAW_COPY, QUAD_COPY = 16, QUAD_EMIT = 32, DRAW_EMIT = 48, TERMINATE_EMIT = 64 };
enum { PASS_END, TILE_OUT = 16, CLEAR_PROGRAM = 1568, TILE_OUT_RED = 1584 };
static uint32_t pass_end_at(bool colours)
{
    return colours ? 160u : 32u;
}
static uint32_t quads_at(bool colours)
{
    return colours ? 96u : 48u;
}
#define QUAD_VERTICES_BYTES 64u
#define QUAD_RECORD_WORDS 11u

static void put_copy(const struct poulsback_frame_bo *code, uint32_t at, uint32_t dwords)
{
    struct sgx535_vertex_use_projection copy;
    sgx535_vertex_use_project(SGX_USE_SGX535, dwords, &copy);
    poulsback_frame_put(code, at, copy.words, 8u * copy.instruction_count);
}
static void put_emit(const struct poulsback_frame_bo *code, uint32_t at, uint32_t dwords)
{
    uint32_t words[4];
    sgx535_mte_emit_program(dwords, words);
    poulsback_frame_put(code, at, words, sizeof(words));
}
/* A pixel PDS program without iterations or textures: it starts LINK's USE program, which uses TEMPS
 * temporaries. */
static void put_pixel_pds(const struct poulsback_frame_bo *pds, uint32_t at, uint32_t link,
                          uint32_t temps)
{
    const uint32_t words[14] = {link, temps << 27, [8] = 0x20u, [12] = sgx535_pds_task(0, 0),
                                SGX535_PDS_HALT};
    poulsback_frame_put(pds, at, words, sizeof(words));
}
/* The vertex PDS program of DWORDS a vertex, packed at VERTICES, for the USE program LINK. */
static void vertex_pds(uint32_t dwords, uint64_t vertices, uint32_t link,
                       uint32_t words[SGX535_FRAME_VERTEX_PDS_WORDS])
{
    struct sgx535_vertex_pds_program program;
    sgx535_vertex_pds_project(dwords, dwords, &program);
    program.words[0] = (uint32_t)vertices;
    program.words[4] |= link;
    memcpy(words, program.words, SGX535_FRAME_VERTEX_PDS_WORDS * 4u);
}
/* IDXPRES3 (bit 23) of an INDEXLIST's word 0, and the WRAPCOUNT word it announces after word 2:
 * 21:0 all ones, no wrap inside a list's 22-bit count. A stream's first list has it and the later
 * ones do not; what the hardware does with the counter in a list that omits the word is not
 * measured. */
#define LIST_WRAPS (1u << 23)
#define LIST_WRAPCOUNT 0x003fffffu
/* A quad's state, and the stream HEADER that draws it with the vertex program at VERTEX_PDS over
 * the six indices at INDICES. */
static void quad(const struct poulsback_frame_bo *pds, uint32_t task, uint32_t record,
                 const uint32_t words[QUAD_RECORD_WORDS], uint32_t emit, uint64_t indices,
                 uint32_t header[SGX_FRAME_HEADER_WORDS])
{
    uint32_t program[SGX535_FRAME_TASK_BYTES / 4u];
    state_task(pds->gpu_va + record, QUAD_RECORD_WORDS, emit, program);
    poulsback_frame_put(pds, record, words, QUAD_RECORD_WORDS * 4u);
    poulsback_frame_put(pds, task, program, sizeof(program));
    sgx_frame_state_entry(&sgx535_frame_core, pds->gpu_va + task, QUAD_RECORD_WORDS, false, header);
    const uint32_t list[] = {
        SGX535_FRAME_TRIANGLES | LIST_WRAPS | 6u,         (uint32_t)indices, 0, LIST_WRAPCOUNT,
        (uint32_t)((pds->gpu_va + QUAD_VERTEX_PDS) >> 4), 0x02000103u};
    memcpy(header + SGX535_FRAME_ENTRY_WORDS, list, sizeof(list));
}
static bool frame_state(const struct poulsback_frame_bo bo[SGX535_FRAME_MEMORIES], uint32_t width,
                        uint32_t height, bool colours, struct sgx535_frame_state *s)
{
    const struct poulsback_frame_bo *pds = &bo[SGX535_FRAME_PDS];
    const struct poulsback_frame_bo *vertex = &bo[SGX535_FRAME_VERTEX_CODE];
    const struct poulsback_frame_bo *fragment = &bo[SGX535_FRAME_FRAGMENT_CODE];
    const uint32_t event_at = pass_end_at(colours), vertices_at = quads_at(colours);
    const uint64_t vertices = bo[SGX535_FRAME_VERTICES].gpu_va + vertices_at;
    const uint32_t w = uint_f32(width), h = uint_f32(height), one = 0x3f800000u;
    const uint32_t corners[4][4] = {
        {0, 0, one, one}, {w, 0, one, one}, {0, h, one, one}, {w, h, one, one}};
    static const uint16_t indices[6] = {0, 1, 2, 3, 2, 1};
    static const uint32_t halt = SGX535_PDS_HALT;
    const struct sgx535_pixel_event_program *event = &sgx535_pixel_event;
    uint32_t red[4], clear[2], program[SGX535_FRAME_VERTEX_PDS_WORDS];
    const uint32_t quad_copy = use_link(vertex, QUAD_COPY, 0),
                   quad_emit = use_link(vertex, QUAD_EMIT, 0),
                   clear_link = use_link(fragment, CLEAR_PROGRAM, 1);
    *s = (struct sgx535_frame_state){.colours = colours,
                                     .copy = use_link(vertex, DRAW_COPY, 0),
                                     .draw_emit = use_link(vertex, DRAW_EMIT, 0),
                                     .terminate = use_link(vertex, TERMINATE_EMIT, 0),
                                     .pass_end = use_link(fragment, event_at + PASS_END, 1),
                                     .tile_out = {use_link(fragment, event_at + TILE_OUT, 1),
                                                  use_link(fragment, TILE_OUT_RED, 1)},
                                     .halt = sgx535_frame_pds_word(pds->gpu_va + HALT, 0)};
    const uint32_t links[] = {s->copy,     s->draw_emit,   s->terminate,
                              s->pass_end, s->tile_out[0], s->tile_out[1],
                              quad_copy,   quad_emit,      clear_link};
    for (unsigned i = 0; i < sizeof(links) / sizeof(links[0]); i++)
        if (links[i] == SGX_FRAME_NO_LINK)
            return false;
    put_copy(vertex, DRAW_COPY, colours ? 8 : 4);
    put_copy(vertex, QUAD_COPY, 4);
    put_emit(vertex, QUAD_EMIT, QUAD_RECORD_WORDS);
    put_emit(vertex, DRAW_EMIT, DRAW_RECORD_WORDS);
    put_emit(vertex, TERMINATE_EMIT, TERMINATE_RECORD_WORDS);
    poulsback_frame_put(fragment, event_at, event->use_words, sizeof(event->use_words));
    memcpy(red, event->use_words + TILE_OUT / 4u, sizeof(red));
    red[3] |= 1u << 3; /* SRCSEL 8:6 of the sideband (sgx535_pixel_event.c) */
    poulsback_frame_put(fragment, TILE_OUT_RED, red, sizeof(red));
    poulsback_frame_put(&bo[SGX535_FRAME_VERTICES], vertices_at, corners, sizeof(corners));
    poulsback_frame_put(&bo[SGX535_FRAME_VERTICES], vertices_at + sizeof(corners), indices,
                        sizeof(indices));
    vertex_pds(4, vertices, quad_copy, program);
    poulsback_frame_put(pds, QUAD_VERTEX_PDS, program, sizeof(program));
    poulsback_frame_put(pds, HALT, &halt, sizeof(halt));
    /* Both quads' positions are the window's, so their MTE control asks for no viewport, and both
     * write no colour (ISPA 21): the clear's green goes nowhere, and the mask has no program. */
    quad(pds, MASK_TASK, MASK_RECORD,
         (const uint32_t[QUAD_RECORD_WORDS]){QUAD_GROUPS, 0x07f00100u, 0x02000000u,
                                             [8] = 0x04001000u, 0x00010000u},
         quad_emit, vertices + sizeof(corners), s->mask);
    sgx535_limm_compose(1, 0, UINT32_C(0xff00ff00), 1, clear);
    poulsback_frame_put(fragment, CLEAR_PROGRAM, clear, sizeof(clear));
    put_pixel_pds(pds, CLEAR_PIXEL_PDS, clear_link, 0);
    quad(pds, CLEAR_TASK, CLEAR_RECORD,
         (const uint32_t[QUAD_RECORD_WORDS]){
             QUAD_GROUPS, 0x01e00100u, 0x0e000000u, s->halt, 3u << 16,
             sgx535_frame_pds_word(pds->gpu_va + CLEAR_PIXEL_PDS, 12), 0, 0, 0x04001000u,
             0x00010000u},
         quad_emit, vertices + sizeof(corners), s->clear);
    terminate(s, width, height, 0, 0, pds, TERMINATE_TASK, TERMINATE_RECORD, s->end);
    return true;
}
static void open(const struct sgx535_frame_state *s, bool depth_clear, bool loaded,
                 const struct poulsback_frame_bo *pds, uint32_t pds_at,
                 uint32_t header[SGX_FRAME_HEADER_WORDS])
{
    (void)loaded;            /* neither header writes pixels */
    (void)pds, (void)pds_at; /* the state holds both */
    memcpy(header, depth_clear ? s->clear : s->mask, 4u * SGX535_FRAME_HEADER_WORDS);
}

/* ---- a kind of draw ---- */

/* The offset of the draw's task in its part. */
#define KIND_TASK 64u
/* The offset of the end instruction in its part. */
#define KIND_END 32u
/* The offset of the four colour words in their part, after the program that uploads them: SA0 is
 * reserved, so an unread word goes before them. */
#define KIND_UPLOAD 96u

static uint64_t place_va(const struct sgx535_frame_place *p)
{
    return p->bo->gpu_va + p->offset;
}
#if POULSBACK_SELFCHECK
bool sgx_frame_kind_placed(const struct sgx_frame_core *core,
                           const struct poulsback_frame_shape *shape, bool own_copy,
                           const struct sgx535_frame_place at[SGX535_FRAME_PARTS])
{
    const bool inputs = shape->shade != POULSBACK_FRAME_SOLID;
    uint32_t bytes[SGX535_FRAME_PARTS], alignment;
    for (unsigned i = 0; i < SGX535_FRAME_PARTS; i++) {
        enum sgx535_frame_memory memory;
        if (!sgx_frame_part(core, i, inputs, own_copy, &memory, &bytes[i], &alignment)) {
            bytes[i] = 0;
            continue;
        }
        if (!at[i].bo || !placed(at[i].bo, at[i].offset, bytes[i], alignment))
            return false;
        for (unsigned j = 0; j < i; j++)
            if (bytes[j] && place_va(&at[i]) < place_va(&at[j]) + bytes[j] &&
                place_va(&at[j]) < place_va(&at[i]) + bytes[i])
                return false;
    }
    return shape->cull <= POULSBACK_FRAME_CULL_CCW;
}
#endif
/* The colour of a shape with inputs passes as texture coordinate 0, four F32 components. */
static bool frame_kind(const struct sgx535_frame_state *s,
                       const struct poulsback_frame_shape *shape,
                       const struct sgx535_frame_place at[SGX535_FRAME_PARTS],
                       struct sgx535_frame_kind *kind)
{
    const bool inputs = shape->shade != POULSBACK_FRAME_SOLID;
    const struct sgx535_frame_place *copy = &at[SGX535_FRAME_COPY];
    const struct sgx535_frame_place *program = &at[SGX535_FRAME_PROGRAM];
    const struct sgx535_frame_place *pixel = &at[SGX535_FRAME_PIXEL_PDS];
    const struct sgx535_frame_place *task = &at[SGX535_FRAME_TASK];
    const struct sgx535_frame_place *record = &at[SGX535_FRAME_RECORD];
    uint32_t code[SGX535_WINDOW_PROGRAM_WORDS], words[SGX535_FRAME_TASK_BYTES / 4u];
    uint32_t secondary = s->halt, dms;

    if (POULSBACK_SELFCHECK &&
        !sgx_frame_kind_placed(&sgx535_frame_core, shape, inputs != s->colours, at))
        return false;
    const uint32_t link = use_link(program->bo, program->offset, 1);
    uint32_t copy_link = s->copy;
    if (copy->bo) {
        copy_link = use_link(copy->bo, copy->offset, 0);
        put_copy(copy->bo, copy->offset, inputs ? 8 : 4);
    }
    /* the colour: four iterated words, or a reserved secondary attribute and four */
    if (link == SGX_FRAME_NO_LINK || copy_link == SGX_FRAME_NO_LINK ||
        !sgx535_pixel_pds_dms(inputs ? 4 : 0, SGX535_WINDOW_PROGRAM_TEMPS, inputs ? 0 : 5, &dms))
        return false;
    const uint32_t count = sgx535_window_program_words(
        inputs ? SGX535_WINDOW_PROGRAM_COLOUR : SGX535_WINDOW_PROGRAM_SOLID, code);
    if (!count)
        return false;
    poulsback_frame_put(program->bo, program->offset, code, 4u * count);
    if (inputs) {
        /* DOUTI of texture coordinate 0, interpolated: a flat colour is the MTE's work */
        const uint32_t pds[15] = {1u << 19 | link, SGX535_WINDOW_PROGRAM_TEMPS << 27, [8] = 0x20u,
                                  0x0fd0000fu,     [12] = sgx535_pds_task(0, 0),      0x070418a2u,
                                  SGX535_PDS_HALT};
        poulsback_frame_put(pixel->bo, pixel->offset, pds, sizeof(pds));
    } else {
        /* the colour goes to the secondary attributes from SA1 on by a program of its own, which
         * starts a USE program that only ends */
        const struct sgx535_frame_place *end = &at[SGX535_FRAME_NO_PROGRAM];
        const struct sgx535_frame_place *constants = &at[SGX535_FRAME_CONSTANTS];
        static const uint32_t nop_end[2] = {SGX535_VERTEX_NOP_END_LOW, SGX535_VERTEX_NOP_END_HIGH};
        const uint32_t end_link = use_link(end->bo, end->offset + KIND_END, 1);
        uint32_t upload[KIND_UPLOAD / 4u + 5u] = {(uint32_t)place_va(constants) + KIND_UPLOAD,
                                                  0x80000004u,
                                                  end_link,
                                                  [16] = sgx535_pds_dma(0),
                                                  sgx535_pds_task(1, 2),
                                                  SGX535_PDS_HALT};
        if (end_link == SGX_FRAME_NO_LINK)
            return false;
        memcpy(upload + KIND_UPLOAD / 4u + 1u, shape->colour, sizeof(shape->colour));
        poulsback_frame_put(end->bo, end->offset + KIND_END, nop_end, sizeof(nop_end));
        put_pixel_pds(pixel->bo, pixel->offset, link, SGX535_WINDOW_PROGRAM_TEMPS);
        poulsback_frame_put(constants->bo, constants->offset, upload, sizeof(upload));
        vertex_pds(4, 0, copy_link, kind->vertex_pds);
        secondary = sgx535_frame_pds_word(place_va(constants), 16);
    }
    /* The groups in bit order; with inputs the last word is TEXFLOAT 0, else the transfer's
     * sixteenth, of no group. */
    uint32_t state[DRAW_RECORD_WORDS] = {
        DRAW_GROUPS | (inputs ? 1u << SGX535_MTE_TEXFLOAT : 0u),
        /* depth LESS and written, or ALWAYS and not (24:22, 20) */
        shape->no_depth ? 0x01d00000u : 0x00400000u, secondary, dms,
        sgx535_frame_pds_word(place_va(pixel), 12),
        [VIEWPORT_AT + 6u] =
            /* a position, or a position and a texture coordinate */
        inputs ? 0x08001000u : 0x04001000u,
        0x33d6bf95u, /* the W clamp, 1e-7 */
        /* Draw clipped edges (19), shade (18:17, flat: vertex 2), W clamp (15) and the cull mode:
         * 0 none, 1 clockwise, 2 counterclockwise. */
        0x00088000u | (shape->shade == POULSBACK_FRAME_FLAT ? 3u << 17 : 0u) | shape->cull,
        inputs ? 7u : 0u};
    sgx_frame_viewport(uint_f32(shape->width), uint_f32(shape->height), state + VIEWPORT_AT);
    state_task(place_va(record), DRAW_RECORD_WORDS, s->draw_emit, words);
    poulsback_frame_put(record->bo, record->offset, state, sizeof(state));
    poulsback_frame_put(task->bo, task->offset + KIND_TASK, words, sizeof(words));
    sgx_frame_state_entry(&sgx535_frame_core, place_va(task) + KIND_TASK, DRAW_RECORD_WORDS, false,
                          kind->entry);
    return true;
}

static void cpu_draw(const struct sgx535_frame_state *s, const struct sgx535_frame_kind *kind,
                     uint32_t count, uint64_t vertices, uint64_t indices, uint64_t pds,
                     uint32_t program[SGX535_FRAME_VERTEX_PDS_WORDS],
                     uint32_t list[SGX_FRAME_CPU_LIST_WORDS])
{
    (void)s; /* the vertex program reads no constants */
    /* A position is one 16-byte unit, 16 vertices to an output partition; with a colour beside it, as
     * GPU draws have, an output vertex is two units and a partition 8 vertices. */
    const struct sgx535_frame_vertex_task v = {
        .inputs = 8, .outputs = 4, .pds = pds, .data_words = 12};
    sgx_frame_vertex_pds(kind, vertices, program);
    index_list(SGX535_FRAME_TRIANGLES | count, 0, indices, &v, list);
}

/* The dwords of D's output vertex when they are not its group's: POSITION and W, then the texture
 * coordinates, a point's size and the clip planes. WORDS: its output selects and
 * texture-coordinate sizes; the control word is the group's. 0: refused. */
static uint32_t gpu_outputs(const struct poulsback_frame_shape *s,
                            const struct poulsback_frame_gpu_draw *d,
                            uint32_t words[SGX_FRAME_OUTPUT_WORDS])
{
    /* TEXSIZE per texture coordinate of 1-4 components (HW-TEX-003): U 0,
     * UV 1, UVS 3, UVST 7; the third component is a cube's or volume's
     * coordinate */
    static const uint8_t texsize[5] = {0, 0, 1, 3, 7};
    /* a BASE colour is the draw's colour, the first four outputs after POSITION: TC[0] when
     * the draw names its coordinates, else the group's TC0 */
    uint32_t base;
    if (!sgx_frame_base(d, 1, &base))
        return 0;
    const uint32_t first = base && d->tc_count ? 1u : 0u;
    uint32_t outputs = base ? 8u : 4u;
    (void)s;
    words[SGX_FRAME_SIZES] = words[SGX_FRAME_CONTROL] = 0;
    for (uint32_t t = first; t < d->tc_count; t++) {
        if (!d->tc[t] || d->tc[t] > 4u)
            return 0;
        outputs += d->tc[t];
        words[SGX_FRAME_SIZES] |= (uint32_t)texsize[d->tc[t]] << 3u * (t - first);
    }
    outputs += d->points + d->clip_planes;
    words[SGX_FRAME_SELECTION] = outputs << 24 | 1u << 12 | (base ? 1u << 11 : 0u) |
                                 (d->points ? 1u << 8 : 0u) | ((1u << d->clip_planes) - 1u);
    return outputs;
}
/* D's list, a SECONDARY STATE for each USE pipe first. */
static uint32_t gpu_draw(const struct poulsback_frame_gpu_draw *d,
                         const struct sgx535_frame_vertex_task *v,
                         const struct sgx_frame_constants *constants,
                         uint32_t words[SGX_FRAME_GPU_LIST_WORDS])
{
    /* the SECONDARY's data and SA sizes in 16-byte units */
    const uint32_t sizes =
        constants->data_words / 4u << 26 | 0x00010100u | (d->constant_count + 3u) / 4u;
    words[0] = words[2] = SGX_FRAME_STATE_ENTRY | (uint32_t)(constants->pds >> 4);
    words[1] = sizes | 1u << 13;
    words[3] = sizes | 2u << 13;
    index_list(SGX535_FRAME_TRIANGLES | sgx_frame_list_kind(d),
               (d->index32 ? 1u << 24 : 0u) |
                   /* flat: vertex 2, a line's last vertex is 1 */
                   (d->flat ? (d->lines ? 1u : 2u) << 25 : 0u),
               d->index_address, v, words + 2u * SGX535_FRAME_ENTRY_WORDS);
    return 2u * SGX535_FRAME_ENTRY_WORDS + SGX535_FRAME_LIST_WORDS;
}

/* ---- the pixel event and the target ---- */

/* The pixel event's PDS program for a target of FORMAT, whose surface words lie at SURFACE. */
static void event_program(const struct sgx535_frame_state *s, enum poulsback_frame_target format,
                          uint64_t surface, uint32_t words[SGX535_FRAME_EVENT_WORDS])
{
    const bool red = format == POULSBACK_FRAME_TARGET_R8 || format == POULSBACK_FRAME_TARGET_R8G8;
    memcpy(words, sgx535_pixel_event.pds_words, SGX535_FRAME_EVENT_WORDS * 4u);
    words[0] = s->pass_end;
    words[2] = (uint32_t)surface;
    words[4] |= s->tile_out[red];
}
/* The second emit's sources 0 and 1. LINESTRIDE (25:16) counts pairs of pixels, less one. A twiddled
 * level has its size in XSIZE and YSIZE and the frame only in the clip (XMAX, YMAX); one smaller
 * than a tile takes one tile. */
void sgx535_frame_target(const struct poulsback_frame_desc *d, uint32_t words[4])
{
    /* PACKMODE (HW-TEX-004): MONO16 is 7, MONO8 is 8 */
    static const uint8_t packmode[] = {0, 3, 4, 5, 8, 8, 7};
    const struct poulsback_frame_surface *t = &d->target;
    words[0] = (uint32_t)packmode[t->format] << 28 | (t->twiddled ? 2u << 26 : 0u) |
               (t->row - 1u) / 2u << 16 | 0x8000u;
    words[1] = (uint32_t)t->address;
    words[2] = t->twiddled && !t->tail ? (uint32_t)(__builtin_ctz(t->width) - 4) << 28 |
                                             (uint32_t)(__builtin_ctz(t->height) - 4) << 24
                                       : t->left; /* XMIN */
    words[3] = (d->height - 1u) << 12 | (d->width - 1u);
}

static bool tile_end(const struct sgx535_frame_state *s, const struct poulsback_frame_desc *d,
                     const struct poulsback_frame_bo *pds, uint32_t event_at,
                     const struct poulsback_frame_bo *code)
{
    const uint32_t surface_at = (event_at + 4u * SGX535_FRAME_EVENT_WORDS + 15u) & ~15u;
    uint32_t program[SGX535_FRAME_EVENT_WORDS], surface[4];
    _Static_assert(((4u * SGX535_FRAME_EVENT_WORDS + 15u) & ~15u) + sizeof(surface) ==
                       SGX_FRAME_EVENT_BYTES,
                   "the event's program and the target's words");
    (void)code; /* the store reads the target's words from PDS */
    event_program(s, d->target.format, pds->gpu_va + surface_at, program);
    sgx535_frame_target(d, surface);
    poulsback_frame_put(pds, event_at, program, sizeof(program));
    poulsback_frame_put(pds, surface_at, surface, sizeof(surface));
    return true;
}

/* ---- the background object ---- */

bool sgx_frame_background_placed(const struct poulsback_frame_bo *code, uint32_t code_at,
                                 uint32_t code_bytes, const struct poulsback_frame_bo *pds,
                                 uint32_t pds_at, uint32_t pds_bytes,
                                 const struct poulsback_frame_bo *object)
{
    /* The windows are apart, so no two of the buffers overlap. The object's begins behind the
     * parameter buffer. */
    return in_window(code, SGX_FRAME_CODE_VA, 0x50000000u) &&
           in_window(pds, SGX535_FRAME_PDS_EXEC_BASE, 0x30000000u) &&
           in_window(object, 0x32000000u, 0x40000000u) && code->handle != pds->handle &&
           code->handle != object->handle && pds->handle != object->handle &&
           placed(code, code_at, code_bytes, 32) && placed(pds, pds_at, pds_bytes, 32) &&
           placed(object, 0, 68, 16);
}

static void background_rows(uint64_t va, uint32_t width, uint32_t height,
                            struct sgx_texture_words *words)
{
    *words = (struct sgx_texture_words){
        {0x001e0000u, 0x6c000000u | (width - 1u) << 12 | (height - 1u), (uint32_t)va}};
}

/* A fullscreen object that the ISP draws before a tile's first: a constant colour, or the sample of
 * texture 0, issued by the primary PDS program without a USE iteration
 * (docs/internals/mesa/frames.md#raster-only-utility-frames). */
static bool background(const struct sgx535_frame_state *s,
                       const struct poulsback_frame_background *b, uint32_t width, uint32_t height,
                       const struct poulsback_frame_bo *code, uint32_t code_at,
                       const struct poulsback_frame_bo *pds, uint32_t pds_at,
                       const struct poulsback_frame_bo *object)
{
    static const uint32_t halt = SGX535_PDS_HALT;
    const uint32_t link = use_link(code, code_at, 1), secondary_at = pds_at + 64u;
    uint32_t use[2], uv[4];
    (void)s; /* the constants' program lies here */
    if (link == SGX_FRAME_NO_LINK ||
        !sgx_frame_background_placed(code, code_at, sizeof(use), pds, pds_at, 68, object) ||
        (b->sampled && (b->texture.word[2] & 3u || b->texture.word[3])))
        return false;
    memcpy(uv, b->uv, sizeof(uv));
    if (b->sampled) {
        /* the packed sample in pa0 to the pixel output, and end */
        use[0] = 0xa0000000u, use[1] = 0x28a50001u;
        /* DOUTT0-2 at data 2, 3 and 10; the task waits for the texture. The program is 16 words,
         * two more than one without a texture, and the secondary one follows it at 64 bytes. */
        const uint32_t primary[16] = {0x00100000u | link, 0x08000000u,        b->texture.word[0],
                                      b->texture.word[1], [8] = 0x20u,        0x0c00f800u,
                                      b->texture.word[2], [12] = 0x07000365u, 0x070418a2u,
                                      0x07042364u,        SGX535_PDS_HALT};
        poulsback_frame_put(pds, pds_at, primary, sizeof(primary));
    } else {
        sgx535_limm_compose(1, 0, b->colour, 1, use);
        put_pixel_pds(pds, pds_at, link, 0);
    }
    poulsback_frame_put(code, code_at, use, sizeof(use));
    poulsback_frame_put(pds, secondary_at, &halt, sizeof(halt));
    /* the state words, a U and V pair for the top-left, top-right and bottom-left corner, then the
     * corners' positions, (pixel + 1024) << 4 in halves, each with depth 1.0 */
    const uint32_t words[17] = {sgx535_frame_pds_word(pds->gpu_va + secondary_at, 0),
                                b->sampled ? 0x22030001u : 0x00030000u,
                                sgx535_frame_pds_word(pds->gpu_va + pds_at, 12),
                                uv[0],
                                uv[2],
                                uv[1],
                                uv[2],
                                uv[0],
                                uv[3],
                                2,
                                0,
                                0x40004000u,
                                0x3f800000u,
                                (width + 0x400u) << 20 | 0x4000u,
                                0x3f800000u,
                                0x40000000u | (height + 0x400u) << 4,
                                0x3f800000u};
    poulsback_frame_put(object, 0, words, sizeof(words));
    return true;
}

/* ---- registers ---- */

/* ISP_ZLSCTL. A scratch without a stencil plane takes no stencil load or store on its side, which
 * would read or write its depth plane as stencil. */
static uint32_t zls_control(const struct poulsback_frame_zs *zs)
{
    uint32_t v = (zs->pitch / 16u - 1u) << 8 |
                 sgx535_zls_formats(zs->load_scratch ? SGX535_ZLS_F32Z : SGX535_ZLS_I24ZI8S,
                                    zs->store_scratch ? SGX535_ZLS_F32Z : SGX535_ZLS_I24ZI8S);
    if (zs->load)
        v |= SGX535_ZLS_DEPTH_LOAD | SGX535_ZLS_FORCE_LOAD |
             (zs->load_scratch && !zs->scratch_stencil ? 0u : SGX535_ZLS_STENCIL_LOAD);
    if (zs->store) {
        v |= SGX535_ZLS_DEPTH_STORE |
             (zs->store_scratch && !zs->scratch_stencil ? 0u : SGX535_ZLS_STENCIL_STORE);
        if (!zs->store_untouched)
            v &= ~SGX535_ZLS_FORCE_STORE;
    }
    return zs->tiled ? v | SGX535_ZLS_TILED : v;
}

/* ENABLE of the stencil load base and store base: set when stencil is loaded or stored apart from
 * depth, as a chain's scratch holds it. */
#define STENCIL_BASE_ENABLE UINT32_C(0x80000000)

/* A plane's base: the attachment at offset 0, whose planes are one, or the scratch. SUBMIT refuses a
 * scratch outside the attachment's 256 MiB window, which 0xcb0 holds. */
static struct poulsback_submit_reg zls_base(const struct poulsback_frame_zs *zs, uint32_t offset,
                                            bool scratch, bool stencil)
{
    if (!scratch || (stencil && !zs->scratch_stencil))
        return (struct poulsback_submit_reg){offset, 0, zs->bo, 0};
    return (struct poulsback_submit_reg){offset, stencil ? STENCIL_BASE_ENABLE : 0u, zs->scratch_bo,
                                         stencil ? zs->scratch_stencil_at : 0u};
}

#define VALUE SGX_FRAME_VALUE
#define ADDRESS SGX_FRAME_ADDRESS
static bool registers(const struct poulsback_frame_desc *d, const struct sgx535_frame_places *at,
                      struct poulsback_frame_job *job)
{
    const struct poulsback_frame_zs *zs = &d->zs;
    const struct poulsback_submit_reg ta[] = {
        VALUE(0x204, 0),
        VALUE(0x218, 0x400000),
        VALUE(0x23c, 0xa2), /* the MTE clamps W: draws are clip-space */
        VALUE(0x240, 0x358637bd),
        VALUE(0x244, 0x358637bd),
        VALUE(0x250, 0x88),
        /* the stream's full byte address, unlike the pointers inside the stream */
        ADDRESS(0x238, at->pds, at->stream_at),
    };
    const struct poulsback_submit_reg raster[] = {
        VALUE(0x400, 0xffff80),
        VALUE(0x404, 0),
        VALUE(0x40c, 0),
        /* RENDBOX1/2 stay 0 with ISP_RENDER type 0
         * (docs/re/findings/runtime-render-state.md#render-state-and-memory). */
        VALUE(0x410, 0),
        /* IPFMISC: field 19:16, 15 here, is the pass-spawn control before a tile's first object, so
         * a first object that masks colour starts no pass of its own: every render starts from a
         * clear or a background object. PROCESSEMPTY (bit 8) shades the empty tiles with the
         * background, which only a raster-only job and the SPM's chain steps want. */
        VALUE(0x414, d->raster_only ? 0xf0100 : 0xf0000),
        VALUE(0x418, 1),
        VALUE(0x41c, 0x1e3ce508),
        VALUE(0x420, 0x1e3ce508),
        /* The units exponent (7:0): one polygon-offset unit is 2^(that + an exponent of the depth),
         * on flat planes the fragment's. -17 makes GL's r 2^-18 at depths from 0.5, 64 steps of Z24
         * (Z16's planes are Z24's too), and still 16 at depths from 1/8: two surfaces of the same
         * corners were measured to need up to 10. A larger unit moves decals through what lies
         * close before them. -23 (one float32 step) would leave sloped polygons with identical
         * vertices and units +-1 equal, which GL's r forbids. The factor adjustment (15:8) is 0: an
         * ISPB factor field F offsets depth by F x (|dz/dx| + |dz/dy|), and sgx535_isp_words.c
         * writes GL's factor cast toward zero. */
        VALUE(0x424, 0xef),
        VALUE(0x42c, 0),
        VALUE(0x480, d->raster_only ? 0u : zls_control(zs)),
        /* the depth bases' top address bits */
        ADDRESS(0xcb0, zs->bo, 0),
        zls_base(zs, 0x484, zs->load_scratch, false),
        zls_base(zs, 0x488, zs->store_scratch, false),
        zls_base(zs, 0x48c, zs->load_scratch, true),
        zls_base(zs, 0x490, zs->store_scratch, true),
        VALUE(0x494, 0xff),
        {0x4c4, SGX535_FRAME_BACKGROUND_TAG, at->object, 0},
        /* BGOBJ: the object's tag enabled, and it sets the draw mask */
        VALUE(0x4bc, 0x300),
        VALUE(0x4b8, 0x3f800000),
        VALUE(0x4c8, 0x88),
        VALUE(0x4dc, 0),
        /* The normal single-sample tuple (1/88/1). TSP bit 0's edge equation is not established. */
        VALUE(0x800, 1),
        ADDRESS(0xa5c, at->pds, at->event_at),
        /* The event program's data is 16 dwords; the register consumes groups of four. The kernel's
         * register table admits only 4 here and only 0x4fff in the task word below. */
        VALUE(0xa60, 4),
        VALUE(0xa64, 0x4fff),
    };
    SGX_FRAME_REGISTERS(job, ta, ta);
    SGX_FRAME_REGISTERS(job, raster, raster);
    if (d->raster_only)
        job->ta_count = 0;
    return true;
}

static void emit_programs(uint32_t *words)
{
    sgx535_mte_emit_program(SGX535_MTE_EMIT_COUNT, words);
}

const struct sgx_frame_core sgx535_frame_core = {
    .use = SGX_USE_SGX535,
    .state_entry = SGX535_MTE_STATE_W1 & ~7u,
    .output_groups =
        1u << SGX535_MTE_OUTSELECTS | 1u << SGX535_MTE_TEXSIZE | 1u << SGX535_MTE_TEXFLOAT,
    .emit_instructions = 2,
    .emit_programs = emit_programs,
    .end_instructions = 1,
    .end_program = {SGX535_VERTEX_NOP_END_LOW, SGX535_VERTEX_NOP_END_HIGH},
    .use_link = use_link,
    .vertex_task = sgx535_vertex_task,
    .outputs = gpu_outputs,
    .gpu_draw = gpu_draw,
    .iterate = sgx535_pixel_pds_douti,
    .pixel_pds = sgx535_pixel_pds_build,
    .pixel_word = sgx535_pixel_pds_dms,
    .header_words = SGX535_FRAME_HEADER_WORDS,
    .end_words = SGX535_FRAME_END_WORDS,
    .cpu_list_words = SGX535_FRAME_LIST_WORDS,
    .part = {[SGX535_FRAME_COPY] = {SGX535_FRAME_VERTEX_CODE, {32, 32}, 32},
             [SGX535_FRAME_PROGRAM] = {SGX535_FRAME_FRAGMENT_CODE, {16, 144}, 32},
             [SGX535_FRAME_NO_PROGRAM] = {SGX535_FRAME_FRAGMENT_CODE, {KIND_END + 8u, 0}, 32},
             [SGX535_FRAME_PIXEL_PDS] = {SGX535_FRAME_PDS, {56, 60}, 32},
             [SGX535_FRAME_TASK] = {SGX535_FRAME_PDS, {KIND_TASK + 60u, KIND_TASK + 60u}, 32},
             [SGX535_FRAME_RECORD] = {SGX535_FRAME_PDS, {108, 108}, 16},
             [SGX535_FRAME_CONSTANTS] = {SGX535_FRAME_PDS, {KIND_UPLOAD + 20u, 0}, 32}},
    .state = frame_state,
    .kind = frame_kind,
    .cpu_draw = cpu_draw,
    .open = open,
    .terminate = terminate,
    .tile_end = tile_end,
    .background = background,
    .registers = registers,
    .texture_layout = sgx535_texture_layout_init,
    .texture_rows = sgx535_texture_layout_pitched,
    .texture_words = sgx535_texture_words,
    .background_rows = background_rows,
};
