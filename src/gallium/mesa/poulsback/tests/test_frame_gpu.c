// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer's GPU-shaded draws, on fake buffers.
 *
 * A frame of a smooth GPU draw, a solid CPU draw, a flat GPU draw
 * and a GPU draw without inputs is ended; the fixture then follows what the
 * GPU reads from the TA register table: the TA stream's entries, each GPU
 * draw's SECONDARY STATEs to its PDS, constant block and nop.end, its
 * INDEXLIST to the index buffer and vertex PDS, the vertex PDS to each
 * element's address and the vertex program's words; the BO list names every
 * buffer read. A GPU draw's STATE equals the CPU draw's (one kind), the
 * flat draw's kind iterates its colour at vertex 2, and a draw that would
 * overflow the BO list is refused without changing the frame.
 *
 * usage: poulsback-frame-gpu */
#include "poulsback_frame_private.h"
#include "poulsback_fragment.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_selfcheck.h"
#include "sgx535_mte_state.h"
#include "sgx535_pds_use_link.h"
#include "sgx535_pixel_event.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_texture_words.h"
#include "sgx535_vertex.h"
#include "sgx535_zls.h"
#include "poulsback_image.h"
#include "poulsback_resource.h"
#define align mesa_u_math_align
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include <math.h>
#include "util/u_inlines.h"
#undef align
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "test_frame_fakes.h"

/* An ordinary frame's TA header: the depth clear alone, its INDEXLIST with IDXPRES3 and the
 * WRAPCOUNT word (8 words). */
static uint32_t header_words[TA_HEADER / 4u];

#define CODE_VA 0x40000000u

/* The fake buffers, the idle wait and the draws' shape and program: test_frame_fakes.h. */
static uint32_t word_at(uint64_t va)
{
    const uint8_t *p = fake_bytes(va, 4);
    uint32_t v;
    CHECK(p);
    memcpy(&v, p, 4);
    return v;
}

/* ---- following the words ---- */

static uint64_t code_va(uint32_t doutu0, uint32_t data_master)
{
    uint32_t bank = doutu0 & 15u, units = (doutu0 >> 4 & 15u) * 2048u + (doutu0 >> 8 & 0x7ffu);
    CHECK(bank >= 3u + data_master && !((bank - 3u - data_master) & 1u)); /* 3 + 2w, 4 + 2w */
    return CODE_VA + (uint64_t)(bank - 3u - data_master) / 2u * 0x80000u + units * 16u;
}
static uint64_t program_va(uint32_t doutu0)
{
    return code_va(doutu0, 0); /* a vertex bank */
}
/* The SECONDARY STATE pair at ENTRY: its PDS DMAs CONSTANTS into sa0.. and
 * runs nop.end. */
static void check_secondary(const uint32_t *entry, const uint32_t *constants, uint32_t count)
{
    uint64_t pds = (uint64_t)(entry[0] & 0x0fffffffu) << 4;
    uint32_t data = (entry[1] >> 26) * 4u, task, block;
    CHECK(!(pds & 31u)); /* every PDS program starts on a 32-byte line */
    CHECK(entry[0] >> 28 == 4u && entry[2] == entry[0]);
    CHECK((entry[1] & 0x0001ffffu) == (0x00012100u | (count + 3u) / 4u));
    CHECK((entry[3] & 0x0001ffffu) == (0x00014100u | (count + 3u) / 4u));
    CHECK((entry[1] >> 26) == (entry[3] >> 26) && data == 12);
    block = word_at(pds);
    CHECK(!memcmp(fake_bytes(block, count * 4u), constants, count * 4u));
    CHECK((word_at(pds + 4) & 0x7ff00u) == 0); /* into sa0 */
    task = word_at(pds + 8);
    CHECK(word_at(program_va(task)) == SGX535_VERTEX_NOP_END_LOW &&
          word_at(program_va(task) + 4) == SGX535_VERTEX_NOP_END_HIGH);
    CHECK(word_at(pds + data * 4u) == 0x07030223u && word_at(pds + data * 4u + 8) == 0xaf000000u);
}
static uint64_t ds0_address(uint64_t pds, uint32_t word)
{
    return pds + 4u * (word / 8u * 16u + word % 8u);
}
static struct sgx535_vertex_code many_temps(unsigned temps)
{
    struct sgx535_vertex_instruction ir[2u * SGX535_VERTEX_TEMPS + 3u] = {{0}};
    struct sgx535_vertex_code encoded;
    unsigned count = temps, last = 0;
    for (unsigned i = 0; i < temps; i++)
        ir[i] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV,
            .output = -1,
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(i % 32u)}}};
    for (unsigned i = 1; i < temps; i++) {
        ir[count] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {{SGX535_VERTEX_VALUE, 0, 0, (uint16_t)last},
                       {SGX535_VERTEX_CONSTANT, 0, 0, 2},
                       {SGX535_VERTEX_VALUE, 0, 0, (uint16_t)i}}};
        last = count++;
    }
    for (unsigned c = 0; c < 4; c++)
        ir[count++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV,
            .output = (int8_t)c,
            .source = {{SGX535_VERTEX_VALUE, 0, 0, (uint16_t)last}}};
    CHECK(sgx535_vertex_encode_within(SGX_USE_SGX535, ir, count, 4, SGX535_VERTEX_TEMPS,
                                      SGX535_VERTEX_USUAL_CODE, NULL,
                                      &encoded) == SGX535_VERTEX_OK &&
          encoded.temps == temps);
    return encoded;
}
/* The INDEXLIST at ENTRY: COUNT indices at INDEX, word 2 W2 (32-bit indices,
 * FLATSHADE) with the input bound for N elements (low-temp: 16 up to 7, 14 at 8;
 * 34 temporaries: 5; 64: 3), the vertex PDS
 * with ELEMENTS and PROGRAM, output DWORDS. */
static void check_indexlist(const uint32_t *entry, uint32_t count, uint64_t index, uint32_t w2,
                            const struct poulsback_frame_gpu_element *elements, uint32_t n,
                            const struct poulsback_frame_gpu_program *p, uint32_t dwords)
{
    /* EMGD's partition rule: 16-byte units, up to 16 vertices in 64 dwords */
    uint64_t pds = (uint64_t)(entry[3] & 0x0fffffffu) << 4;
    CHECK(!(pds & 31u));
    uint32_t data = (entry[4] & 63u) * 4u, size = (dwords + 3u) & ~3u,
             part = 64u / size > 16u ? 15u : 64u / size - 1u, task;
    uint32_t primary = 0;
    for (uint32_t e = 0; e < n; e++)
        primary += (elements[e].dwords + 3u) & ~3u;
    uint32_t instances = 458u / primary;
    if (instances > 16u)
        instances = 16u;
    if (p->temps && instances > 192u / p->temps)
        instances = 192u / p->temps;
    if (part >= instances)
        part = instances - 1u;
    CHECK(entry[0] == (0x81400000u | count) && entry[1] == index);
    CHECK(entry[2] == ((instances - 1u) << 28 | w2));
    CHECK(entry[3] >> 28 == part);
    CHECK((entry[2] >> 28) >= part);
    CHECK(instances * p->temps <= 192u);
    CHECK(entry[4] >> 25 == size / 4u && (entry[4] >> 23 & 3u) == (part < 3u ? part : 3u) &&
          (entry[4] >> 8 & 0x1ffu) == primary / 4u);
    primary = 0;
    for (uint32_t e = 0; e < n; e++) {
        CHECK(word_at(ds0_address(pds, 2u * e)) == (uint32_t)elements[e].address);
        CHECK(word_at(ds0_address(pds, 2u * e + 1u)) == (primary << 8 | (elements[e].dwords - 1u)));
        primary += (elements[e].dwords + 3u) & ~3u;
    }
    task = word_at(ds0_address(pds, 2u * n));
    CHECK(task & 0x00200000u);
    CHECK(word_at(ds0_address(pds, 2u * n + 1u)) == p->temps << 27);
    /* the count's bits from 5 on, in DS1 behind the strides (one, or none for a constant input) */
    CHECK(word_at(pds + 32u + (elements[0].stride ? 4u : 0u)) == p->temps >> 5);
    CHECK(!memcmp(fake_bytes(program_va(task), p->instruction_count * 8u), p->words,
                  p->instruction_count * 8u));
    if (elements[0].stride) {
        CHECK(word_at(pds + 32) == elements[0].stride); /* ds1[0] */
        CHECK(word_at(pds + data * 4u) == 0x67800072u);
    } else
        CHECK(word_at(pds + data * 4u) == 0x07030223u);
}

/* A backend program's STATE pair at ENTRY: its state task DMAs a record of
 * the pds group (docs/hardware/3d.md#ta-state-records) into the emit program, naming the pixel PDS
 * (DOUTU to the program's words, its iterations with the last marked) and
 * the SECONDARY program (CONSTANTS into sa0, then nop.end), with the DMS
 * word for them. */
static uint64_t state_task_va(const uint32_t *entry)
{
    return (uint64_t)(entry[0] & 0x0fffffffu) << 4;
}
/* The record a TA STATE entry delivers, read as the hardware does and not with
 * the builders' helpers: DOUTD1 is dwords - 1 (3:0), lines - 1 (7:4) and the
 * first attribute (18:8) (docs/re/findings/vertex-fetch-and-output.md); the header's
 * bits announce groups of this table's sizes. What DOUTD delivers must be
 * exactly what the header announces, within the 16 the program emits: 18 for a
 * 19-word record would be 2 lines of 3. Also the task's code, DMA wait and
 * emit program; its word count. */
static uint32_t state_record(const uint32_t *entry, uint32_t words[SGX535_MTE_STATE_WORDS])
{
    static const uint8_t group_words[16] = {1, 1, 1, 1, 1, 1, 3, 2, 6, 1, 1, 1, 1, 1, 1, 1};
    const uint64_t task = state_task_va(entry);
    CHECK(!(task & 31u));
    const uint32_t d1 = word_at(task + 4), dwords = (d1 & 15u) + 1u, lines = (d1 >> 4 & 15u) + 1u;
    const uint32_t header = word_at(word_at(task));
    uint32_t announced = 1, emit[4];
    CHECK(entry[0] >> 28 == 4u && entry[1] == 0x0c02a204u);
    CHECK(!(d1 >> 8)); /* pa0, nothing above the descriptor's fields */
    CHECK(header && !(header >> 16));
    for (unsigned g = 0; g < 16; g++)
        announced += header >> g & 1u ? group_words[g] : 0u;
    CHECK(dwords * lines == announced && announced <= 16u);
    memcpy(words, fake_bytes(word_at(task), announced * 4u), announced * 4u);
    CHECK(word_at(task + 8) & 0x00200000u);
    CHECK(sgx535_mte_emit_program(SGX535_MTE_EMIT_COUNT, emit) && emit[2] == 0xa0200800u &&
          emit[3] == 0xfb274000u &&
          !memcmp(fake_bytes(program_va(word_at(task + 8) & ~0x00200000u), 16), emit, 16));
    CHECK(word_at(task + 48) == 0x07030223u && word_at(task + 52) == 0x07040345u &&
          word_at(task + 56) == 0xaf000000u);
    return announced;
}
/* A draw's own ISP words without a program (the stencil object):
 * its state task's record holds GROUPS of ISP alone. */
static void check_isp_state(const uint32_t *entry, uint32_t groups, const uint32_t *isp)
{
    uint32_t count, words[SGX535_MTE_STATE_WORDS];
    struct sgx535_mte_state rec = {0};
    count = state_record(entry, words);
    CHECK(words[0] == groups && sgx535_mte_parse(words, count, &rec));
    for (unsigned g = SGX535_MTE_ISPA; g <= SGX535_MTE_BF_ISPC; g++)
        CHECK(!(groups >> g & 1u) ||
              rec.words[sgx535_mte_group_offset((enum sgx535_mte_group)g)] == isp[g]);
}
#define PIXEL_OUTPUTS                                                                              \
    (1u << SGX535_MTE_OUTSELECTS | 1u << SGX535_MTE_TEXSIZE | 1u << SGX535_MTE_TEXFLOAT)
/* The groups of REC, however many records delivered them, name F's state:
 * its ISP groups, the pds group, its viewport and its outputs. SELECTS: the
 * draw's output selects and texture-coordinate sizes, with TEXFLOAT 0; NULL:
 * the group's. */
static void check_pixel_groups(const struct sgx535_mte_state *state,
                               const struct poulsback_frame_fragment *f, const uint32_t *selects)
{
    const struct sgx535_mte_state rec = *state;
    uint64_t pixel, sec;
    uint32_t dms, last = f->iteration_count;
    const uint32_t *pds = rec.words + sgx535_mte_group_offset(SGX535_MTE_PDS);
    CHECK(!f->has_viewport ||
          !memcmp(rec.words + sgx535_mte_group_offset(SGX535_MTE_VIEWPORT), f->viewport, 24));
    CHECK(!selects || (rec.words[sgx535_mte_group_offset(SGX535_MTE_OUTSELECTS)] == selects[0] &&
                       rec.words[sgx535_mte_group_offset(SGX535_MTE_TEXSIZE)] == selects[1] &&
                       rec.words[sgx535_mte_group_offset(SGX535_MTE_TEXFLOAT)] == 0));
    for (unsigned g = SGX535_MTE_ISPA; g <= SGX535_MTE_BF_ISPC; g++)
        CHECK(!(f->isp_groups >> g & 1u) ||
              rec.words[sgx535_mte_group_offset((enum sgx535_mte_group)g)] == f->isp[g]);
    CHECK(sgx535_pixel_pds_dms(f->primary, f->temps, f->constant_count, &dms) && pds[1] == dms);
    pixel = SGX535_FRAME_PDS_EXEC_BASE + ((uint64_t)(pds[2] & 0xffffffu) << 4);
    CHECK(!(pixel & 31u));
    /* without a pixel program (no colour written): nop.end */
    if (!f->instruction_count)
        CHECK(word_at(code_va(word_at(pixel) & 0x7ffffu, 1)) == SGX535_VERTEX_NOP_END_LOW);
    else
        CHECK(!memcmp(fake_bytes(code_va(word_at(pixel) & 0x7ffffu, 1), f->instruction_count * 8u),
                      f->words, f->instruction_count * 8u));
    CHECK(word_at(pixel + 4) >> 27 == f->temps);
    CHECK((word_at(pixel + 4) >> 26 & 1u) == f->per_instance);
    CHECK((word_at(pixel + 4) >> 24 & 1u) == (f->phase2 != 0));
    if (f->texture_mask == 1u && f->iteration_count == 1u) {
        CHECK((f->iteration[0] >> 12 & 15u) == 15u);
        CHECK(word_at(pixel + 8) == (f->iteration[0] | 1u << 11));
        CHECK(word_at(pixel + 16) == f->texture[0].word[0] &&
              word_at(pixel + 20) == f->texture[0].word[1] &&
              word_at(pixel + 48) == f->texture[0].word[2]);
    } else {
        for (uint32_t k = 0; k < f->iteration_count; k++) /* DS0 dword 2k + 2 */
            CHECK(word_at(pixel + 4u * (2u * k + 2u)) ==
                  (f->iteration[k] | (k + 1u == last ? 1u << 25 : 0)));
    }
    if (!f->constant_count) {
        CHECK(pds[0] == 0);
        return;
    }
    sec = SGX535_FRAME_PDS_EXEC_BASE + ((uint64_t)(pds[0] & 0xffffffu) << 4);
    CHECK(!(sec & 31u));
    CHECK(!memcmp(fake_bytes(word_at(sec), f->constant_count * 4u), f->constants,
                  f->constant_count * 4u));
    CHECK(word_at(code_va(word_at(sec + 8), 1)) == SGX535_VERTEX_NOP_END_LOW);
}
/* One record: all of F's groups. */
static void check_pixel_outputs(const uint32_t *entry, const struct poulsback_frame_fragment *f,
                                const uint32_t *selects)
{
    uint32_t words[SGX535_MTE_STATE_WORDS], count = state_record(entry, words);
    struct sgx535_mte_state rec = {0};
    CHECK(words[0] ==
              (f->isp_groups | 1u << SGX535_MTE_PDS |
               (f->has_viewport ? 1u << SGX535_MTE_VIEWPORT : 0) | (selects ? PIXEL_OUTPUTS : 0)) &&
          sgx535_mte_parse(words, count, &rec));
    check_pixel_groups(&rec, f, selects);
}
/* Two records at ENTRY, in order: F's ISP groups, then the rest (0xc540: pds,
 * viewport, output selects, texture sizes, TEXFLOAT). */
static void check_pixel_split(const uint32_t *entry, const struct poulsback_frame_fragment *f,
                              const uint32_t *selects)
{
    uint32_t a[SGX535_MTE_STATE_WORDS], b[SGX535_MTE_STATE_WORDS];
    const uint32_t a_count = state_record(entry, a), b_count = state_record(entry + 2, b);
    struct sgx535_mte_state rec = {0};
    CHECK(a[0] == f->isp_groups && a_count == 1u + (uint32_t)__builtin_popcount(f->isp_groups));
    CHECK(b[0] == 0x0000c540u && b_count == 13u);
    CHECK(word_at(state_task_va(entry) + 4) == a_count - 1u &&
          word_at(state_task_va(entry + 2) + 4) == 0x0000000cu);
    CHECK(sgx535_mte_parse(a, a_count, &rec) && sgx535_mte_parse(b, b_count, &rec));
    check_pixel_groups(&rec, f, selects);
}
static void check_pixel(const uint32_t *entry, const struct poulsback_frame_fragment *f)
{
    check_pixel_outputs(entry, f, NULL);
}

static bool listed(const struct poulsback_frame_job *job, uint32_t handle)
{
    for (uint32_t i = 0; i < job->bo_count; i++)
        if (job->bos[i].handle == handle)
            return true;
    return false;
}
/* The PBE words of the frame in PDS whose target lies at VA: the word that
 * names it is the second. */
static const uint32_t *pbe_words(const struct poulsback_frame_bo *pds, uint64_t va)
{
    const struct fake *f = fake_handle(pds->handle);
    CHECK(f);
    for (uint64_t at = 4; at + 12 <= f->size; at += 4) {
        uint32_t word;
        memcpy(&word, f->bytes + at, 4);
        if (word == (uint32_t)va)
            return (const uint32_t *)(f->bytes + at - 4);
    }
    CHECK(!"the PBE words");
    return NULL;
}
#define EVENT_BYTES (4u * SGX535_FRAME_EVENT_WORDS)
/* Where the pixel event's PDS program of JOB lies in its PDS buffer. */
static uint32_t event_at(const struct poulsback_frame_job *job)
{
    for (uint32_t i = 0; i < job->raster_count; i++)
        if (job->raster[i].offset == 0xa5c)
            return job->raster[i].bo_offset;
    abort();
}
static const uint8_t *ta_stream(const struct poulsback_frame_job *job)
{
    for (uint32_t i = 0; i < job->ta_count; i++)
        if (job->ta[i].offset == 0x238) {
            const struct fake *f = fake_handle(job->bos[job->ta[i].bo - 1u].handle);
            CHECK(f);
            return f->bytes + job->ta[i].bo_offset;
        }
    CHECK(!"TA stream register");
    return NULL;
}
/* Whether a PDS-class BO of the writer holds WORD. */
static bool pds_holds(uint32_t value)
{
    for (uint32_t i = 0; i < fake_count; i++)
        if (fakes[i].live && fakes[i].bo_class == POULSBACK_BO_CLASS_PDS)
            for (uint64_t k = 0; k + 4 <= fakes[i].size; k += 4) {
                uint32_t v;
                memcpy(&v, fakes[i].bytes + k, 4);
                if (v == value)
                    return true;
            }
    return false;
}

/* The load draw's program: one direct read of unit 0 at TC0's s and t, its
 * DOUTT the unit's words, the BO in the list, TC0 of two components. */
static void load_program(void)
{
    struct poulsback_fragment *f = poulsback_fragment_create_load(SGX_USE_SGX535);
    struct poulsback_fragment_texture t = {
        .words = {{0x11u, 0x22u, 0x33u}}, .width = 8, .height = 4, .handle = 77};
    struct poulsback_fragment_state s = {.height = 4,
                                         .isp = {.front_ccw = 1, .colormask = 15},
                                         .key = {.colormask = 15},
                                         .texture = {&t}};
    static const uint32_t range[6] = {4, 4, 2, 0xc0000000u, 0x3f400000u, 0x3e800000u};
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    const struct poulsback_frame_fragment *x;
    const char *refusal = NULL;
    uint32_t reads = 0;
    CHECK(f && poulsback_fragment_samplers(f) == 1u && !poulsback_fragment_reads_color(f));
    CHECK(poulsback_fragment_tcs(f, tc) == 1u && tc[0].components == 2);
    x = poulsback_fragment_draw(f, &s, &refusal);
    CHECK(x && !refusal);
    for (uint32_t i = 0; x && i < x->iteration_count; i++)
        if (x->texture_mask >> i & 1u) {
            CHECK(x->texture[i].word[0] == 0x11u && x->texture[i].word[1] == 0x22u &&
                  x->texture[i].word[2] == 0x33u);
            reads++;
        }
    CHECK(reads == 1 && x->texture_bo_count == 1 && x->texture_bo[0] == 77 && !x->has_viewport);
    /* in the frame's use the load draw is whole (no viewport words) and uses no depth or stencil */
    CHECK(!sgx535_isp_uses_zs(x->isp, x->isp_groups));
    /* the same state again: the same words, the same generation; a texture
     * word changed: a new one */
    {
        const uint32_t generation = x->generation;
        x = poulsback_fragment_draw(f, &s, &refusal);
        CHECK(x && x->generation == generation);
        t.words.word[0] = 0x44u;
        x = poulsback_fragment_draw(f, &s, &refusal);
        CHECK(x && x->generation == generation + 1u);
        t.words.word[0] = 0x11u;
        x = poulsback_fragment_draw(f, &s, &refusal);
        CHECK(x && x->generation == generation + 2u);
    }
    /* a depth range: the draw's viewport words */
    s.viewport = range;
    x = poulsback_fragment_draw(f, &s, &refusal);
    CHECK(x && !refusal && x->has_viewport && !memcmp(x->viewport, range, sizeof(range)));
    s.viewport = NULL;
    s.texture[0] = NULL;
    CHECK(!poulsback_fragment_draw(f, &s, &refusal) && refusal);
    poulsback_fragment_destroy(f);
}

/* Follow the submitted BGOBJTAG through the slot's PARAMETER, PDS and USE
 * bytes. The same first draw and, with depth, the ZLS load stay intact. */
static void sampled_load_frame(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_bo *pds,
                               const struct poulsback_frame_bo *stream,
                               const struct poulsback_frame_gpu_draw *draw, uint32_t size,
                               uint32_t pitch, uint32_t sampler_word, bool no_depth)
{
    struct poulsback_frame_bo code_bo, object, cont_code, cont_object, target, depth;
    struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    struct poulsback_frame_job job;
    uint8_t ta[28 + 44 + 12]; /* mask, one draw, terminate */
    uint32_t old_zls = 0, old_background = 0;

    s.width = s.height = size;
    s.no_depth = no_depth;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &code_bo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &object));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &cont_code));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &cont_object));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, (uint64_t)size * pitch, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, poulsback_frame_depth_bytes(size, size),
                      &depth));

    for (unsigned sampled = 0; sampled < 2; sampled++) {
        uint32_t background = 0, zls = 0, target_listings = 0, tag_bo = 0;
        begin_slot(w, pds, stream);
        poulsback_frame_continuation(w, &cont_code, &cont_object);
        poulsback_frame_load(w, sampled ? &code_bo : NULL, sampled ? &object : NULL);
        CHECK(!prepared_draw_gpu(w, &s, draw) && poulsback_frame_draws(w) == 1);
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, pitch, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size,
                                             .nostore_split = true},
            &job));
        for (uint32_t i = 0; i < job.raster_count; i++) {
            const struct poulsback_submit_reg *r = &job.raster[i];
            if (r->offset == 0x480)
                zls = r->value;
            else if (r->offset == 0x4c4) {
                CHECK(r->bo && r->bo <= job.bo_count && r->value == 0x02000000u);
                background = job.bos[r->bo - 1u].handle;
                tag_bo = r->bo;
                if (sampled)
                    CHECK(!r->bo_offset);
            }
        }
        for (uint32_t i = 0; i < job.bo_count; i++)
            if (job.bos[i].handle == target.handle) {
                CHECK(job.bos[i].flags == POULSBACK_SUBMIT_BO_WRITE);
                target_listings++;
            }
        /* the store and the load (SLOADEN, ZLOADEN, FORCEZLOAD, LOADMASK) only with depth:
         * nothing reads a no-depth frame's depth (docs/internals/mesa/frames.md#unchanged-depth) */
        CHECK(target_listings == 1 && (zls & 0x004000d0u) == (no_depth ? 0u : 0x004000d0u) &&
              (zls & 0x00200026u) == (no_depth ? 0u : 0x00200026u));
        /* The continuation: a loading frame's own background; a clearing
         * frame's sampled object in the continuation buffers, both listed
         * last, its PDS leaf after the frame's background. */
        if (sampled) {
            CHECK(job.continuation == (tag_bo | 0x02000000u));
        } else {
            CHECK((job.continuation & 0xffu) == job.bo_count &&
                  (job.continuation & ~0xffu) == 0x02000000u);
            CHECK(job.bos[job.bo_count - 1u].handle == cont_object.handle &&
                  job.bos[job.bo_count - 2u].handle == cont_code.handle);
        }
        if (!sampled) {
            CHECK(background && background != object.handle && !listed(&job, code_bo.handle));
            old_background = background, old_zls = zls;
            memcpy(ta, ta_stream(&job), sizeof(ta));
        } else {
            const uint64_t primary =
                UINT64_C(0x20000000) + ((uint64_t)(word_at(object.gpu_va + 8u) & 0xffffffu) << 4);
            CHECK(background == object.handle && background != old_background &&
                  listed(&job, code_bo.handle) && listed(&job, pds->handle));
            CHECK(!memcmp(ta, ta_stream(&job), sizeof(ta)) && zls == old_zls);
            CHECK(primary >= pds->gpu_va + POULSBACK_FRAME_GPU_PDS &&
                  primary + 68u <= pds->gpu_va + pds->size);
            CHECK(word_at(primary + 12u) == sampler_word &&
                  word_at(primary + 40u) == target.gpu_va);
            CHECK(code_va(word_at(primary), 1) == code_bo.gpu_va &&
                  word_at(code_bo.gpu_va) == 0xa0000000u &&
                  word_at(code_bo.gpu_va + 4u) == 0x28a50001u);
        }
    }
    fake_free(NULL, &depth);
    fake_free(NULL, &target);
    fake_free(NULL, &object);
    fake_free(NULL, &code_bo);
}

static void mixed_height_frame(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_bo *pds,
                               const struct poulsback_frame_bo *stream,
                               const struct poulsback_frame_gpu_draw *draw, uint32_t colour_height,
                               uint32_t depth_height)
{
    struct poulsback_frame_bo target, depth;
    struct poulsback_frame_job job;
    struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    struct sgx535_engine121_scene scene;
    struct sgx535_texture_layout colour_layout;
    const struct sgx535_texture_sampler nearest = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
    const struct sgx535_texture_view view = {0};
    uint32_t width, height, zls = 0, depth_refs = 0;
    struct sgx_texture_words words;
    uint64_t depth_bytes;
    s.width = 256;
    s.height = 192;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 1024u * colour_height, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 1024u * depth_height, &depth));
    CHECK(sgx535_texture_layout_init(&colour_layout, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM,
                                     256, colour_height, 1, 0, true) == SGX535_TEXTURE_OK);
    CHECK(colour_layout.level_pitch[0] == 1024 && colour_layout.size == 1024u * colour_height &&
          colour_layout.size <= target.size);
    CHECK(sgx535_texture_words(&colour_layout, &nearest, &view, (uint32_t)target.gpu_va, &words) ==
          SGX535_TEXTURE_OK);
    CHECK(words.word[1] == (colour_height == 256 ? 0x6c0ff0ffu : 0x6c0ff0bfu));
    begin_slot(w, pds, stream);
    poulsback_frame_load(w, NULL, NULL);
    CHECK(!prepared_draw_gpu(w, &s, draw));
    CHECK(!poulsback_frame_extent(w, &width, &height, &depth_bytes));
    CHECK(width == 256 && height == 192 && depth_bytes == 0x30000);
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target.handle, 1024, target.gpu_va, colour_layout.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, 1024u * depth_height},
        &job));
    CHECK(job.width == width && job.height == height);
    CHECK(sgx535_engine121_scene_build(job.width, job.height, &scene) == SGX535_ENGINE121_OK);
    CHECK(scene.words[5] == 0x0000b00fu && scene.words[6] == 0x000bf0ffu);
    const uint32_t *pbe = pbe_words(pds, target.gpu_va);
    CHECK((pbe[0] >> 16 & 0x3ffu) == 127u && pbe[3] == scene.words[6]);
    for (uint32_t i = 0; i < job.raster_count; i++) {
        const struct poulsback_submit_reg *r = &job.raster[i];
        if (r->offset == 0x480)
            zls = r->value;
        if (r->offset == 0xcb0 || (r->offset >= 0x484 && r->offset <= 0x490)) {
            CHECK(r->bo && job.bos[r->bo - 1u].handle == depth.handle && !r->bo_offset);
            depth_refs++;
        }
    }
    CHECK(depth_refs == 5 && zls == 0x00650ff6u && listed(&job, target.handle));
    fake_free(NULL, &depth);
    fake_free(NULL, &target);
}

/* Both physical layouts reuse one 192x192 frame state, alternating with an
 * equal-size control to detect a cached pitch being changed in place. */
static void mixed_axes_frame(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                             const struct poulsback_frame_bo *stream,
                             const struct poulsback_frame_gpu_draw *draw)
{
    static const uint32_t pitch[] = {1024, 768, 768}, depth_pitch[] = {768, 1024, 0};
    static const uint32_t span[] = {0x30000, 0x30000, 0x24000};
    static const uint32_t zls[] = {0x00650bf6u, 0x00650ff6u, 0x00650bf6u};
    static const uint32_t source[] = {0x6c0ff0bfu, 0x6c0bf0ffu, 0x6c0bf0bfu};
    static const unsigned order[] = {0, 1, 2, 0};
    struct poulsback_frame_bo colour[3], depth[3];
    struct poulsback_frame_job job;
    struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    struct sgx535_engine121_scene scene;
    s.width = s.height = 192;
    CHECK(sgx535_engine121_scene_build(192, 192, &scene) == SGX535_ENGINE121_OK);
    CHECK(scene.words[5] == 0x0000b00bu && scene.words[6] == 0x000bf0bfu);
    for (unsigned i = 0; i < 3; i++) {
        const struct sgx535_texture_sampler nearest = {
            .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
        const struct sgx535_texture_view view = {0};
        struct sgx535_texture_layout layout;
        struct sgx_texture_words words;
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, span[i], &colour[i]));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, span[i], &depth[i]));
        CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM,
                                         pitch[i] / 4u, span[i] / pitch[i], 1, 0,
                                         true) == SGX535_TEXTURE_OK);
        CHECK(layout.level_pitch[0] == pitch[i] && layout.size == span[i]);
        CHECK(sgx535_texture_words(&layout, &nearest, &view, (uint32_t)colour[i].gpu_va, &words) ==
              SGX535_TEXTURE_OK);
        CHECK(words.word[1] == source[i]);
    }
    uint32_t built = 0;
    for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        unsigned k = order[i];
        const struct poulsback_frame_buffer target = {colour[k].handle, pitch[k], colour[k].gpu_va,
                                                      span[k]};
        const struct poulsback_frame_buffer zs = {depth[k].handle, depth_pitch[k], depth[k].gpu_va,
                                                  span[k]};
        begin_slot(w, pds, stream);
        poulsback_frame_load(w, NULL, NULL);
        CHECK(!prepared_draw_gpu(w, &s, draw));
        CHECK(!poulsback_frame_end(w, &target, &zs, &job));
        CHECK(job.width == 192 && job.height == 192);
        const uint32_t *pbe = pbe_words(pds, target.gpu_va);
        CHECK((pbe[0] >> 16 & 0x3ffu) == pitch[k] / 8u - 1u && pbe[3] == scene.words[6]);
        unsigned zls_regs = 0, depth_refs = 0;
        for (uint32_t j = 0; j < job.raster_count; j++) {
            const struct poulsback_submit_reg *r = &job.raster[j];
            if (r->offset == 0x480) {
                CHECK(r->value == zls[k]);
                zls_regs++;
            }
            if (r->offset == 0xcb0 || (r->offset >= 0x484 && r->offset <= 0x490)) {
                CHECK(r->bo && job.bos[r->bo - 1u].handle == zs.handle && !r->bo_offset);
                depth_refs++;
            }
        }
        CHECK(zls_regs == 1 && depth_refs == 5 && listed(&job, target.handle));
        if (!i)
            built = fake_count;
        CHECK(fake_count == built);
    }
    const struct poulsback_frame_buffer wide = {colour[0].handle, 1024, colour[0].gpu_va, 0x30000};
    const struct poulsback_frame_buffer short_zs = {depth[0].handle, 768, depth[0].gpu_va, 0x23fff};
    begin_slot(w, pds, stream);
    poulsback_frame_load(w, NULL, NULL);
    CHECK(!prepared_draw_gpu(w, &s, draw));
    CHECK(poulsback_frame_end(w, &wide, &short_zs, &job) == -EINVAL);
    /* A different logical clip uses the same physical rows for both a
     * stored clear and a loaded render. */
    s.width = 160;
    s.height = 144;
    const struct poulsback_frame_buffer padded_zs = {depth[0].handle, 768, depth[0].gpu_va,
                                                     span[0]};
    for (unsigned load = 0; load < 2; load++) {
        begin_slot(w, pds, stream);
        if (load)
            poulsback_frame_load(w, NULL, NULL);
        CHECK(!prepared_draw_gpu(w, &s, draw));
        CHECK(!poulsback_frame_end(w, &wide, &padded_zs, &job));
        const uint32_t *pbe = pbe_words(pds, wide.gpu_va);
        CHECK((pbe[0] >> 16 & 0x3ffu) == 127u && pbe[3] == 0x0008f09fu);
        for (unsigned i = 0; i < job.raster_count; i++)
            if (job.raster[i].offset == 0x480)
                CHECK(job.raster[i].value == (load ? 0x00650bf6u : 0x00450bd0u));
    }
    for (unsigned i = 0; i < 3; i++) {
        fake_free(NULL, &depth[i]);
        fake_free(NULL, &colour[i]);
    }
}

/* ---- a split chain's depth: scratch F32Z between jobs ---- */

/* A frame of SIZE squared and the attachments it is drawn into. The depth attachment's row
 * pitch is DEPTH_STRIDE / 4 pixels, or SIZE when it has none; PLANE is the bytes of one
 * F32 plane of that pitch and SIZE rows. */
struct chain_geometry {
    uint32_t size, target_stride, depth_stride, plane;
};
/* A job's role and what it must produce. Hardware fields of ISP_ZLSCTL (0x480): SLOADEN 1,
 * ZLOADEN 2, ZSTOREEN 4 (0x10), FORCEZLOAD 5 (0x20), FORCEZSTORE 6 (0x40), SSTOREEN 7
 * (0x80), ZLSEXTENT 15:8, ZLOADFORMAT 17:16, ZSTOREFORMAT 19:18 (0 F32Z, 1 I24ZI8S),
 * LOADMASK 21 (0x200000), STOREMASK 22 (0x400000). At a pitch of 256 pixels (extent 15,
 * 0xf00), with the attachment's format I24ZI8S on the sides that are not the scratch:
 *   store = STOREMASK + FORCEZSTORE + ZSTOREEN + SSTOREEN = 0x4000d0
 *   load  = LOADMASK + FORCEZLOAD + ZLOADEN + SLOADEN     = 0x200026
 * A scratch without a stencil plane has no SSTOREEN or SLOADEN on its side. */
struct chain_role {
    bool previous, load_scratch, store_scratch; /* the frame loads; the scratch is read; written */
    uint32_t word_s8, word_x8; /* ZLSCTL with a stencil plane in the scratch, and without */
    /* The BO of 0xcb0, 0x484, 0x488, 0x48c, 0x490, Attachment or Scratch: the depth bases are
     * the scratch's on the side that uses it, the stencil bases only with a stencil plane
     * in it (their value is ENABLE, bit 31), and the attachment's, at offset 0, without one. */
    const char *bases_s8, *bases_x8;
};
static const struct chain_role chain_roles[] = {
    /* store S as F32Z; the load format stays the attachment's (0x10000):
     * 0x4000d0 + 0xf00 + 0x10000 = 0x410fd0; without stencil 0x400050 + 0xf00 + 0x10000 */
    {false, false, true, 0x00410fd0u, 0x00410f50u, "AASAS", "AASAA"},
    /* the same, loading the attachment's previous content in its own format (+ load):
     * 0x410fd0 + 0x200026 = 0x610ff6; without stencil store, SLOADEN stays: 0x610f76 */
    {true, false, true, 0x00610ff6u, 0x00610f76u, "AASAS", "AASAA"},
    /* load and store S, both F32Z: 0x4000d0 + 0x200026 + 0xf00 = 0x600ff6; without
     * stencil, SSTOREEN and SLOADEN gone: 0x400050 + 0x200024 + 0xf00 = 0x600f74 */
    {true, true, true, 0x00600ff6u, 0x00600f74u, "ASSSS", "ASSAA"},
    /* load S as F32Z, store the attachment as I24ZI8S (0x40000): 0x600ff6 + 0x40000 =
     * 0x640ff6; without stencil in S, SLOADEN gone, SSTOREEN stays: 0x640ff4 */
    {true, true, false, 0x00640ff6u, 0x00640ff4u, "ASASA", "ASAAA"},
};
/* The same sizes without a chain: the frame's store (and, loading, the load), both
 * formats the attachment's (0x50000): 0x4000d0 + 0xf00 + 0x50000 = 0x450fd0; + 0x200026. */
static const uint32_t ordinary_word[2] = {0x00450fd0u, 0x00650ff6u};

static bool same_job(const struct poulsback_frame_job *a, const struct poulsback_frame_job *b)
{
    return a->width == b->width && a->height == b->height && a->bo_count == b->bo_count &&
           a->ta_count == b->ta_count && a->raster_count == b->raster_count &&
           a->continuation == b->continuation &&
           !memcmp(a->bos, b->bos, a->bo_count * sizeof(a->bos[0])) &&
           !memcmp(a->ta, b->ta, a->ta_count * sizeof(a->ta[0])) &&
           !memcmp(a->raster, b->raster, a->raster_count * sizeof(a->raster[0]));
}
/* One frame ended as a job: loading (the previous content) or not, in CHAIN or not. */
static int chain_end(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                     const struct poulsback_frame_bo *stream, const struct poulsback_frame_shape *s,
                     const struct poulsback_frame_gpu_draw *draw, bool previous,
                     const struct poulsback_frame_depth_chain *chain,
                     const struct poulsback_frame_buffer *target,
                     const struct poulsback_frame_buffer *depth, struct poulsback_frame_job *job)
{
    struct poulsback_frame_buffer zs = *depth;
    zs.chain = chain;
    begin_slot(w, pds, stream);
    if (previous)
        poulsback_frame_load(w, NULL, NULL);
    CHECK(!prepared_draw_gpu(w, s, draw));
    return poulsback_frame_end(w, target, &zs, job);
}
/* The job's ZLS words and bases are ROLE's; everything else is REF's, the same frame
 * without a chain. */
static void check_chain_job(const struct poulsback_frame_job *job,
                            const struct poulsback_frame_job *ref, const struct chain_role *role,
                            const char *owner, uint32_t word, uint32_t attachment, uint32_t scratch,
                            uint32_t stencil_at)
{
    static const uint32_t base[5] = {0xcb0, 0x484, 0x488, 0x48c, 0x490};
    uint32_t zls = 0, bases = 0, a = 0, s = 0;
    CHECK(job->width == ref->width && job->height == ref->height &&
          job->bo_count == ref->bo_count + 1u && job->ta_count == ref->ta_count &&
          job->raster_count == ref->raster_count && job->continuation == ref->continuation);
    CHECK(!memcmp(job->ta, ref->ta, ref->ta_count * sizeof(ref->ta[0])));
    for (uint32_t i = 0; i < job->raster_count; i++) {
        const struct poulsback_submit_reg *r = &job->raster[i];
        bool is_base = false;
        for (unsigned k = 0; k < 5; k++)
            if (r->offset == base[k]) {
                const bool in_scratch = owner[k] == 'S';
                CHECK(r->bo && job->bos[r->bo - 1u].handle == (in_scratch ? scratch : attachment));
                CHECK(r->bo_offset == (in_scratch && k >= 3 ? stencil_at : 0));
                /* a stencil base on the scratch's stencil plane carries ENABLE, bit 31 */
                CHECK(ref->raster[i].value == 0 && r->offset == ref->raster[i].offset);
                CHECK(r->value == (in_scratch && k >= 3 ? 0x80000000u : 0u));
                bases++;
                is_base = true;
            }
        if (r->offset == 0x480) {
            CHECK(r->value == word && r->bo == ref->raster[i].bo && !r->bo_offset);
            zls++;
        } else if (!is_base) {
            CHECK(!memcmp(r, &ref->raster[i], sizeof(*r)));
        }
    }
    CHECK(zls == 1 && bases == 5);
    /* The scratch is listed once, written only when the job stores it; the attachment
     * and the target as written, once. */
    for (uint32_t i = 0; i < job->bo_count; i++) {
        const struct poulsback_submit_bo *bo = &job->bos[i];
        if (bo->handle == scratch) {
            CHECK(bo->flags == (role->store_scratch ? POULSBACK_SUBMIT_BO_WRITE : 0));
            s++;
        } else if (bo->handle == attachment) {
            CHECK(bo->flags == POULSBACK_SUBMIT_BO_WRITE);
            a++;
        }
    }
    /* the ordinary list (it ends with the depth and the target), then the scratch */
    CHECK(s == 1 && a == 1 && job->bos[ref->bo_count].handle == scratch);
    CHECK(!memcmp(job->bos, ref->bos, ref->bo_count * sizeof(job->bos[0])));
}
static void depth_chain_frames(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_bo *pds,
                               const struct poulsback_frame_bo *stream,
                               const struct poulsback_frame_gpu_draw *draw)
{
    static const struct chain_geometry geometry[] = {
        {256, 1024, 0, 0x40000u},   /* pitch 256 (256 x 256 x 4), extent 15 */
        {192, 768, 1024, 0x30000u}, /* a wider pitch than the frame: 256 x 192 x 4 */
        {192, 768, 0, 0x24000u},    /* pitch 192 (192 x 192 x 4), extent 11 */
    };
    /* poulsback_reg_zls_bytes' rows (test_poulsback_regtable.c): the room a ZLS base needs */
    CHECK(poulsback_frame_scratch_bytes(640, 480, false) == 1228800u);
    CHECK(poulsback_frame_scratch_bytes(640, 480, true) == 2457600u);
    CHECK(poulsback_frame_scratch_bytes(2048, 480, false) == 3932160u);
    CHECK(poulsback_frame_scratch_bytes(300, 300, false) == 409600u);
    CHECK(poulsback_frame_scratch_bytes(256, 256, true) ==
          2u * poulsback_frame_depth_bytes(256, 256));
    for (unsigned gi = 0; gi < sizeof(geometry) / sizeof(geometry[0]); gi++) {
        const struct chain_geometry *g = &geometry[gi];
        const uint32_t pitch = g->depth_stride ? g->depth_stride / 4u : g->size;
        const uint32_t extent = pitch / 16u - 1u;
        struct poulsback_frame_bo colour, depth;
        struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
        struct poulsback_frame_job ref[2], job, other;
        s.width = s.height = g->size;
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, g->target_stride * g->size, &colour));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH,
                          poulsback_frame_scratch_bytes(pitch, g->size, false), &depth));
        const struct poulsback_frame_buffer target = {colour.handle, g->target_stride,
                                                      colour.gpu_va, colour.size};
        const struct poulsback_frame_buffer zs = {depth.handle, g->depth_stride, depth.gpu_va,
                                                  depth.size};
        /* the ordinary jobs: unloaded and loading; the extent follows the pitch */
        for (unsigned load = 0; load < 2; load++) {
            struct poulsback_frame_buffer tiled = zs;
            struct poulsback_frame_job tiled_job;
            CHECK(!chain_end(w, pds, stream, &s, draw, load, NULL, &target, &zs, &ref[load]));
            for (uint32_t i = 0; i < ref[load].raster_count; i++)
                if (ref[load].raster[i].offset == 0x480)
                    CHECK(ref[load].raster[i].value ==
                          ((ordinary_word[load] & ~0xff00u) | extent << 8));
            /* tiled: the same job but LOADTILED and STORETILED */
            tiled.tiled = true;
            CHECK(!chain_end(w, pds, stream, &s, draw, load, NULL, &target, &tiled, &tiled_job));
            CHECK(tiled_job.raster_count == ref[load].raster_count);
            for (uint32_t i = 0; i < tiled_job.raster_count; i++)
                CHECK(tiled_job.raster[i].value ==
                      (ref[load].raster[i].value |
                       (tiled_job.raster[i].offset == 0x480 ? 0x9u : 0u)));
        }
        for (unsigned stencil = 0; stencil < 2; stencil++) {
            /* Z24S8 has the stencil plane after the depth plane (at PLANE), Z24X8 none */
            const uint32_t plane = g->plane;
            CHECK(poulsback_frame_scratch_bytes(pitch, g->size, false) == plane);
            const uint64_t bytes = poulsback_frame_scratch_bytes(pitch, g->size, stencil);
            struct poulsback_frame_bo scratch;
            CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, bytes, &scratch));
            CHECK(bytes == (stencil ? 2u : 1u) * (uint64_t)pitch * g->size * 4u);
            for (unsigned r = 0; r < sizeof(chain_roles) / sizeof(chain_roles[0]); r++) {
                const struct chain_role *role = &chain_roles[r];
                const struct poulsback_frame_depth_chain chain = {
                    scratch.handle,     bytes, pitch, g->size, stencil, role->load_scratch,
                    role->store_scratch};
                const uint32_t word =
                    ((stencil ? role->word_s8 : role->word_x8) & ~0xff00u) | extent << 8;
                CHECK(!chain_end(w, pds, stream, &s, draw, role->previous, &chain, &target, &zs,
                                 &job));
                check_chain_job(&job, &ref[role->previous], role,
                                stencil ? role->bases_s8 : role->bases_x8, word, depth.handle,
                                scratch.handle, plane);
                /* a tiled depth (sgx535_zls_tiles.h): the same job with LOADTILED and
                 * STORETILED, the scratch's side too, its bases unchanged */
                {
                    struct poulsback_frame_buffer tiled = zs;
                    tiled.tiled = true;
                    CHECK(!chain_end(w, pds, stream, &s, draw, role->previous, &chain, &target,
                                     &tiled, &job));
                    check_chain_job(&job, &ref[role->previous], role,
                                    stencil ? role->bases_s8 : role->bases_x8, word | 0x9u,
                                    depth.handle, scratch.handle, plane);
                }
            }
            /* Neither flag: an ordinary job, word for word */
            for (unsigned load = 0; load < 2; load++) {
                const struct poulsback_frame_depth_chain idle = {
                    scratch.handle, bytes, pitch, g->size, stencil, false, false};
                CHECK(!chain_end(w, pds, stream, &s, draw, load, &idle, &target, &zs, &other));
                CHECK(same_job(&other, &ref[load]));
            }
            /* Checked in host and debug builds: a chain the frame cannot hold is refused,
             * each by one fault of an otherwise accepted chain, and the writer is usable
             * after. The accepted chain loads and stores the scratch in a loading frame. */
            if (POULSBACK_SELFCHECK) {
                const struct poulsback_frame_depth_chain good = {
                    scratch.handle, bytes, pitch, g->size, stencil, true, true};
                struct poulsback_frame_depth_chain bad = good;
                struct poulsback_frame_shape plain = s;
                CHECK(!chain_end(w, pds, stream, &s, draw, true, &good, &target, &zs, &other));
                /* a scratch that is loaded in a frame that does not load its colour (this
                 * keeps a job's load bits those of its frame: load_scratch adds none) */
                CHECK(chain_end(w, pds, stream, &s, draw, false, &good, &target, &zs, &other) ==
                      -EINVAL);
                /* a frame without depth */
                plain.no_depth = true;
                CHECK(chain_end(w, pds, stream, &plain, draw, true, &good, &target, &zs, &other) ==
                      -EINVAL);
                /* a scratch a byte short, and one with room for the depth plane that claims a
                 * stencil plane */
                bad.scratch_size = bytes - 1u;
                CHECK(chain_end(w, pds, stream, &s, draw, true, &bad, &target, &zs, &other) ==
                      -EINVAL);
                bad = good, bad.stencil = true, bad.scratch_size = plane;
                CHECK(chain_end(w, pds, stream, &s, draw, true, &bad, &target, &zs, &other) ==
                      -EINVAL);
                /* planes of fewer rows than the frame */
                bad = good, bad.rows = g->size - 1u;
                CHECK(chain_end(w, pds, stream, &s, draw, true, &bad, &target, &zs, &other) ==
                      -EINVAL);
                /* a scratch that is the depth buffer, the target, or a BO a draw lists (listed
                 * twice, which SUBMIT refuses) */
                bad = good, bad.scratch_handle = depth.handle;
                CHECK(chain_end(w, pds, stream, &s, draw, true, &bad, &target, &zs, &other) ==
                      -EINVAL);
                bad = good, bad.scratch_handle = colour.handle;
                CHECK(chain_end(w, pds, stream, &s, draw, true, &bad, &target, &zs, &other) ==
                      -EINVAL);
                bad = good, bad.scratch_handle = draw->element[0].handle;
                CHECK(chain_end(w, pds, stream, &s, draw, true, &bad, &target, &zs, &other) ==
                      -EINVAL);
                CHECK(!chain_end(w, pds, stream, &s, draw, true, NULL, &target, &zs, &other));
                CHECK(same_job(&other, &ref[1]));
            }
            fake_free(NULL, &scratch);
        }
        fake_free(NULL, &depth);
        fake_free(NULL, &colour);
    }
}

/* ---- region frames: a part that drew only the window's corner (docs/internals/mesa/frames.md#region-frames) ---- */

/* SHAPE resized: WIDTH x HEIGHT with that window's default viewport. */
static struct poulsback_frame_shape sized(uint32_t interpolation, uint32_t width, uint32_t height)
{
    struct poulsback_frame_shape r = shape(interpolation);
    r.width = width;
    r.height = height;
    return r;
}
/* One loading frame of the GPU draw and a CPU object (clip-space quad VERTICES, W from W) into
 * TARGET and DEPTH (CHAIN when given); the object's vertices as the writer left them in OUT. */
static int region_end(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                      const struct poulsback_frame_bo *stream,
                      const struct poulsback_frame_shape *s,
                      const struct poulsback_frame_gpu_draw *draw, const float vertices[6][4],
                      const struct poulsback_frame_buffer *target,
                      const struct poulsback_frame_buffer *depth,
                      const struct poulsback_frame_depth_chain *chain,
                      struct poulsback_frame_job *job, float out[6][4])
{
    struct poulsback_frame_buffer zs = *depth;
    uint32_t words[6][4];
    zs.chain = chain;
    memcpy(words, vertices, sizeof(words));
    begin_slot(w, pds, stream);
    poulsback_frame_load(w, NULL, NULL);
    CHECK(!prepared_draw_gpu(w, s, draw));
    CHECK(!prepared_draw(w, s, &(struct poulsback_frame_vertices){.count = 6, .clip = words[0]}));
    const uint32_t at = w->draws[1].offset;
    const int e = poulsback_frame_end(w, target, &zs, job);
    memcpy(out, stream->map + at, 6 * 16);
    return e;
}
static uint32_t raster_value(const struct poulsback_frame_job *job, uint32_t offset)
{
    for (uint32_t i = 0; i < job->raster_count; i++)
        if (job->raster[i].offset == offset)
            return job->raster[i].value;
    CHECK(!"the raster register");
    return 0;
}
static bool raster_has(const struct poulsback_frame_job *job, uint32_t offset)
{
    for (uint32_t i = 0; i < job->raster_count; i++)
        if (job->raster[i].offset == offset)
            return true;
    return false;
}
/* Quake's warp part: 512 x 512 drawn at the origin of a 1280 x 800 window. The region frame is a
 * real 512 x 512 frame state (the same job, word for word, as a frame built at that size) at the
 * window's pitch; the context's clip-space objects keep their pixels; a chain's job and a frame
 * the region does not admit end whole. */
static void region_frames(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                          const struct poulsback_frame_bo *stream,
                          const struct poulsback_frame_gpu_draw *draw)
{
    const struct poulsback_frame_shape window = sized(POULSBACK_FRAME_SOLID, 1280, 800),
                                       corner = sized(POULSBACK_FRAME_SOLID, 512, 512);
    /* rect_object's quad of pixels [0, 512) x [0, 512): in the window's NDC, and the region's */
    const float x1 = 2.0f * 512.0f / 1280.0f - 1.0f, bottom = 1.0f - 2.0f * 512.0f / 800.0f;
    const float in_window[6][4] = {{-1, bottom, .5f, 1}, {x1, bottom, .5f, 1}, {x1, 1, .5f, 1},
                                   {-1, bottom, .5f, 1}, {x1, 1, .5f, 1},      {-1, 1, .5f, 1}};
    const float in_region[6][4] = {{-1, -1, .5f, 1}, {1, -1, .5f, 1}, {1, 1, .5f, 1},
                                   {-1, -1, .5f, 1}, {1, 1, .5f, 1},  {-1, 1, .5f, 1}};
    float out[6][4], again[6][4];
    struct poulsback_frame_bo colour, depth, scratch;
    struct poulsback_frame_job job, native, whole;
    struct sgx535_engine121_scene scene;
    const uint64_t window_depth = poulsback_frame_depth_bytes(1280, 800);
    CHECK(window_depth == 1280u * 800u * 4u);
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 5120u * 800u, &colour));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, window_depth, &depth));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 2u * window_depth, &scratch));
    const struct poulsback_frame_buffer target = {colour.handle, 5120, colour.gpu_va, colour.size},
                                        region = {colour.handle,       5120,
                                                  colour.gpu_va,       colour.size,
                                                  .region_width = 512, .region_height = 512},
                                        zs = {depth.handle, 0, depth.gpu_va, depth.size},
                                        pitched = {depth.handle, 5120, depth.gpu_va, depth.size};
    CHECK(sgx535_engine121_scene_build(512, 512, &scene) == SGX535_ENGINE121_OK);

    /* The region job: 512 x 512, its PBE at the window's pitch (5120 / 8 - 1 pixel pairs) over
     * the region's tiles, its ZLS rows the window's (1280 / 16 - 1 = 79). */
    CHECK(!region_end(w, pds, stream, &window, draw, in_window, &region, &zs, NULL, &job, out));
    CHECK(job.width == 512 && job.height == 512);
    const uint32_t *pbe = pbe_words(pds, colour.gpu_va);
    CHECK((pbe[0] >> 16 & 0x3ffu) == 639u && pbe[3] == scene.words[6]);
    CHECK((raster_value(&job, 0x480) >> 8 & 0xffu) == 79u);
    /* The object's pixels: x 0..512 and y 0..512 are the region's -1..1. */
    for (unsigned v = 0; v < 6; v++)
        for (unsigned k = 0; k < 4; k++)
            CHECK(fabsf(out[v][k] - in_region[v][k]) <= 1e-6f);
    /* The same frame built at 512 x 512 with the window's pitch: the same job and TA stream. */
    const uint32_t ta_bytes = TA_HEADER + TA_GPU_ENTRY + TA_ENTRY + TA_TRAILER;
    uint8_t region_ta[TA_HEADER + TA_GPU_ENTRY + TA_ENTRY + TA_TRAILER];
    memcpy(region_ta, ta_stream(&job), ta_bytes);
    CHECK(!region_end(w, pds, stream, &corner, draw, in_region, &target, &pitched, NULL, &native,
                      again));
    CHECK(same_job(&job, &native) && !memcmp(region_ta, ta_stream(&native), ta_bytes));

    /* A window without depth (docs/internals/mesa/frames.md#region-frames): the region needs only the colour's
     * pitch. Its job is 512 x 512 with the PBE at the window's pitch, its ZLS word loading
     * nothing (as the depthless whole frame's), and it is the same job and TA stream as
     * a depthless frame built at 512 x 512 into the window's pitch (asked as a region of its own
     * size, which ends whole: only a region's depthless frame takes a wider pitch). */
    {
        struct poulsback_frame_shape flat = window, flat_corner = corner;
        flat.no_depth = flat_corner.no_depth = true;
        const struct poulsback_frame_buffer none = {scratch.handle, 0, scratch.gpu_va, scratch.size,
                                                    .no_depth_load = true};
        struct poulsback_frame_job flat_whole, flat_native;
        CHECK(!region_end(w, pds, stream, &flat, draw, in_window, &target, &none, NULL, &flat_whole,
                          out));
        CHECK(flat_whole.width == 1280 && flat_whole.height == 800);
        CHECK(!region_end(w, pds, stream, &flat, draw, in_window, &region, &none, NULL, &job, out));
        CHECK(job.width == 512 && job.height == 512);
        pbe = pbe_words(pds, colour.gpu_va);
        CHECK((pbe[0] >> 16 & 0x3ffu) == 639u);
        for (unsigned v = 0; v < 6; v++)
            for (unsigned k = 0; k < 4; k++)
                CHECK(fabsf(out[v][k] - in_region[v][k]) <= 1e-6f);
        for (uint32_t i = 0; i < job.raster_count; i++)
            if (job.raster[i].offset == 0x480)
                CHECK(!(job.raster[i].value & SGX535_ZLS_LOAD) &&
                      !(raster_value(&flat_whole, 0x480) & SGX535_ZLS_LOAD));
        const uint32_t flat_ta = TA_HEADER + TA_GPU_ENTRY + TA_ENTRY + TA_TRAILER;
        memcpy(region_ta, ta_stream(&job), flat_ta);
        CHECK(!region_end(w, pds, stream, &flat_corner, draw, in_region, &region, &none, NULL,
                          &flat_native, again));
        CHECK(same_job(&job, &flat_native) && !memcmp(region_ta, ta_stream(&flat_native), flat_ta));
        /* a band as wide as the window (damage reaching the right edge): the window's pitch is
         * the band's own, and it is a region of 1280 x 64 */
        struct poulsback_frame_buffer band = region;
        band.region_width = 1280, band.region_height = 64;
        CHECK(!region_end(w, pds, stream, &flat, draw, in_window, &band, &none, NULL, &job, out));
        CHECK(job.width == 1280 && job.height == 64);
        pbe = pbe_words(pds, colour.gpu_va);
        CHECK((pbe[0] >> 16 & 0x3ffu) == 639u);
        /* a sampled draw alone: raster-only at the whole extent, the TA path as a region */
        {
            struct poulsback_frame_gpu_draw sd = *draw;
            const struct poulsback_frame_sample sample = {{{0x1400u, 0x0c000000u, colour.gpu_va}},
                                                          {0.0f, 1.0f, 0.0f, 1.0f}};
            struct poulsback_frame_job one;
            sd.sample = &sample;
            begin_slot(w, pds, stream);
            CHECK(!prepared_draw_gpu(w, &flat, &sd));
            CHECK(!poulsback_frame_end(w, &target, &none, &one));
            CHECK(one.raster_only);
            begin_slot(w, pds, stream);
            CHECK(!prepared_draw_gpu(w, &flat, &sd));
            CHECK(!poulsback_frame_end(w, &region, &none, &one));
            CHECK(!one.raster_only && one.ta_count && one.width == 512);
        }
    }

    /* A chain's job is never a region, nor is a twiddled or non-BGRA8 target's: the caller
     * asks none. A self-check build refuses such a frame by name (one that stores the chain's
     * scratch, one that loads it, and each target form); the same frame without the region
     * ends. */
    for (unsigned load = 0; POULSBACK_SELFCHECK && load < 2; load++) {
        const struct poulsback_frame_depth_chain chain = {scratch.handle, scratch.size, 1280, 800,
                                                          true,           load,         !load};
        CHECK(
            !region_end(w, pds, stream, &window, draw, in_window, &target, &zs, &chain, &job, out));
        CHECK(job.width == 1280 && job.height == 800);
        CHECK(region_end(w, pds, stream, &window, draw, in_window, &region, &zs, &chain, &job,
                         out) == -EINVAL);
    }
    if (POULSBACK_SELFCHECK) {
        struct poulsback_frame_buffer form = region;
        form.twiddled = true;
        CHECK(region_end(w, pds, stream, &window, draw, in_window, &form, &zs, NULL, &job, out) ==
              -EINVAL);
        form = region;
        form.format = POULSBACK_FRAME_TARGET_R5G6B5;
        CHECK(region_end(w, pds, stream, &window, draw, in_window, &form, &zs, NULL, &job, out) ==
              -EINVAL);
    }

    /* Refused before publication, each leaves the frame whole: the same job as the frame
     * without a region, and the object's vertices as drawn. */
    CHECK(!region_end(w, pds, stream, &window, draw, in_window, &target, &zs, NULL, &whole, out));
    CHECK(whole.width == 1280 && whole.height == 800);
    float tilted[6][4];
    memcpy(tilted, in_window, sizeof(tilted));
    tilted[2][3] = 2.0f; /* a clip-space object with a W other than 1 */
    CHECK(!region_end(w, pds, stream, &window, draw, tilted, &region, &zs, NULL, &job, out));
    CHECK(same_job(&job, &whole) && !memcmp(out, tilted, sizeof(out)));
    /* a depth attachment that already has its own pitch (a mixed framebuffer) */
    CHECK(
        !region_end(w, pds, stream, &window, draw, in_window, &region, &pitched, NULL, &job, out));
    CHECK(job.width == 1280 && job.height == 800 && !memcmp(out, in_window, sizeof(out)));
    /* a region larger than the frame, and one equal to it */
    struct poulsback_frame_buffer over = region;
    over.region_height = 816;
    CHECK(!region_end(w, pds, stream, &window, draw, in_window, &over, &zs, NULL, &job, out));
    CHECK(same_job(&job, &whole));
    over.region_width = 1280, over.region_height = 800;
    CHECK(!region_end(w, pds, stream, &window, draw, in_window, &over, &zs, NULL, &job, out));
    CHECK(same_job(&job, &whole));
    fake_free(NULL, &scratch);
    fake_free(NULL, &depth);
    fake_free(NULL, &colour);
}
/* The TERMINATE record JOB's TA trailer runs: the last-task STATE before the stream's
 * TERMINATE (0xc0000000) names its PDS program, whose first word is the record's address. */
static void terminate_record(const struct poulsback_frame_job *job, uint32_t out[2])
{
    const uint8_t *ta = ta_stream(job);
    uint32_t word = 0, at = 0;
    while (word != 0xc0000000u && at < 4096u) {
        memcpy(&word, ta + at, 4);
        at += 4;
    }
    CHECK(word == 0xc0000000u && at >= 12u);
    memcpy(&word, ta + at - 12u, 4);
    const uint64_t record = word_at((uint64_t)(word & 0x0fffffffu) << 4);
    out[0] = word_at(record), out[1] = word_at(record + 4u);
}
static uint32_t job_zls(const struct poulsback_frame_job *job)
{
    for (uint32_t i = 0; i < job->raster_count; i++)
        if (job->raster[i].offset == 0x480)
            return job->raster[i].value;
    CHECK(0);
    return 0;
}
/* A region away from the target's origin (docs/internals/mesa/frames.md#region-frames): a frame at the
 * target's origin to the region's far corner. A depthless one's trailer runs a copy of the
 * terminate program in the slot whose record starts the render clip at the region's first tile
 * (column 31:24, row 15:8; right and bottom stay the frame's tile counts), but no later than the
 * last tile before each axis's macrotile split, so that the box reaches all four macrotiles and
 * the raster frees every macrotile's parameter pages; its ZLSCTL has no store bit, FORCEZSTORE
 * among them (a rev 121 core erratum: a force bit needs PROCESSEMPTY; nothing loads a depthless
 * frame's depth, docs/internals/mesa/frames.md#unchanged-depth). A frame with depth keeps the state's terminate
 * and ZLSCTL. The colour and the sampled object's texture stay at the target's base, the PBE's
 * line stride is the window's, and every viewport and object keeps its window pixels; a pixel
 * program that reads the position (a POSITION or ZABS issue) renders the region too. A region
 * whose top-left pixel is not a whole tile ends whole, under the state's own terminate. */
static void region_offset_frames(struct poulsback_frame_writer *w,
                                 const struct poulsback_frame_bo *pds,
                                 const struct poulsback_frame_bo *stream,
                                 const struct poulsback_frame_gpu_draw *draw)
{
    struct poulsback_frame_shape window = sized(POULSBACK_FRAME_SOLID, 640, 480);
    /* LEFT, TOP: a depthless frame's first tile. The frame to the far corner splits its tiles
     * into macrotiles at (((tiles + 1) / 2 + 3) & ~3): 304 x 160 at 12 x 8, 640 x 480 at
     * 20 x 16, 496 x 384 at 16 x 12. */
    static const struct {
        uint32_t x, y, width, height, left, top;
        bool whole; /* the top-left pixel is not a whole tile */
    } cases[] = {{48, 32, 256, 128, 3, 2, false},     {5, 3, 64, 32, 0, 0, true},
                 {384, 352, 256, 128, 19, 15, false}, {0, 400, 640, 80, 0, 15, false},
                 {16, 0, 624, 480, 1, 0, false},      {400, 320, 96, 64, 15, 11, false}};
    struct poulsback_frame_bo code_bo, object, cont_code, cont_object, colour, depth;
    struct poulsback_frame_job job;
    uint32_t record[2];
    /* the 1280 x 800 split into four macrotiles: 40 x 28 tiles */
    CHECK(sgx535_engine121_macrotile_tiles(80) == 40 && sgx535_engine121_macrotile_tiles(50) == 28);
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &code_bo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &object));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &cont_code));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &cont_object));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 2560u * 480u, &colour));
    CHECK(
        !fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, poulsback_frame_depth_bytes(640, 480), &depth));
    const struct poulsback_frame_buffer zs = {depth.handle, 0, depth.gpu_va, depth.size,
                                              .nostore_split = true};
    for (unsigned mode = 0; mode < 4; mode++)
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            /* sampled or cleared; depthless or with depth */
            const bool sampled = mode & 1u, with_depth = mode >> 1;
            const uint32_t x1 = cases[i].x + cases[i].width, y1 = cases[i].y + cases[i].height;
            const struct poulsback_frame_buffer target = {colour.handle,
                                                          2560,
                                                          colour.gpu_va,
                                                          2560u * 480u,
                                                          .region_width = cases[i].width,
                                                          .region_height = cases[i].height,
                                                          .region_x = cases[i].x,
                                                          .region_y = cases[i].y};
            window.no_depth = !with_depth;
            begin_slot(w, pds, stream);
            poulsback_frame_continuation(w, &cont_code, &cont_object);
            poulsback_frame_load(w, sampled ? &code_bo : NULL, sampled ? &object : NULL);
            CHECK(!prepared_draw_gpu(w, &window, draw));
            CHECK(!poulsback_frame_end(w, &target, &zs, &job));
            terminate_record(&job, record);
            if (cases[i].whole) {
                CHECK(job.width == 640 && job.height == 480 && pbe_words(pds, colour.gpu_va));
                CHECK(record[0] == 0x2000u && record[1] == (40u << 16 | 30u));
                CHECK((job_zls(&job) & 0x004000d0u) == (with_depth ? 0x004000d0u : 0u));
                continue;
            }
            CHECK(job.width == x1 && job.height == y1);
            const uint32_t start = with_depth ? 0 : cases[i].left << 24 | cases[i].top << 8;
            CHECK(record[0] == 0x2000u &&
                  record[1] == (start | (x1 + 15u) / 16u << 16 | (y1 + 15u) / 16u));
            CHECK((job_zls(&job) & 0x004000d0u) == (with_depth ? 0x004000d0u : 0u));
            const uint64_t at = sampled ? object.gpu_va : cont_object.gpu_va;
            const uint64_t primary =
                UINT64_C(0x20000000) + ((uint64_t)(word_at(at + 8u) & 0xffffffu) << 4);
            CHECK(word_at(primary + 40u) == colour.gpu_va);
            const uint32_t *pbe = pbe_words(pds, colour.gpu_va);
            CHECK((pbe[0] >> 16 & 0x3ffu) == 319u);
        }

    /* The draws' own viewports: a 640 x 480 window viewport, its centre (320, 240) */
    static const uint32_t fs_words[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    static const uint32_t range[6] = {0x43a00000u, 0x43a00000u, 0x43700000u,
                                      0xc3700000u, 0x3f000000u, 0x3f000000u};
    struct poulsback_frame_fragment plain = {
        (UINT64_C(1) << 63) | 0xf801u, fs_words, 2, 2, 0, 0, 0};
    plain.has_viewport = true;
    memcpy(plain.viewport, range, sizeof(range));
    /* gl_FragCoord: a USE issue of POSITION (13), four F32 components; the visibility
     * epilogue's ZABS (14), three */
    struct poulsback_frame_fragment position = plain, zabs = plain;
    position.id++, position.primary = 4, position.iteration_count = 1;
    position.iteration[0] = 0x0dc0d00fu;
    zabs.id += 2, zabs.primary = 4, zabs.iteration_count = 1;
    zabs.iteration[0] = 0x0d80e00fu;
    const struct sgx535_rect cover = {48, 32, 300, 150};
    struct poulsback_frame_gpu_draw d = *draw;
    d.fragment = &plain, d.cover = &cover;
    const struct poulsback_frame_buffer region = {colour.handle,       2560,
                                                  colour.gpu_va,       colour.size,
                                                  .region_width = 256, .region_height = 128,
                                                  .region_x = 48,      .region_y = 32},
                                        at_origin = {colour.handle,       2560,
                                                     colour.gpu_va,       colour.size,
                                                     .region_width = 304, .region_height = 160};
    /* a clip-space object over window pixels [48, 304) x [32, 160), in the 304 x 160 frame's
     * clip space: X from 2 * 48 / 304 - 1 to 1, Y from -1 to 1 - 2 * 32 / 160 */
    const float x0 = 2.0f * 48.0f / 640.0f - 1.0f, x1 = 2.0f * 304.0f / 640.0f - 1.0f;
    const float top = 1.0f - 2.0f * 32.0f / 480.0f, bottom = 1.0f - 2.0f * 160.0f / 480.0f;
    const float quad[6][4] = {{x0, bottom, .5f, 1}, {x1, bottom, .5f, 1}, {x1, top, .5f, 1},
                              {x0, bottom, .5f, 1}, {x1, top, .5f, 1},    {x0, top, .5f, 1}};
    const float l = 2.0f * 48.0f / 304.0f - 1.0f, t = 1.0f - 2.0f * 32.0f / 160.0f;
    const float in_frame[6][4] = {{l, -1, .5f, 1}, {1, -1, .5f, 1}, {1, t, .5f, 1},
                                  {l, -1, .5f, 1}, {1, t, .5f, 1},  {l, t, .5f, 1}};
    window.no_depth = true;
    for (unsigned k = 0; k < 4; k++) {
        uint32_t words[6][4], mte[SGX535_MTE_STATE_WORDS];
        struct sgx535_mte_state rec = {0};
        float out[6][4];
        memcpy(words, quad, sizeof(words));
        begin_slot(w, pds, stream);
        poulsback_frame_load(w, &code_bo, &object);
        *poulsback_frame_use(w) = (struct poulsback_frame_use){0};
        d.fragment = k == 2 ? &position : k == 3 ? &zabs : &plain;
        /* two draws of one pixel state share its record */
        CHECK(!prepared_draw_gpu(w, &window, &d) && !prepared_draw_gpu(w, &window, &d));
        CHECK(!prepared_draw(w, &window,
                             &(struct poulsback_frame_vertices){.count = 6, .clip = words[0]}));
        const uint32_t vertex_at = w->draws[2].offset;
        CHECK(!poulsback_frame_end(w, k == 1 ? &at_origin : &region, &zs, &job));
        memcpy(out, stream->map + vertex_at, sizeof(out));
        CHECK(sgx535_mte_parse(mte, state_record(w->draws[0].state.word, mte), &rec));
        CHECK(w->draws[1].state.word[0] == w->draws[0].state.word[0]);
        const uint32_t *v = rec.words + sgx535_mte_group_offset(SGX535_MTE_VIEWPORT);
        /* the same frame either way, the words as drawn; only the first tile differs */
        CHECK(job.width == 304 && job.height == 160 && !memcmp(v, range, sizeof(range)));
        for (unsigned p = 0; p < 6; p++)
            for (unsigned c = 0; c < 4; c++)
                CHECK(fabsf(out[p][c] - in_frame[p][c]) <= 1e-5f);
        CHECK(pbe_words(pds, colour.gpu_va));
        terminate_record(&job, record);
        CHECK(record[1] == ((k == 1 ? 0u : 3u << 24 | 2u << 8) | 19u << 16 | 10u));
    }
    fake_free(NULL, &depth);
    fake_free(NULL, &colour);
    fake_free(NULL, &cont_object);
    fake_free(NULL, &cont_code);
    fake_free(NULL, &object);
    fake_free(NULL, &code_bo);
}
/* A region paired with the sampled object (docs/internals/mesa/frames.md#region-frames): the object samples the window's texture, W the window's logical width (its pitch the
 * target's), over the region's geometry at the right-hand U = w / W, for the sampled load and for a
 * clearing frame's continuation alike. Without a region U is exactly 1.0f. */
static void region_sampled_frames(struct poulsback_frame_writer *w,
                                  const struct poulsback_frame_bo *pds,
                                  const struct poulsback_frame_bo *stream,
                                  const struct poulsback_frame_gpu_draw *draw)
{
    const struct poulsback_frame_shape window = sized(POULSBACK_FRAME_SOLID, 640, 480);
    static const struct {
        uint32_t width, height, sampler, u, x, y;
    } cases[] = {
        /* no region: the reference */
        {0, 0, 0x6c27f1dfu, 0x3f800000u, 0x68004000u, 0x40005e00u},
        /* two regions and a 624 x 256 band */
        {432, 432, 0x6c27f1afu, 0x3f2ccccdu, 0x5b004000u, 0x40005b00u},
        {256, 256, 0x6c27f0ffu, 0x3ecccccdu, 0x50004000u, 0x40005000u},
        {624, 256, 0x6c27f0ffu, 0x3f79999au, 0x67004000u, 0x40005000u},
    };
    struct poulsback_frame_bo code_bo, object, cont_code, cont_object, colour, depth;
    struct poulsback_frame_job job;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &code_bo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &object));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &cont_code));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &cont_object));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 2560u * 480u, &colour));
    CHECK(
        !fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, poulsback_frame_depth_bytes(640, 480), &depth));
    const struct poulsback_frame_buffer zs = {depth.handle, 0, depth.gpu_va, depth.size};
    for (unsigned sampled = 0; sampled < 2; sampled++)
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            const struct poulsback_frame_buffer target = {colour.handle,
                                                          2560,
                                                          colour.gpu_va,
                                                          colour.size,
                                                          .region_width = cases[i].width,
                                                          .region_height = cases[i].height};
            begin_slot(w, pds, stream);
            poulsback_frame_continuation(w, &cont_code, &cont_object);
            poulsback_frame_load(w, sampled ? &code_bo : NULL, sampled ? &object : NULL);
            CHECK(!prepared_draw_gpu(w, &window, draw));
            CHECK(!poulsback_frame_end(w, &target, &zs, &job));
            CHECK(job.width == (i ? cases[i].width : 640u) &&
                  job.height == (i ? cases[i].height : 480u));
            /* the continuation, bound at the job's extent: listed last */
            if (!sampled)
                CHECK((job.continuation & 0xffu) == job.bo_count &&
                      job.bos[job.bo_count - 1u].handle == cont_object.handle);
            const uint64_t at = sampled ? object.gpu_va : cont_object.gpu_va;
            const uint64_t primary =
                UINT64_C(0x20000000) + ((uint64_t)(word_at(at + 8u) & 0xffffffu) << 4);
            CHECK(word_at(primary + 12u) == cases[i].sampler &&
                  word_at(primary + 40u) == colour.gpu_va);
            CHECK(word_at(at + 0x14u) == cases[i].u && word_at(at + 0x34u) == cases[i].x &&
                  word_at(at + 0x3cu) == cases[i].y);
        }
    /* W is the frame's logical width, never stride / 4: 300 x 300 at 1280 B samples 300 texels at
     * U 1.0 (stride / 4 would give 320 texels, U 0.9375) */
    const struct poulsback_frame_shape small = sized(POULSBACK_FRAME_SOLID, 300, 300);
    const struct poulsback_frame_buffer narrow = {colour.handle, 1280, colour.gpu_va, colour.size};
    begin_slot(w, pds, stream);
    poulsback_frame_continuation(w, &cont_code, &cont_object);
    poulsback_frame_load(w, &code_bo, &object);
    CHECK(!prepared_draw_gpu(w, &small, draw));
    CHECK(!poulsback_frame_end(w, &narrow, &zs, &job));
    const uint64_t primary =
        UINT64_C(0x20000000) + ((uint64_t)(word_at(object.gpu_va + 8u) & 0xffffffu) << 4);
    CHECK(job.width == 300 && word_at(primary + 12u) == 0x6c12b12bu &&
          word_at(object.gpu_va + 0x14u) == 0x3f800000u);
    /* A frame without depth is a box of wider rows. The load, or the continuation, samples the
     * box's columns of the whole rows, so its texture ends at the target's last row at the latest;
     * the pixel back end starts at the box and steps by the rows. One pixel less in the buffer, or
     * a box past the rows' end: no background for a load, no continuation. */
    static const struct {
        uint32_t row, rows, x, y, width, height;
    } boxes[] = {
        {640, 480, 0, 0, 320, 480},
        {640, 480, 128, 64, 320, 256},
        {640, 480, 320, 224, 320, 256},
        {1376, 768, 1344, 736, 22, 32}, /* the last columns of 1366 */
        {1376, 768, 1344, 736, 1, 32},
        {2048, 256, 2016, 224, 32, 32},
        {2048, 256, 32, 0, 1984, 256},
    };
    struct poulsback_frame_bo wide;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 1376u * 4u * 768u, &wide));
    for (unsigned i = 0; i < sizeof(boxes) / sizeof(boxes[0]); i++)
        for (unsigned k = 0; k < 6; k++) {
            const bool load = k & 1u, fits = k < 2;
            const uint32_t pitch = boxes[i].row * 4u, first = boxes[i].y * pitch + boxes[i].x * 4u,
                           groups = (boxes[i].x + boxes[i].width + 31u) / 32u * 32u - boxes[i].x;
            const struct poulsback_frame_buffer part = {
                wide.handle, pitch, wide.gpu_va + first,
                k == 2 || k == 3 ? (boxes[i].height - 1u) * pitch + (groups - 1u) * 4u
                                 : boxes[i].rows * pitch - first,
                .column = k > 3 ? boxes[i].row - boxes[i].width + 1u : boxes[i].x};
            const uint64_t at = load ? object.gpu_va : cont_object.gpu_va;
            struct poulsback_frame_shape box =
                sized(POULSBACK_FRAME_SOLID, boxes[i].width, boxes[i].height);
            box.no_depth = true;
            /* the frame itself needs its pixels alone */
            const bool whole = groups != boxes[i].width || fits || k > 3;
            begin_slot(w, pds, stream);
            poulsback_frame_continuation(w, &cont_code, &cont_object);
            poulsback_frame_load(w, load ? &code_bo : NULL, load ? &object : NULL);
            CHECK(!prepared_draw_gpu(w, &box, draw));
            const int e = poulsback_frame_end(w, &part, &zs, &job);
            CHECK(e == (!whole ? -EINVAL : load && !fits ? -EOPNOTSUPP : 0));
            if (!fits) {
                CHECK(e || !job.continuation);
                continue;
            }
            CHECK(job.width == boxes[i].width && job.height == boxes[i].height &&
                  (load || (job.continuation & 0xffu) == job.bo_count));
            const uint64_t program =
                UINT64_C(0x20000000) + ((uint64_t)(word_at(at + 8u) & 0xffffffu) << 4);
            const uint32_t from = word_at(program + 40u);
            float u[2];
            const uint32_t left = word_at(at + 0x0cu), right = word_at(at + 0x14u);
            memcpy(&u[0], &left, sizeof(u[0]));
            memcpy(&u[1], &right, sizeof(u[1]));
            CHECK(word_at(program + 12u) ==
                      (0x6c000000u | (boxes[i].row - 1u) << 12 | (boxes[i].height - 1u)) &&
                  from == wide.gpu_va + boxes[i].y * pitch &&
                  from + boxes[i].height * pitch <= wide.gpu_va + boxes[i].rows * pitch);
            CHECK(u[0] * (float)boxes[i].row == (float)boxes[i].x &&
                  u[1] * (float)boxes[i].row == (float)(boxes[i].x + boxes[i].width) &&
                  word_at(at + 0x34u) == ((boxes[i].width + 1024u) << 20 | 0x4000u) &&
                  word_at(at + 0x3cu) == (0x40000000u | (boxes[i].height + 1024u) << 4));
            const uint32_t *pbe = pbe_words(pds, part.gpu_va);
            CHECK((pbe[0] >> 16 & 0x3ffu) == boxes[i].row / 2u - 1u);
        }
    fake_free(NULL, &wide);
    fake_free(NULL, &depth);
    fake_free(NULL, &colour);
    fake_free(NULL, &cont_object);
    fake_free(NULL, &cont_code);
    fake_free(NULL, &object);
    fake_free(NULL, &code_bo);
}

/* One frame of WIDTH x HEIGHT (a mixed framebuffer's area) into TARGET and DEPTH, with the
 * continuation buffers offered: the end's result, and the job's ZLSCTL in *ZLS. */
static int mixed_end(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                     const struct poulsback_frame_bo *stream,
                     const struct poulsback_frame_gpu_draw *draw, uint32_t width, uint32_t height,
                     const struct poulsback_frame_buffer *target,
                     const struct poulsback_frame_buffer *depth, struct poulsback_frame_bo cont[2],
                     struct poulsback_frame_job *job, uint32_t *zls)
{
    const struct poulsback_frame_shape s = sized(POULSBACK_FRAME_SOLID, width, height);
    begin_slot(w, pds, stream);
    poulsback_frame_continuation(w, &cont[0], &cont[1]);
    poulsback_frame_load(w, NULL, NULL);
    CHECK(!prepared_draw_gpu(w, &s, draw));
    const int e = poulsback_frame_end(w, target, depth, job);
    if (e) {
        poulsback_frame_abort(w);
        return e;
    }
    CHECK(job->width == width && job->height == height && listed(job, target->handle));
    *zls = raster_value(job, 0x480);
    return 0;
}
/* Mixed framebuffers (docs/internals/mesa/draw-state.md#fragment-state-and-blits): the frame renders the
 * attachments' intersection, its depth at the attachment's own pitch (ZLSEXTENT its 32-rounded
 * width in 16-pixel units, less one).
 * - A twiddled level larger than the area: the PBE's XSIZE, YSIZE (PIXELBE1S0 31:28, 27:24) and
 *   LINESTRIDE (PIXELBE0 25:16) the level's, its clip (PIXELBE1S1 YMAX 23:12, XMAX 11:0) the
 *   area's, the relocation
 *   span the level's footprint (a target smaller than it, or a level smaller than the area, is
 *   refused); a level the frame's size given or not gives the same words.
 * - 16-bit and MONO stride targets take a depth pitch with their own LINESTRIDE.
 * - A BGRA8 stride frame whose colour rows are wider than its own pitch has a continuation that
 *   samples the rows' width (the kernel splits it as a matched frame); 16-bit, MONO and twiddled
 *   frames have one that samples the target's own form: a twiddled level at its size,
 *   stride rows at the frame's width (their pitch the texture unit's) or at the rows' width, and
 *   none for rows the texture unit cannot name. */
/* The continuation of JOB samples the target's own texture: its sampled object in
 * CONT[1] names DOUTT1 WORD1 and DOUTT2 ADDRESS, nearest, clamped to the edge in U and V (DOUTT0
 * 8:6 and 5:3 CLAMP) with no explicit pitch, MIPMAPCLAMP 15 (one level), CHANREPLICATE for the U8
 * forms, and reads U to U_RIGHT and V to V_BOTTOM. */
static void check_target_continuation(const struct poulsback_frame_job *job,
                                      const struct poulsback_frame_bo cont[2], uint32_t word1,
                                      uint64_t address, bool replicate, float u_right,
                                      float v_bottom)
{
    CHECK((job->continuation & 0xffu) == job->bo_count &&
          job->bos[job->bo_count - 1u].handle == cont[1].handle);
    const uint64_t primary =
        UINT64_C(0x20000000) + ((uint64_t)(word_at(cont[1].gpu_va + 8u) & 0xffffffu) << 4);
    const uint32_t word0 = word_at(primary + 8u);
    uint32_t u, v;
    memcpy(&u, &u_right, sizeof(u));
    memcpy(&v, &v_bottom, sizeof(v));
    CHECK(word_at(primary + 12u) == word1 && word_at(primary + 40u) == address &&
          (word0 >> 30 & 1u) == replicate && !(word0 >> 9 & 0x1fu) && (word0 & 0x1f8u) == 0x90u &&
          (word0 >> 17 & 15u) == 15u && !(word0 >> 31) && word_at(cont[1].gpu_va + 0x14u) == u &&
          word_at(cont[1].gpu_va + 0x20u) == v);
}
static void mixed_level_frames(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_bo *pds,
                               const struct poulsback_frame_bo *stream,
                               const struct poulsback_frame_gpu_draw *draw)
{
    static const struct {
        uint32_t level, width, height;
    } twiddled[] = {{128, 100, 77}, {128, 77, 100}, {64, 50, 38}, {64, 38, 50}, {128, 128, 128}};
    struct poulsback_frame_bo colour, depth, cont[2];
    struct poulsback_frame_job job;
    uint32_t zls;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 1u << 20, &colour));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 1u << 20, &depth));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &cont[0]));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &cont[1]));
    /* a depth 200 pixels wide: rows of 224 pixels, ZLSEXTENT 224 / 16 - 1 */
    const struct poulsback_frame_buffer wide_zs = {depth.handle, 896, depth.gpu_va, depth.size};
    for (unsigned format = 0; format < 2; format++) {
        const uint32_t bytes = format ? 2u : 4u;
        const uint8_t form =
            format ? POULSBACK_FRAME_TARGET_R5G6B5 : POULSBACK_FRAME_TARGET_B8G8R8A8;
        for (unsigned i = 0; i < sizeof(twiddled) / sizeof(twiddled[0]); i++) {
            const uint32_t level = twiddled[i].level, width = twiddled[i].width,
                           height = twiddled[i].height, span = level * level * bytes;
            struct poulsback_frame_buffer target = {
                colour.handle, 0,    colour.gpu_va,        span,
                true,          form, .level_width = level, .level_height = level};
            CHECK(!mixed_end(w, pds, stream, draw, width, height, &target, &wide_zs, cont, &job,
                             &zls));
            const uint32_t *pbe = pbe_words(pds, colour.gpu_va);
            const uint32_t size = (uint32_t)__builtin_ctz(level) - 4u;
            CHECK(pbe[0] >> 28 == (format ? 3u : 0u) && (pbe[0] >> 26 & 3u) == 2u &&
                  (pbe[0] >> 16 & 0x3ffu) == (level - 1u) / 2u);
            CHECK(pbe[2] >> 24 == (size << 4 | size) && !(pbe[2] & 0x00ffffffu));
            CHECK((pbe[3] & 0x00ffffffu) == ((height - 1u) << 12 | (width - 1u)));
            CHECK((zls >> 8 & 0xffu) == 224u / 16u - 1u);
            const uint32_t log2 = (uint32_t)__builtin_ctz(level);
            check_target_continuation(&job, cont, (format ? 5u : 12u) << 24 | log2 << 16 | log2,
                                      colour.gpu_va, false, (float)width / (float)level,
                                      (float)height / (float)level);
            uint32_t words[4];
            memcpy(words, pbe, sizeof(words));
            /* the level's footprint less one byte, or a level smaller than the area: refused */
            target.size = span - 1u;
            CHECK(mixed_end(w, pds, stream, draw, width, height, &target, &wide_zs, cont, &job,
                            &zls) == -EINVAL);
            target.size = span;
            target.level_width = target.level_height = level / 2u;
            CHECK(mixed_end(w, pds, stream, draw, width, height, &target, &wide_zs, cont, &job,
                            &zls) == -EINVAL);
            if (width != level)
                continue;
            /* the level the frame's size: the words of a frame given no level */
            target.level_width = target.level_height = 0;
            CHECK(!mixed_end(w, pds, stream, draw, width, height, &target, &wide_zs, cont, &job,
                             &zls));
            CHECK(!memcmp(pbe_words(pds, colour.gpu_va), words, sizeof(words)));
            /* an ordinary frame (depth at the frame's pitch) of the whole level, and the level as
             * a cube's fourth face: the level sampled at its address, U and V 1 */
            const uint32_t word1 = (format ? 5u : 12u) << 24 | log2 << 16 | log2;
            const struct poulsback_frame_buffer frame_zs = {depth.handle, 0, depth.gpu_va,
                                                            depth.size};
            for (unsigned face = 0; face < 4; face += 3) {
                target.gpu_va = colour.gpu_va + face * span;
                CHECK(!mixed_end(w, pds, stream, draw, width, height, &target, &frame_zs, cont,
                                 &job, &zls));
                check_target_continuation(&job, cont, word1, target.gpu_va, false, 1.0f, 1.0f);
            }
            target.gpu_va = colour.gpu_va;
        }
    }
    /* the twiddled A1R5G5B5 and A4R4G4B4 levels (texture formats 4 and 2); a twiddled target
     * whose level is not square names none (the context renders only square levels in place,
     * docs/internals/mesa/resources.md, so the continuation takes no other) */
    const struct poulsback_frame_buffer level_zs = {depth.handle, 0, depth.gpu_va, depth.size};
    for (unsigned f = 0; f < 2; f++) {
        struct poulsback_frame_buffer target = {colour.handle,
                                                0,
                                                colour.gpu_va,
                                                128u * 128u * 2u,
                                                true,
                                                f ? POULSBACK_FRAME_TARGET_A4R4G4B4
                                                  : POULSBACK_FRAME_TARGET_A1R5G5B5,
                                                .level_width = 128,
                                                .level_height = 128};
        CHECK(!mixed_end(w, pds, stream, draw, 128, 128, &target, &level_zs, cont, &job, &zls));
        check_target_continuation(&job, cont, (f ? 2u : 4u) << 24 | 7u << 16 | 7u, colour.gpu_va,
                                  false, 1.0f, 1.0f);
        target.level_height = 64;
        CHECK(!mixed_end(w, pds, stream, draw, 128, 64, &target, &level_zs, cont, &job, &zls) &&
              !job.continuation);
    }
    /* 16-bit and MONO stride rows under a 100 x 77 area with the wide depth: LINESTRIDE the rows'
     * pixel pairs, ZLSEXTENT the depth's. Rows of 128 pixels (the texture unit's pitch at the
     * frame's width): a continuation sampling 100 texels of the form (U 1); rows of 256: 256
     * texels (U 100 / 256); rows of 120 (no 32-texel pitch): none */
    static const uint8_t forms[] = {
        POULSBACK_FRAME_TARGET_R5G6B5,   POULSBACK_FRAME_TARGET_A1R5G5B5,
        POULSBACK_FRAME_TARGET_A4R4G4B4, POULSBACK_FRAME_TARGET_A8,
        POULSBACK_FRAME_TARGET_R8,       POULSBACK_FRAME_TARGET_R8G8};
    static const uint8_t bytes[] = {2, 2, 2, 1, 1, 2}, hw_format[] = {5, 4, 2, 0, 0, 7};
    static const uint32_t row_texels[] = {128, 256, 120};
    for (unsigned k = 0; k < sizeof(forms); k++)
        for (unsigned r = 0; r < 3; r++) {
            const uint32_t texels = row_texels[r];
            const struct poulsback_frame_buffer target = {colour.handle, texels * bytes[k],
                                                          colour.gpu_va, texels * bytes[k] * 100u,
                                                          false,         forms[k]};
            CHECK(!mixed_end(w, pds, stream, draw, 100, 77, &target, &wide_zs, cont, &job, &zls));
            const uint32_t *pbe = pbe_words(pds, colour.gpu_va);
            CHECK((pbe[0] >> 16 & 0x3ffu) == (texels - 1u) / 2u && (zls >> 8 & 0xffu) == 13u);
            if (texels == 120u) {
                CHECK(!job.continuation);
                continue;
            }
            const uint32_t sampled = texels == 128u ? 100u : texels;
            check_target_continuation(
                &job, cont, 0x60000000u | (uint32_t)hw_format[k] << 24 | (sampled - 1u) << 12 | 76u,
                colour.gpu_va, bytes[k] == 1u || forms[k] == POULSBACK_FRAME_TARGET_R8G8,
                100.0f / (float)sampled, 1.0f);
        }
    /* BGRA8: rows of 256 pixels (1024 bytes), the 100 x 77 area. With the depth's pitch the frame
     * has a continuation whose sampled texture is 256 texels wide, read over U = 100 / 256; at
     * the frame's own pitch (128 pixels) the texture is the frame's width */
    for (unsigned rows = 0; rows < 2; rows++) {
        const uint32_t pitch = rows ? 512u : 1024u, texels = rows ? 100u : 256u;
        const struct poulsback_frame_buffer target = {colour.handle, pitch, colour.gpu_va,
                                                      pitch * 77u};
        CHECK(!mixed_end(w, pds, stream, draw, 100, 77, &target, &wide_zs, cont, &job, &zls));
        CHECK((job.continuation & 0xffu) == job.bo_count &&
              job.bos[job.bo_count - 1u].handle == cont[1].handle);
        const uint64_t primary =
            UINT64_C(0x20000000) + ((uint64_t)(word_at(cont[1].gpu_va + 8u) & 0xffffffu) << 4);
        const float u = 100.0f / (float)texels;
        uint32_t u_bits;
        memcpy(&u_bits, &u, sizeof(u_bits));
        CHECK(word_at(primary + 12u) == (0x6c000000u | (texels - 1u) << 12 | 76u) &&
              word_at(primary + 40u) == colour.gpu_va && word_at(cont[1].gpu_va + 0x14u) == u_bits);
        CHECK((pbe_words(pds, colour.gpu_va)[0] >> 16 & 0x3ffu) == pitch / 8u - 1u &&
              (zls >> 8 & 0xffu) == 13u);
    }
    /* heights alone (the depth at the frame's pitch): a twiddled level keeps its words, the ZLS
     * its own extent (128 / 16 - 1) */
    const struct poulsback_frame_buffer plain_zs = {depth.handle, 0, depth.gpu_va, depth.size};
    {
        const struct poulsback_frame_buffer target = {colour.handle,      0,    colour.gpu_va,
                                                      128u * 128u * 4u,   true, .level_width = 128,
                                                      .level_height = 128};
        CHECK(!mixed_end(w, pds, stream, draw, 128, 77, &target, &plain_zs, cont, &job, &zls));
        const uint32_t *pbe = pbe_words(pds, colour.gpu_va);
        CHECK((pbe[0] >> 16 & 0x3ffu) == 63u && pbe[2] >> 24 == 0x33u &&
              (pbe[3] & 0x00ffffffu) == (76u << 12 | 127u) && (zls >> 8 & 0xffu) == 7u);
    }
    /* a packed sub-tile level (8 x 8) only at its own size: a smaller frame is refused */
    for (unsigned side = 6; side <= 8; side += 2) {
        const struct poulsback_frame_buffer target = {colour.handle,    0,    colour.gpu_va,
                                                      8u * 8u * 4u,     true, .level_width = 8,
                                                      .level_height = 8};
        CHECK(mixed_end(w, pds, stream, draw, side, side, &target, &plain_zs, cont, &job, &zls) ==
              (side == 8 ? 0 : -EINVAL));
    }
    /* its continuation samples the 8 x 8 level (log2 3) */
    check_target_continuation(&job, cont, 12u << 24 | 3u << 16 | 3u, colour.gpu_va, false, 1.0f,
                              1.0f);
    /* an ordinary R5G6B5 frame at its rows' pitch (100 pixels in rows of 128: the texture unit's
     * at the frame's width): sampled at the frame's width, U 1 */
    {
        const struct poulsback_frame_buffer target = {
            colour.handle, 256, colour.gpu_va, 256u * 77u, false, POULSBACK_FRAME_TARGET_R5G6B5};
        CHECK(!mixed_end(w, pds, stream, draw, 100, 77, &target, &plain_zs, cont, &job, &zls));
        check_target_continuation(&job, cont, 0x65000000u | 99u << 12 | 76u, colour.gpu_va, false,
                                  1.0f, 1.0f);
    }
    /* A frame without a depth attachment that asked for a region its continuation's pitch
     * declines ends whole at the target's wider pitch: it is no mixed frame, and has no
     * continuation (the sampled texture would be the frame's width at another pitch) */
    {
        struct poulsback_frame_shape s = sized(POULSBACK_FRAME_SOLID, 100, 77);
        s.no_depth = true;
        const struct poulsback_frame_buffer target = {colour.handle,      1024,
                                                      colour.gpu_va,      1024u * 77u,
                                                      .region_width = 50, .region_height = 40};
        begin_slot(w, pds, stream);
        poulsback_frame_continuation(w, &cont[0], &cont[1]);
        poulsback_frame_load(w, NULL, NULL);
        CHECK(!prepared_draw_gpu(w, &s, draw));
        CHECK(!poulsback_frame_end(w, &target, &plain_zs, &job));
        CHECK(job.width == 100 && job.height == 77 && !job.continuation);
    }
    fake_free(NULL, &cont[1]);
    fake_free(NULL, &cont[0]);
    fake_free(NULL, &depth);
    fake_free(NULL, &colour);
    puts("mixed frames: twiddled level words and span, 16-bit/MONO depth pitch, BGRA8 continuation "
         "at the rows' width, twiddled/16-bit/MONO continuations of the target's form PASS");
}

/* The TA header and ZLS load bits by frame. Every stream opens with one 32-byte entry whose
 * INDEXLIST carries IDXPRES3 and the WRAPCOUNT word (docs/internals/mesa/frames.md#stream-start):
 * the depth clear where depth is kept but not loaded (a fresh depth frame and one that skips its
 * depth load: Z-free, no_depth_load), with no mask entry; the mask entry in a frame without depth,
 * fresh or loaded, and in one that loads its depth. The draw and trailer follow at the same places
 * either way, and the registers do not depend on the entry. A frame without depth stores nothing
 * on a kernel that splits a job without store bits (NOSTORE_SPLIT), and stores as every frame on
 * an older one. */
static void depth_load_store_flags(struct poulsback_frame_writer *w,
                                   const struct poulsback_frame_bo *pds,
                                   const struct poulsback_frame_bo *stream,
                                   const struct poulsback_frame_gpu_draw *draw)
{
    static const struct {
        bool no_depth, load, no_depth_load, clear;
        uint32_t want_zls_bits;
    } cases[] = {
        {false, false, false, true, 0x004000d0u}, {false, true, false, false, 0x006000f6u},
        {false, true, true, true, 0x004000d0u},   {false, false, true, true, 0x004000d0u},
        {true, false, false, false, 0x004000d0u}, {true, true, false, false, 0x004000d0u},
    };
    enum { BYTES = TA_HEADER + TA_GPU_ENTRY + TA_TRAILER };
    struct poulsback_frame_bo colour, depth;
    struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    uint8_t stream_of[6][BYTES];
    s.width = s.height = 256u;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 256u * 1024u, &colour));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH,
                      poulsback_frame_scratch_bytes(256u, 256u, false), &depth));
    for (unsigned n = 0; n < 2 * sizeof(cases) / sizeof(cases[0]); n++) {
        const unsigned c = n % (sizeof(cases) / sizeof(cases[0]));
        const bool nostore = n >= sizeof(cases) / sizeof(cases[0]);
        struct poulsback_frame_job job;
        const struct poulsback_frame_buffer target = {colour.handle, 1024u, colour.gpu_va,
                                                      colour.size};
        const struct poulsback_frame_buffer zs = {depth.handle,
                                                  0,
                                                  depth.gpu_va,
                                                  depth.size,
                                                  .no_depth_load = cases[c].no_depth_load,
                                                  .nostore_split = nostore};
        uint32_t words[TA_HEADER / 4u], mask[TA_HEADER / 4u], clear[TA_HEADER / 4u];
        s.no_depth = cases[c].no_depth;
        begin_slot(w, pds, stream);
        if (cases[c].load)
            poulsback_frame_load(w, NULL, NULL);
        CHECK(!prepared_draw_gpu(w, &s, draw));
        CHECK(!poulsback_frame_end(w, &target, &zs, &job));
        const uint8_t *ta = ta_stream(&job);
        memcpy(stream_of[c], ta, BYTES);
        memcpy(words, ta, sizeof(words));
        memcpy(mask, w->fs->words.mask, sizeof(mask));
        memcpy(clear, w->fs->words.clear, sizeof(clear));
        /* Both of the state's headers, word for word: STATE (its state program's address, then
         * 0x0c02a203), the list's word 0 with IDXPRES3 and six indices, the index address,
         * word 2, WRAPCOUNT, the vertex PDS address and word 5. They differ in the STATE's
         * program: the mask's viewport pass or the depth clear's. */
        for (unsigned k = 0; k < 2; k++) {
            const uint32_t *h = k ? clear : mask;
            CHECK(h[0] >> 30 == 1 && h[1] == 0x0c02a203u && h[2] == 0x81c00006u && h[4] == 0 &&
                  h[5] == 0x003fffffu && h[6] >> 30 == 0 && h[7] == 0x02000103u);
        }
        CHECK(mask[0] != clear[0] && mask[3] == clear[3] && mask[6] == clear[6]);
        /* the frame's: the depth clear alone where it clears, else the mask entry */
        CHECK(!memcmp(words, cases[c].clear ? clear : mask, TA_HEADER));
        CHECK(memcmp(words, cases[c].clear ? mask : clear, TA_HEADER));
        CHECK(!memcmp(ta + TA_HEADER + TA_GPU_ENTRY, w->fs->words.end, TA_TRAILER));
        /* IPFMISC keeps PROCESSEMPTY clear: the opening entry covers every tile; BGOBJ's MASK
         * (8) sets the draw mask at the render's start, the only mask setup where the stream
         * opens with the depth clear */
        CHECK(raster_value(&job, 0x414) == 0xf0000u);
        CHECK(raster_value(&job, 0x4bc) == 0x300u);
        CHECK((raster_value(&job, 0x480) & 0x006000f6u) ==
              (nostore && cases[c].no_depth ? 0u : cases[c].want_zls_bits));
    }
    /* with depth, the draw is the same after either entry */
    CHECK(!memcmp(stream_of[0] + TA_HEADER, stream_of[1] + TA_HEADER, TA_GPU_ENTRY + TA_TRAILER));
    /* without depth, the fresh frame's stream is the loaded one's */
    CHECK(!memcmp(stream_of[4], stream_of[5], BYTES));
    fake_free(NULL, &depth);
    fake_free(NULL, &colour);
}

/* A Z-free frame (docs/internals/mesa/frames.md#z-free-frames) is the unloaded form with the
 * engine's scratch in the attachment's place: every register, TA word and listed BO the same but the
 * depth's handle; against the loading form only ZLSCTL's load bits and the TA depth clear differ. */
static void zfree_frames(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                         const struct poulsback_frame_bo *stream,
                         const struct poulsback_frame_gpu_draw *draw)
{
    struct poulsback_frame_bo colour, depth, scratch;
    struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    s.width = s.height = 256u;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 256u * 1024u, &colour));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, poulsback_frame_depth_bytes(256u, 256u),
                      &depth));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 4u << 20, &scratch));
    const struct poulsback_frame_buffer target = {colour.handle, 1024u, colour.gpu_va, colour.size};
    for (unsigned load = 0; load < 2; load++) {
        const struct poulsback_frame_buffer zs[3] = {
            {depth.handle, 0, depth.gpu_va, depth.size},
            {depth.handle, 0, depth.gpu_va, depth.size, .no_depth_load = true},
            {scratch.handle, 0, scratch.gpu_va, scratch.size, .no_depth_load = true}};
        struct poulsback_frame_job job[3];
        uint8_t header[3][TA_HEADER]; /* each job's, before the slot's next frame */
        for (unsigned k = 0; k < 3; k++) {
            begin_slot(w, pds, stream);
            if (load)
                poulsback_frame_load(w, NULL, NULL);
            CHECK(!prepared_draw_gpu(w, &s, draw));
            CHECK(!poulsback_frame_end(w, &target, &zs[k], &job[k]));
            memcpy(header[k], ta_stream(&job[k]), TA_HEADER);
        }
        const struct poulsback_frame_job *loading = &job[0], *ref = &job[1], *zfree = &job[2];
        CHECK(zfree->width == ref->width && zfree->height == ref->height &&
              zfree->bo_count == ref->bo_count && zfree->ta_count == ref->ta_count &&
              zfree->raster_count == ref->raster_count && zfree->continuation == ref->continuation);
        CHECK(!memcmp(zfree->ta, ref->ta, ref->ta_count * sizeof(ref->ta[0])));
        CHECK(!memcmp(zfree->raster, ref->raster, ref->raster_count * sizeof(ref->raster[0])));
        CHECK(!memcmp(header[2], header[1], TA_HEADER));
        unsigned swapped = 0;
        for (uint32_t i = 0; i < ref->bo_count; i++) {
            const bool depth_bo = ref->bos[i].handle == depth.handle;
            CHECK(zfree->bos[i].flags == ref->bos[i].flags);
            CHECK(zfree->bos[i].handle == (depth_bo ? scratch.handle : ref->bos[i].handle));
            swapped += depth_bo;
        }
        CHECK(swapped == 1);
        CHECK(same_job(loading, ref) == !load);
        for (uint32_t i = 0; i < ref->raster_count; i++)
            CHECK(loading->raster[i].offset == ref->raster[i].offset &&
                  (loading->raster[i].value ^ ref->raster[i].value) ==
                      (load && ref->raster[i].offset == 0x480 ? 0x00200026u : 0u));
        CHECK(!memcmp(header[0], header[1], TA_HEADER) == !load);
    }
    fake_free(NULL, &scratch);
    fake_free(NULL, &depth);
    fake_free(NULL, &colour);
}

/* The frame words of two contexts sharing one depth surface, with its validity (the bit the
 * product's resource keeps, tested on real resources in test_private_mip) held here. */
static void multi_context_depth_sharing(struct poulsback_frame_writer *w,
                                        const struct poulsback_frame_bo *pds,
                                        const struct poulsback_frame_bo *stream,
                                        const struct poulsback_frame_gpu_draw *draw)
{
    bool zs_valid = false; /* never rendered into */

    struct poulsback_frame_bo colour, depth;
    struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    uint8_t cleared_header[TA_HEADER];
    s.width = s.height = 256u;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 256u * 1024u, &colour));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH,
                      poulsback_frame_scratch_bytes(256u, 256u, false), &depth));

    const struct poulsback_frame_buffer target = {colour.handle, 1024u, colour.gpu_va, colour.size};

    /* Context A renders first frame on the shared drawable/depth:
     * depth load is elided because zs is invalid (initial use). */
    bool ctx_a_no_depth_load = !zs_valid;
    CHECK(ctx_a_no_depth_load);

    struct poulsback_frame_job job_a;
    const struct poulsback_frame_buffer zs_a = {
        depth.handle, 0, depth.gpu_va, depth.size, .no_depth_load = ctx_a_no_depth_load,
    };
    begin_slot(w, pds, stream);
    CHECK(!prepared_draw_gpu(w, &s, draw));
    CHECK(!poulsback_frame_end(w, &target, &zs_a, &job_a));
    memcpy(cleared_header, ta_stream(&job_a), sizeof(cleared_header));

    /* Context A flushes (non-invalidating / end_of_frame=false):
     * submit completes and marks shared depth valid. */
    zs_valid = true;
    CHECK(zs_valid);

    /* Context B draws onto the SAME drawable with depth test enabled and
     * NO glClear(GL_DEPTH_BUFFER_BIT).
     * Context B queries shared depth validity: zs is valid, so no_depth_load == false. */
    bool ctx_b_no_depth_load = !zs_valid;
    CHECK(!ctx_b_no_depth_load);

    struct poulsback_frame_job job_b;
    const struct poulsback_frame_buffer zs_b = {
        depth.handle, 0, depth.gpu_va, depth.size, .no_depth_load = ctx_b_no_depth_load,
    };
    begin_slot(w, pds, stream);
    poulsback_frame_load(w, NULL, NULL); /* depth test enabled: loads depth */
    CHECK(!prepared_draw_gpu(w, &s, draw));
    CHECK(!poulsback_frame_end(w, &target, &zs_b, &job_b));

    /* Context B opens with the mask entry, not the depth clear (preserves Context A's depth). */
    CHECK(memcmp(ta_stream(&job_b), cleared_header, sizeof(cleared_header)) != 0);
    CHECK(!memcmp(ta_stream(&job_b), w->fs->words.mask, TA_HEADER) &&
          !memcmp(cleared_header, w->fs->words.clear, TA_HEADER));

    /* Context B's raster ZLS bits enable both load and store (loads and preserves depth). */
    uint32_t zls_b = 0;
    for (uint32_t i = 0; i < job_b.raster_count; i++)
        if (job_b.raster[i].offset == 0x480)
            zls_b = job_b.raster[i].value;
    CHECK((zls_b & 0x006000f6u) == 0x006000f6u);

    /* Full-clear invalidation: Context B performs glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT).
     * Both depth and stencil cleared -> resets zs_valid to false. */
    zs_valid = false;
    CHECK(!zs_valid);

    /* Next draw on any context sharing the surface must have no_depth_load == true. */
    bool next_no_depth_load = !zs_valid;
    CHECK(next_no_depth_load);

    struct poulsback_frame_job job_clear;
    const struct poulsback_frame_buffer zs_cleared = {
        depth.handle, 0, depth.gpu_va, depth.size, .no_depth_load = next_no_depth_load,
    };
    begin_slot(w, pds, stream);
    CHECK(!prepared_draw_gpu(w, &s, draw));
    CHECK(!poulsback_frame_end(w, &target, &zs_cleared, &job_clear));
    CHECK(!memcmp(ta_stream(&job_clear), cleared_header, sizeof(cleared_header)));

    /* Invalidation via invalidate_resource callback:
     * After Context A renders and marks the surface valid... */
    zs_valid = true;
    CHECK(zs_valid);
    /* ...explicit invalidate_resource(pipe, zs) clears validity: */
    zs_valid = false;
    CHECK(!zs_valid);

    fake_free(NULL, &depth);
    fake_free(NULL, &colour);
}

/* The frame's one draw marked sampled ends as the raster-only job of the TA job TA (the same
 * frame unmarked): the same size, BO list and raster table but for IPFMISC |= PROCESSEMPTY,
 * ZLSCTL 0 and BGOBJTAG naming the sampled object, no TA registers or continuation, the same PBE
 * words (QUAD_PBE: the first four, read where the TA job left them, at TARGET_VA); the object in
 * the slot's background buffers carries SAMPLE's words and per-vertex coordinates. A second draw
 * leaves the frame on the TA path. */
static void
check_raster_only(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                  const struct poulsback_frame_bo *stream, const struct poulsback_frame_shape *s,
                  const struct poulsback_frame_gpu_draw *draw,
                  const struct poulsback_frame_sample *sample,
                  const struct poulsback_frame_buffer *color,
                  const struct poulsback_frame_buffer *z, const struct poulsback_frame_job *ta)
{
    struct poulsback_frame_gpu_draw d = *draw;
    struct poulsback_frame_job job;
    uint32_t pbe[4];
    uint32_t uv[4];
    memcpy(pbe, pbe_words(pds, color->gpu_va), sizeof(pbe));
    memcpy(uv, sample->uv, sizeof(uv));
    d.sample = sample;
    begin_slot(w, pds, stream);
    CHECK(!prepared_draw_gpu(w, s, &d));
    CHECK(!poulsback_frame_end(w, color, z, &job));
    CHECK(job.raster_only && !job.ta_count && !job.continuation && !ta->raster_only);
    CHECK(job.width == ta->width && job.height == ta->height && job.bo_count == ta->bo_count &&
          !memcmp(job.bos, ta->bos, job.bo_count * sizeof(job.bos[0])));
    CHECK(!memcmp(pbe_words(pds, color->gpu_va), pbe, sizeof(pbe)));
    /* the launch prefix's IPFMISC is there to take PROCESSEMPTY: the raster table keeps its size */
    CHECK(raster_has(ta, 0x414) && job.raster_count == ta->raster_count);
    uint32_t tag = 0;
    for (uint32_t i = 0; i < job.raster_count; i++) {
        const struct poulsback_submit_reg *r = &job.raster[i];
        if (r->offset == 0x414)
            CHECK(r->value == (raster_value(ta, 0x414) | 0x100u));
        else if (r->offset == 0x480)
            CHECK(!r->value);
        else if (r->offset == 0x4c4)
            tag = i + 1u;
        else
            CHECK(!memcmp(r, &ta->raster[i], sizeof(*r)));
    }
    CHECK(tag);
    const struct poulsback_submit_reg *r = &job.raster[tag - 1u];
    CHECK(r->value == 0x02000000u && r->bo &&
          job.bos[r->bo - 1u].handle == fakes[pds->handle - 1000u].background_object.handle);
    const uint64_t object = fakes[pds->handle - 1000u].background_object.gpu_va;
    const uint64_t primary = 0x20000000u + (uint64_t)(word_at(object + 8) & 0xffffffu) * 16u;
    CHECK(word_at(primary + 8) == sample->words.word[0] &&
          word_at(primary + 12) == sample->words.word[1] &&
          word_at(primary + 40) == sample->words.word[2]);
    CHECK(word_at(object + 0x0c) == uv[0] && word_at(object + 0x10) == uv[2] &&
          word_at(object + 0x14) == uv[1] && word_at(object + 0x18) == uv[2] &&
          word_at(object + 0x1c) == uv[0] && word_at(object + 0x20) == uv[3] &&
          word_at(object + 0x24) == 2);
    /* a second draw: the TA job, as unmarked */
    begin_slot(w, pds, stream);
    CHECK(!prepared_draw_gpu(w, s, &d));
    CHECK(!prepared_draw_gpu(w, s, &d));
    CHECK(!poulsback_frame_end(w, color, z, &job));
    CHECK(!job.raster_only && job.ta_count == ta->ta_count);
    /* a loading frame keeps its load */
    begin_slot(w, pds, stream);
    poulsback_frame_load(w, NULL, NULL);
    CHECK(!prepared_draw_gpu(w, s, &d));
    CHECK(!poulsback_frame_end(w, color, z, &job));
    CHECK(!job.raster_only && job.ta_count);
    /* a frame with depth keeps its TA pass (a depth chain is one: chain_valid asks depth) */
    {
        struct poulsback_frame_shape deep = *s;
        deep.no_depth = false;
        begin_slot(w, pds, stream);
        CHECK(!prepared_draw_gpu(w, &deep, &d));
        CHECK(!poulsback_frame_end(w, color, z, &job));
        CHECK(!job.raster_only && job.ta_count);
    }
}
static void mip_chain_frame(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                            const struct poulsback_frame_bo *stream,
                            const struct poulsback_frame_gpu_draw *draw, unsigned source_side)
{
    const unsigned levels = (unsigned)__builtin_ctz(source_side);
    uint32_t src_offset = 0;
    struct sgx535_texture_layout texture;
    struct poulsback_frame_bo target, depth;
    struct poulsback_frame_job job;
    struct sgx535_vertex_code vs;
    struct sgx535_vertex_instruction in[6] = {0};
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create_load(SGX_USE_SGX535);
    struct poulsback_frame_gpu_draw d = *draw;
    const struct sgx535_texture_sampler sampler = {
        .min_filter = SGX535_FILTER_LINEAR,
        .mag_filter = SGX535_FILTER_LINEAR,
        .mip_filter = SGX535_MIP_NEAREST,
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
    CHECK(f);
    for (unsigned i = 0; i < 6; i++) {
        in[i].opcode = SGX535_VERTEX_MOV;
        in[i].output = (int8_t)i;
        in[i].source[0].kind = SGX535_VERTEX_ATTRIBUTE;
        in[i].source[0].index = (uint16_t)i;
    }
    CHECK(sgx535_vertex_encode(in, 6, 6, &vs) == SGX535_VERTEX_OK);
    const struct poulsback_frame_gpu_program program = {249, vs.words, vs.instruction_count,
                                                        vs.temps};
    d.program = &program;
    d.element_count = 2;
    d.element[0].stride = 24;
    d.element[1] =
        (struct poulsback_frame_gpu_element){d.element[0].handle, d.element[0].address + 16, 2, 24};
    d.tc_count = 1;
    d.tc[0] = 2;
    CHECK(sgx535_texture_layout_init(&texture, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM,
                                     source_side, source_side, 1, levels,
                                     false) == SGX535_TEXTURE_OK);
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, texture.size, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH,
                      poulsback_frame_depth_bytes(source_side / 2, source_side / 2), &depth));
    for (unsigned level = 1; level <= levels; level++) {
        const unsigned side = source_side >> level, i = level - 1u;
        const unsigned tile_log = side < 16 ? 0 : (unsigned)__builtin_ctz(side) - 4u;
        const uint32_t read_bytes = 16u * side * side, write_bytes = 4u * side * side;
        const uint32_t dst_offset = src_offset + read_bytes;
        const uint32_t last = (side - 1u) << 12 | (side - 1u);
        const struct sgx535_texture_view view = {i, i, 0};
        struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
        struct poulsback_fragment_texture t = {
            .width = side * 2, .height = side * 2, .handle = target.handle};
        struct poulsback_fragment_state st = {.height = side,
                                              .isp = {.front_ccw = 1, .colormask = 15},
                                              .key = {.colormask = 15},
                                              .texture = {&t}};
        const struct poulsback_frame_buffer color = {
            target.handle, 0,    target.gpu_va + dst_offset,
            write_bytes,   true, POULSBACK_FRAME_TARGET_B8G8R8A8};
        const struct poulsback_frame_buffer z = {depth.handle, 0, depth.gpu_va, depth.size};
        uint32_t entry[13];
        unsigned listings = 0;
        CHECK(sgx535_texture_words(&texture, &sampler, &view, (uint32_t)target.gpu_va, &t.words) ==
              SGX535_TEXTURE_OK);
        CHECK((t.words.word[0] & 0x1e3c00) == 0x1400);
        CHECK(t.words.word[1] == (0x0c000000u | (levels - i) << 16 | (levels - i)));
        CHECK(t.words.word[2] == target.gpu_va + src_offset);
        CHECK(texture.level_offset[i] == src_offset && texture.level_bytes[i] == read_bytes &&
              texture.level_offset[level] == dst_offset &&
              texture.level_bytes[level] == write_bytes);
        d.fragment = poulsback_fragment_draw(f, &st, &refusal);
        CHECK(d.fragment && !refusal);
        s.width = s.height = side;
        s.no_depth = true;
        begin_slot(w, pds, stream);
        CHECK(!prepared_draw_gpu(w, &s, &d));
        CHECK(!poulsback_frame_end(w, &color, &z, &job));
        CHECK(job.width == side && job.height == side);
        memcpy(entry, ta_stream(&job) + TA_HEADER, sizeof(entry));
        check_pixel_outputs(entry + 2, d.fragment, (const uint32_t[]){0x06001000u, 1});
        const uint32_t *pbe = pbe_words(pds, color.gpu_va);
        CHECK(pbe[0] == (0x08008000u | ((side - 1u) / 2u) << 16) && pbe[1] == color.gpu_va &&
              pbe[2] == ((tile_log << 28) | (tile_log << 24)) && pbe[3] == last);
        src_offset = dst_offset;
        for (unsigned b = 0; b < job.bo_count; b++)
            if (job.bos[b].handle == target.handle) {
                CHECK(job.bos[b].flags == POULSBACK_SUBMIT_BO_WRITE);
                listings++;
            }
        CHECK(listings == 1);
        {
            const struct poulsback_frame_sample sample = {t.words, {0.0f, 1.0f, 0.0f, 1.0f}};
            const struct poulsback_frame_job ta = job;
            check_raster_only(w, pds, stream, &s, &d, &sample, &color, &z, &ta);
        }
        if (side <= 8) {
            struct sgx535_texture_layout small;
            const struct sgx535_texture_sampler nearest = {.wrap = {SGX535_WRAP_CLAMP_TO_EDGE,
                                                                    SGX535_WRAP_CLAMP_TO_EDGE,
                                                                    SGX535_WRAP_CLAMP_TO_EDGE}};
            const struct sgx535_texture_view whole = {0};
            struct poulsback_fragment_texture old = {
                .width = side, .height = side, .handle = target.handle};
            struct poulsback_fragment_state load_state = st;
            struct poulsback_frame_gpu_draw load_draw = d;
            CHECK(sgx535_texture_layout_init(&small, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM,
                                             side, side, 1, 0, false) == SGX535_TEXTURE_OK);
            CHECK(small.level_bytes[0] == write_bytes && small.size >= write_bytes &&
                  !(color.gpu_va & 3u));
            CHECK(sgx535_texture_words(&small, &nearest, &whole, (uint32_t)color.gpu_va,
                                       &old.words) == SGX535_TEXTURE_OK);
            CHECK(old.words.word[2] == color.gpu_va);
            load_state.texture[0] = &old;
            load_draw.fragment = poulsback_fragment_draw(f, &load_state, &refusal);
            CHECK(load_draw.fragment && !refusal);
            begin_slot(w, pds, stream);
            poulsback_frame_load(w, NULL, NULL);
            CHECK(!prepared_draw_gpu(w, &s, &load_draw));
            {
                CHECK(!poulsback_frame_end(w, &color, &z, &job));
                const uint32_t *load_pbe = pbe_words(pds, color.gpu_va);
                const uint32_t word0 = side == 8   ? 0x08038000u
                                       : side == 4 ? 0x08018000u
                                                   : 0x08008000u;
                const uint32_t word3 = side == 8   ? 0x7007u
                                       : side == 4 ? 0x3003u
                                       : side == 2 ? 0x1001u
                                                   : 0;
                CHECK(load_pbe[0] == word0 && load_pbe[1] == color.gpu_va && !load_pbe[2] &&
                      load_pbe[3] == word3);
                unsigned writes = 0;
                for (unsigned b = 0; b < job.bo_count; ++b)
                    if (job.bos[b].handle == target.handle) {
                        CHECK(job.bos[b].flags == POULSBACK_SUBMIT_BO_WRITE);
                        ++writes;
                    }
                CHECK(writes == 1);
                for (unsigned invalid = 0; invalid < 2; ++invalid) {
                    struct poulsback_frame_buffer bad = color;
                    if (invalid)
                        bad.gpu_va++;
                    else
                        bad.size--;
                    begin_slot(w, pds, stream);
                    poulsback_frame_load(w, NULL, NULL);
                    CHECK(!prepared_draw_gpu(w, &s, &load_draw));
                    CHECK(poulsback_frame_end(w, &bad, &z, &job) == -EINVAL);
                    poulsback_frame_abort(w);
                }
            }
        }
        struct poulsback_frame_buffer short_color = color;
        short_color.size--;
        begin_slot(w, pds, stream);
        CHECK(!prepared_draw_gpu(w, &s, &d));
        CHECK(poulsback_frame_end(w, &short_color, &z, &job) == -EINVAL);
        poulsback_frame_abort(w);
    }
    CHECK(texture.face_bytes == src_offset + 4);
    poulsback_fragment_destroy(f);
    fake_free(NULL, &depth);
    fake_free(NULL, &target);
}

/* Sub-tile twiddled levels in each 16-bit form: one tile, the form's PACKMODE,
 * their own bytes alone, drawn fresh or loaded. A8 has no twiddled target. */
static void packed_tail_frames(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_bo *pds,
                               const struct poulsback_frame_bo *stream,
                               const struct poulsback_frame_gpu_draw *draw)
{
    static const struct {
        enum poulsback_frame_target format;
        uint32_t packmode;
    } forms[] = {{POULSBACK_FRAME_TARGET_R5G6B5, 3},
                 {POULSBACK_FRAME_TARGET_A1R5G5B5, 4},
                 {POULSBACK_FRAME_TARGET_A4R4G4B4, 5}};
    struct poulsback_frame_bo target, depth;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, poulsback_frame_depth_bytes(8, 8), &depth));
    for (unsigned form = 0; form < 3; form++)
        for (unsigned side = 8; side; side /= 2) {
            const uint32_t word0 =
                forms[form].packmode << 28 | 0x08008000u | ((side - 1u) / 2u) << 16;
            const uint32_t word3 = (side - 1u) << 12 | (side - 1u);
            const struct poulsback_frame_buffer color = {
                target.handle, 0, target.gpu_va + 512u, 2u * side * side, true, forms[form].format};
            const struct poulsback_frame_buffer z = {depth.handle, 0, depth.gpu_va, depth.size};
            struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
            s.width = s.height = side;
            s.no_depth = true;
            for (unsigned load = 0; load < 2; load++) {
                struct poulsback_frame_job job;
                begin_slot(w, pds, stream);
                if (load)
                    poulsback_frame_load(w, NULL, NULL);
                CHECK(!prepared_draw_gpu(w, &s, draw));
                CHECK(!poulsback_frame_end(w, &color, &z, &job));
                const uint32_t *pbe = pbe_words(pds, color.gpu_va);
                CHECK(pbe[0] == word0 && pbe[1] == color.gpu_va && !pbe[2] && pbe[3] == word3);
                CHECK(listed(&job, target.handle));
                for (unsigned invalid = 0; invalid < 2; invalid++) {
                    struct poulsback_frame_buffer bad = color;
                    if (invalid)
                        bad.gpu_va += 2u;
                    else
                        bad.size--;
                    begin_slot(w, pds, stream);
                    if (load)
                        poulsback_frame_load(w, NULL, NULL);
                    CHECK(!prepared_draw_gpu(w, &s, draw));
                    CHECK(poulsback_frame_end(w, &bad, &z, &job) == -EINVAL);
                    poulsback_frame_abort(w);
                }
            }
        }
    fake_free(NULL, &depth);
    fake_free(NULL, &target);
}

/* End real frames with exactly the clipped destination bytes available.
 * The extra multi-row cases distinguish this rule from a row-only exception. */
static void clipped_stride_frames(struct poulsback_frame_writer *w,
                                  const struct poulsback_frame_bo *pds,
                                  const struct poulsback_frame_bo *stream,
                                  const struct poulsback_frame_gpu_draw *draw)
{
    static const unsigned widths[] = {1024, 512, 256, 128, 64, 32, 16, 8, 4, 2, 1, 33, 65, 129};
    struct sgx535_texture_layout layout;
    struct poulsback_frame_bo target, depth;
    CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 1024,
                                     1, 1, 10, false) == SGX535_TEXTURE_OK);
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, layout.size, &target));
    CHECK(
        !fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, poulsback_frame_depth_bytes(1024, 32), &depth));
    for (unsigned i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        const unsigned width = widths[i], height = i < layout.levels ? 1u : 3u;
        const uint32_t pitch = (width * 4u + 127u) & ~127u;
        const uint64_t offset = i < layout.levels ? layout.level_offset[i] : 0;
        const uint64_t extent = (uint64_t)(height - 1u) * pitch + width * 4u;
        const struct poulsback_frame_buffer color = {target.handle, pitch, target.gpu_va + offset,
                                                     extent};
        const struct poulsback_frame_buffer z = {depth.handle, 0, depth.gpu_va, depth.size};
        struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
        s.width = width;
        s.height = height;
        s.no_depth = true;
        for (unsigned load = 0; load < 2; load++) {
            struct poulsback_frame_job job;
            begin_slot(w, pds, stream);
            if (load)
                poulsback_frame_load(w, NULL, NULL);
            CHECK(!prepared_draw_gpu(w, &s, draw));
            CHECK(!poulsback_frame_end(w, &color, &z, &job));
            const uint32_t *pbe = pbe_words(pds, color.gpu_va);
            CHECK(pbe[0] == (0x8000u | (pitch / 8u - 1u) << 16) && pbe[1] == color.gpu_va &&
                  !pbe[2] && pbe[3] == ((height - 1u) << 12 | (width - 1u)));
            CHECK(listed(&job, target.handle));
            for (unsigned invalid = 0; invalid < 3; invalid++) {
                struct poulsback_frame_buffer bad = color;
                if (!invalid)
                    bad.size--;
                else if (invalid == 1)
                    bad.gpu_va++;
                else
                    bad.stride += 64u; /* wider rows, but no whole groups of 32 pixels */
                begin_slot(w, pds, stream);
                if (load)
                    poulsback_frame_load(w, NULL, NULL);
                CHECK(!prepared_draw_gpu(w, &s, draw));
                CHECK(poulsback_frame_end(w, &bad, &z, &job) == -EINVAL);
                poulsback_frame_abort(w);
            }
        }
    }
    fake_free(NULL, &depth);
    fake_free(NULL, &target);
}

/* A register's buffer in JOB, 0 without one. */
static uint32_t register_bo(const struct poulsback_frame_job *job,
                            const struct poulsback_submit_reg *r)
{
    return r->bo ? job->bos[r->bo - 1u].handle : 0;
}
/* The pixels that a render writes by its target's words: the box from XMIN and YMIN to XMAX and YMAX
 * in rows of the words' stride. */
static void write_box(const uint32_t pbe[4], uint32_t base, uint8_t *pixels, uint32_t count)
{
    const uint32_t row = ((pbe[0] >> 16 & 0x3ffu) + 1u) * 2u;
    for (uint32_t y = pbe[2] >> 12 & 0xfffu; y <= (pbe[3] >> 12 & 0xfffu); y++)
        for (uint32_t x = pbe[2] & 0xfffu; x <= (pbe[3] & 0xfffu); x++) {
            const uint32_t at = (pbe[1] - base) / 4u + y * row + x;
            CHECK(at < count);
            if (at < count)
                pixels[at]++;
        }
}
/* A copy to every column of 0 to 47 of a buffer's first row, beside its source in the same rows:
 * each pixel of the rectangle is written once and no other one. From column 40 on the source's end
 * right before it. The render starts at the multiple of 16 pixels at or before the rectangle. */
static void copies_leave_the_rest(struct poulsback_frame_writer *w,
                                  const struct poulsback_frame_bo *pds,
                                  const struct poulsback_frame_bo *stream)
{
    enum { ROW = 128, ROWS = 5, WIDTH = 40 };
    static uint8_t pixels[ROW * ROWS];
    struct poulsback_frame_bo picture;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_2D, sizeof(pixels) * 4u, &picture));
    const uint32_t base = (uint32_t)picture.gpu_va;
    for (uint32_t x = 0; x < 48; x++) {
        const uint32_t from = x < WIDTH ? x + WIDTH : x - WIDTH;
        const struct poulsback_frame_copy copy = {
            .sample = {{{0x1400u, 0x0c000000u, base}},
                       {(float)from / ROW, (float)(from + WIDTH) / ROW, 0.0f, 1.0f}},
            .source = picture.handle,
            .width = WIDTH,
            .height = ROWS};
        const struct poulsback_frame_buffer to = {picture.handle, ROW * 4u, picture.gpu_va + x * 4u,
                                                  picture.size - x * 4u};
        struct poulsback_frame_job job;
        uint32_t pbe[4];
        begin_slot(w, pds, stream);
        CHECK(!poulsback_frame_end_copy(w, &copy, &to, &job) && job.width == WIDTH + x % 16u);
        memcpy(pbe, fake_handle(pds->handle)->bytes + 160, sizeof(pbe));
        CHECK(pbe[1] == base + (x & ~15u) * 4u);
        memset(pixels, 0, sizeof(pixels));
        write_box(pbe, base, pixels, sizeof(pixels));
        for (uint32_t i = 0; i < sizeof(pixels); i++)
            CHECK(pixels[i] == (i % ROW >= x && i % ROW < x + WIDTH));
    }
    fake_free(NULL, &picture);
}
/* A copy without a draw is the raster-only job of the same frame with a sampled draw: the same
 * registers but for the depth bases, which name no buffer, the same words for the target and the
 * same background; and it lists its own buffers only, the target once and as written. It takes a
 * target at any pixel of wider rows, builds one frame state for all sizes, and refuses a target past
 * its buffer, off a pixel or in another form, and a frame that has a draw.
 * One that begins inside 64 bytes is the frame of up to 15 columns more, in front, whose pixels the
 * target's words leave out: at the start of the buffer they begin with its first byte, and beside a
 * source in the same picture they are the source's last ones. */
static void copies_without_a_draw(struct poulsback_frame_writer *w,
                                  const struct poulsback_frame_bo *pds,
                                  const struct poulsback_frame_bo *stream,
                                  const struct poulsback_frame_gpu_draw *draw)
{
    static const struct {
        uint32_t x, y, width, height;
    } boxes[] = {{0, 0, 32, 32},  {1, 0, 1, 1},    {15, 0, 2033, 3},   {31, 5, 300, 300},
                 {640, 3, 33, 7}, {648, 3, 24, 7}, {0, 2047, 2048, 1}, {2047, 0, 1, 2048}};
    const uint32_t pitch = 8192;
    struct poulsback_frame_bo target, source, depth;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_2D, (uint64_t)pitch * 2048, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, poulsback_frame_depth_bytes(2048, 2048),
                      &depth));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_2D, 65536, &source));
    for (unsigned i = 0; i < sizeof(boxes) / sizeof(boxes[0]); i++) {
        const uint32_t skip = boxes[i].y * pitch + boxes[i].x * 4u;
        const struct poulsback_frame_buffer to = {target.handle, pitch, target.gpu_va + skip,
                                                  target.size - skip};
        const uint32_t left = boxes[i].x % 16u;
        const struct poulsback_frame_buffer z = {depth.handle, 0, depth.gpu_va, depth.size};
        const struct poulsback_frame_copy copy = {
            .sample = {{{0x1400u, 0x0c000000u, (uint32_t)source.gpu_va}}, {.125f, .5f, .25f, .75f}},
            .source = source.handle,
            .width = boxes[i].width,
            .height = boxes[i].height};
        struct poulsback_frame_job drawn, job;
        struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
        struct poulsback_frame_gpu_draw d = *draw;
        uint32_t pbe[4], object[17], program[16], *words;
        struct poulsback_frame_buffer whole = to;
        struct poulsback_frame_sample sample = copy.sample;
        whole.gpu_va -= left * 4u;
        whole.size += left * 4u;
        sample.uv[0] -= (.5f - .125f) * (float)left / (float)copy.width;
        s.width = copy.width + left;
        s.height = copy.height;
        s.no_depth = true;
        d.sample = &sample;
        begin_slot(w, pds, stream);
        CHECK(!prepared_draw_gpu(w, &s, &d));
        CHECK(!poulsback_frame_end(w, &whole, &z, &drawn) && drawn.raster_only);
        memcpy(pbe, pbe_words(pds, whole.gpu_va), sizeof(pbe));
        CHECK(!(whole.gpu_va & 63u) && whole.gpu_va >= target.gpu_va && !pbe[2]);
        pbe[2] = left;
        const uint64_t at = fakes[pds->handle - 1000u].background_object.gpu_va;
        for (unsigned k = 0; k < 17; k++)
            object[k] = word_at(at + 4u * k);
        for (unsigned k = 0; k < 16; k++)
            program[k] = word_at(0x20000000u + (uint64_t)(object[2] & 0xffffffu) * 16u + 4u * k);

        uint32_t builds = poulsback_frame_state_builds(w);
        begin_slot(w, pds, stream);
        CHECK(!poulsback_frame_end_copy(w, &copy, &to, &job));
        CHECK(!poulsback_frame_open(w));
        CHECK(poulsback_frame_state_builds(w) - builds <= !i);
        builds = poulsback_frame_state_builds(w);
        CHECK(job.raster_only && !job.ta_count && !job.continuation && !job.stream_bytes &&
              job.width == copy.width + left && job.height == copy.height);
        CHECK(job.bo_count == 6 && listed(&job, source.handle) && listed(&job, target.handle));
        for (unsigned k = 0; k < job.bo_count; k++)
            CHECK(job.bos[k].flags ==
                  (job.bos[k].handle == target.handle ? POULSBACK_SUBMIT_BO_WRITE : 0u));
        CHECK(job.raster_count == drawn.raster_count);
        for (unsigned k = 0; k < job.raster_count; k++) {
            const struct poulsback_submit_reg *r = &job.raster[k], *q = &drawn.raster[k];
            const bool depth = r->offset == 0xcb0 || (r->offset >= 0x484 && r->offset <= 0x490);
            CHECK(r->offset == q->offset && r->value == q->value);
            CHECK(depth ? !r->bo && !r->bo_offset : register_bo(&job, r) == register_bo(&drawn, q));
            CHECK(r->offset == 0xa5c || r->bo_offset == q->bo_offset);
        }
        /* the event's data names the target's words, which are the drawn frame's */
        words = (uint32_t *)(void *)(fake_handle(pds->handle)->bytes + 160);
        CHECK(!memcmp(words, pbe, sizeof(pbe)) && pbe[1] == to.gpu_va - left * 4u);
        CHECK(pbe[0] == (0x8000u | (pitch / 8u - 1u) << 16) &&
              pbe[3] == ((copy.height - 1u) << 12 | (left + copy.width - 1u)));
        for (unsigned k = 0; k < 17; k++)
            CHECK(k == 0 || k == 2 || word_at(at + 4u * k) == object[k]);
        for (unsigned k = 0; k < 16; k++)
            CHECK(word_at(0x20000000u + (uint64_t)(word_at(at + 8) & 0xffffffu) * 16u + 4u * k) ==
                  program[k]);

        /* within one buffer, from the pixels right before the target's: listed once, and the
         * source's are none of the box */
        struct poulsback_frame_copy bad = copy;
        bad.source = target.handle;
        if (boxes[i].x >= copy.width)
            bad.sample.words.word[2] = (uint32_t)to.gpu_va - copy.width * 4u;
        begin_slot(w, pds, stream);
        CHECK(!poulsback_frame_end_copy(w, &bad, &to, &job) && job.bo_count == 5 &&
              job.bos[4].handle == target.handle && job.bos[4].flags == POULSBACK_SUBMIT_BO_WRITE);
        CHECK(words[1] + words[2] * 4u == (uint32_t)to.gpu_va &&
              (words[3] & 0xfffu) - words[2] + 1u == copy.width);
        for (unsigned invalid = 0; invalid < 11; invalid++) {
            struct poulsback_frame_buffer b = to;
            bad = copy;
            if (invalid == 0)
                b.size = (uint64_t)pitch * (copy.height - 1u) + copy.width * 4u - 1u;
            else if (invalid == 1)
                b.gpu_va += 2;
            else if (invalid == 2)
                b.stride += 64;
            else if (invalid == 3)
                b.stride += 128;
            else if (invalid == 4)
                b.twiddled = true;
            else if (invalid == 5)
                b.format = POULSBACK_FRAME_TARGET_R5G6B5;
            else if (invalid == 6)
                bad.width = 0;
            else if (invalid == 7)
                bad.height = 2049;
            else if (invalid == 8)
                bad.source = 0;
            else if (invalid == 9)
                bad.width = 2049u - left;
            else
                b.handle = 0;
            begin_slot(w, pds, stream);
            CHECK(poulsback_frame_end_copy(w, &bad, &b, &job) == -EINVAL &&
                  !poulsback_frame_open(w));
        }
        begin_slot(w, pds, stream);
        CHECK(!prepared_draw_gpu(w, &s, &d));
        CHECK(poulsback_frame_end_copy(w, &copy, &to, &job) == -EINVAL);
        CHECK(poulsback_frame_end_copy(w, &copy, &to, &job) == -EINVAL); /* none is open */
        CHECK(poulsback_frame_state_builds(w) == builds);
    }
    fake_free(NULL, &depth);
    fake_free(NULL, &source);
    fake_free(NULL, &target);
}

/* The render maximum, 2048 pixels per axis (128 tiles), is one frame: both draws take it, the PBE
 * ends at pixel 2047 and its ten-bit line stride is at the top of the field (8192 bytes). 2049 on
 * either axis is refused by both, and the writer keeps no draw. */
static void render_maximum_frames(struct poulsback_frame_writer *w,
                                  const struct poulsback_frame_bo *pds,
                                  const struct poulsback_frame_bo *stream,
                                  const struct poulsback_frame_gpu_draw *draw)
{
    static const unsigned extent[][2] = {{2048, 2048}, {2048, 16}, {16, 2048},
                                         {2049, 16},   {16, 2049}, {2049, 2049}};
    static const uint32_t vertices[3][4] = {{0xbf000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0x3f000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0, 0x3f000000u, 0, 0x3f800000u}};
    const struct poulsback_frame_vertices in = {.count = 3, .clip = vertices[0]};
    for (unsigned c = 0; c < sizeof(extent) / sizeof(extent[0]); c++) {
        const unsigned width = extent[c][0], height = extent[c][1];
        const bool refused = width > 2048 || height > 2048;
        const uint32_t pitch = (width * 4u + 127u) & ~127u;
        struct poulsback_frame_bo target, depth;
        struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, (uint64_t)pitch * height, &target));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH,
                          poulsback_frame_depth_bytes(width, height), &depth));
        s.width = width;
        s.height = height;
        s.no_depth = true;
        for (unsigned cpu = 0; cpu < 2; cpu++) {
            const struct poulsback_frame_buffer color = {target.handle, pitch, target.gpu_va,
                                                         (uint64_t)pitch * height};
            const struct poulsback_frame_buffer z = {depth.handle, 0, depth.gpu_va, depth.size};
            struct poulsback_frame_job job;
            begin_slot(w, pds, stream);
            const int ret = cpu ? prepared_draw(w, &s, &in) : prepared_draw_gpu(w, &s, draw);
            if (refused) {
                CHECK(ret == -EOPNOTSUPP && !w->draw_count);
                poulsback_frame_abort(w);
                continue;
            }
            CHECK(!ret);
            CHECK(!poulsback_frame_end(w, &color, &z, &job));
            const uint32_t *pbe = pbe_words(pds, color.gpu_va);
            CHECK(pbe[0] == (0x8000u | (pitch / 8u - 1u) << 16) && pbe[1] == color.gpu_va &&
                  !pbe[2] && pbe[3] == ((height - 1u) << 12 | (width - 1u)));
            CHECK(job.width == width && job.height == height && listed(&job, target.handle));
        }
        fake_free(NULL, &depth);
        fake_free(NULL, &target);
    }
}

/* Each family has a fresh writer and fake address space. */
static void isolated_mip_frames(void)
{
    static const unsigned sides[] = {256, 512, 2048};
    static const uint32_t constants[] = {0, 0, 0x3f800000u};
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};

    for (unsigned i = 0; i <= sizeof(sides) / sizeof(sides[0]); i++) {
        struct poulsback_frame_writer *w;
        struct poulsback_frame_bo pds, stream, vbo, ibo;
        fake_reset();
        CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
        const struct poulsback_frame_gpu_program position = program(false, 252);
        const struct poulsback_frame_gpu_draw draw = {
            .program = &position,
            .element_count = 1,
            .element = {{vbo.handle, vbo.gpu_va, 4, 24}},
            .constants = constants,
            .constant_count = 3,
            .index_handle = ibo.handle,
            .index_address = ibo.gpu_va,
            .count = 3,
        };
        if (i < sizeof(sides) / sizeof(sides[0]))
            mip_chain_frame(w, &pds, &stream, &draw, sides[i]);
        else {
            clipped_stride_frames(w, &pds, &stream, &draw);
            packed_tail_frames(w, &pds, &stream, &draw);
            render_maximum_frames(w, &pds, &stream, &draw);
            copies_without_a_draw(w, &pds, &stream, &draw);
            copies_leave_the_rest(w, &pds, &stream);
        }
        poulsback_frame_writer_destroy(w);
    }
    fake_reset();
}

/* The complete estimate is checked before an append. The primitive stays
 * pure even when every individual budget is exhausted. */
static void room_boundaries(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                            const struct poulsback_frame_bo *stream,
                            const struct poulsback_frame_bo *vbo,
                            const struct poulsback_frame_bo *ibo,
                            const struct poulsback_frame_bo *target,
                            const struct poulsback_frame_bo *depth)
{
    /* objects without items at a frame object's charge of the TA window */
    struct poulsback_frame_space s = {.objects = TA_WINDOW / window_cpu_draw(&sgx535_frame_core)};
    begin_slot(w, pds, stream);
    struct poulsback_frame_writer before = *w;
    unsigned allocated = fake_count;
    CHECK(poulsback_frame_room(w, &s));
    s.objects++;
    CHECK(!poulsback_frame_room(w, &s));
    s.objects = POULSBACK_FRAME_MAX_DRAWS + 1u;
    CHECK(!poulsback_frame_room(w, &s));
    s.objects = 1;
    s.stream_bytes = POULSBACK_FRAME_VERTEX_BYTES;
    CHECK(poulsback_frame_room(w, &s));
    s.stream_bytes++;
    CHECK(!poulsback_frame_room(w, &s));
    const uint32_t constants[] = {0};
    const struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    /* draws of one BO each, a program of its own: draw I's is id 5000 + I */
    struct poulsback_frame_gpu_program large[5];
    struct poulsback_frame_gpu_draw large_draw[5];
    struct poulsback_frame_prepare items[6];
    for (unsigned i = 0; i < 5; ++i) {
        large[i] = (struct poulsback_frame_gpu_program){5000u + i, NULL, 4096, 0};
        large_draw[i] = (struct poulsback_frame_gpu_draw){
            .program = &large[i],
            .constants = constants,
            .constant_count = 1,
            .element_count = 2,
            .element = {{vbo->handle, vbo->gpu_va, 4, 16}, {vbo->handle, vbo->gpu_va, 4, 16}},
            .index_handle = vbo->handle,
            .index_address = vbo->gpu_va,
            .count = 3};
        items[1u + i] = (struct poulsback_frame_prepare){.shape = &solid, .gpu = &large_draw[i]};
    }
    s = (struct poulsback_frame_space){.objects = 1, .items = items + 1, .item_count = 1};
    s.anonymous_bos = POULSBACK_FRAME_EXTRA_BOS - 1u;
    CHECK(poulsback_frame_room(w, &s));
    s.anonymous_bos = POULSBACK_FRAME_EXTRA_BOS;
    CHECK(!poulsback_frame_room(w, &s));
    s.anonymous_bos = 0;
    /* the PDS area to its last byte before the background's */
    struct poulsback_frame_plan planned;
    CHECK(poulsback_frame_space_plan(w, &s, &planned));
    w->gpu_pds_bytes = POULSBACK_FRAME_PDS_BYTES - POULSBACK_FRAME_GPU_PDS -
                       BACKGROUND_PDS_RESERVE - planned.gpu_pds_bytes;
    CHECK(poulsback_frame_room(w, &s));
    w->gpu_pds_bytes++;
    CHECK(!poulsback_frame_room(w, &s));
    w->gpu_pds_bytes = 0;
    /* four whole-page programs fit (after the first chunk, one page, with the nop program), a
     * fifth does not */
    s.objects = s.item_count = 4;
    CHECK(poulsback_frame_room(w, &s));
    s.objects = s.item_count = 5;
    CHECK(!poulsback_frame_room(w, &s));
    s.objects = s.item_count = 1, large[0].instruction_count = 4097;
    CHECK(!poulsback_frame_room(w, &s));
    CHECK(!memcmp(w, &before, sizeof(before)) && fake_count == allocated);
    const struct poulsback_frame_gpu_program vs = program(false, 12345);
    const struct poulsback_frame_gpu_draw d = {.program = &vs,
                                               .constants = constants,
                                               .constant_count = 1,
                                               .element_count = 1,
                                               .element = {{vbo->handle, vbo->gpu_va, 4, 16}},
                                               .index_handle = ibo->handle,
                                               .index_address = ibo->gpu_va,
                                               .count = 3};
    const struct poulsback_frame_prepare item = {.shape = &solid, .gpu = &d};
    s = (struct poulsback_frame_space){.objects = 1, .items = &item, .item_count = 1};
    CHECK(poulsback_frame_room(w, &s));
    CHECK(!poulsback_frame_prepare(w, &s, &item, 1));
    CHECK(w->prepared && !w->draw_count && !w->vertex_bytes && !w->gpu_pds_bytes);
    /* a program that fits the first chunk (a page) beside the nop program, not beside the placed
     * one too, and four whole-page programs: five pages; after a recycle the first fits that
     * chunk */
    items[0] = item;
    large[0].instruction_count = 510;
    struct poulsback_frame_space crowded = {.objects = 6, .items = items, .item_count = 6};
    before = *w;
    allocated = fake_count;
    unsigned waits = idle_calls;
    CHECK(!poulsback_frame_room(w, &crowded));
    CHECK(poulsback_frame_prepare(w, &crowded, items, 6) == POULSBACK_PREPARE_NO_FIT);
    CHECK(!memcmp(w, &before, sizeof(before)) && allocated == fake_count && waits == idle_calls);
    CHECK(!poulsback_frame_draw_gpu(w, &solid, &d));
    struct poulsback_frame_job ready;
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target->handle, 256, target->gpu_va, target->size},
        &(struct poulsback_frame_buffer){depth->handle, 0, depth->gpu_va, depth->size}, &ready));
    CHECK(allocated == fake_count && waits == idle_calls); /* emit/end allocate nothing */
    CHECK(!w->open && w->prepared);
    crowded.items = items + 1, crowded.objects = crowded.item_count = 5;
    CHECK(poulsback_frame_room(w, &crowded)); /* next begin may recycle, not this closed frame */
    CHECK(allocated == fake_count && waits == idle_calls);
    /* The TA window, not a draw count, ends a frame: draws while the plan has room, the
     * last of them more than 1024 into one job; then the plan and the draw both refuse, the
     * frame as it was, and it ends as one SUBMIT whose stream stays below the GPU programs. */
    begin_slot(w, pds, stream);
    s = (struct poulsback_frame_space){.objects = 1, .items = &item, .item_count = 1};
    uint32_t n = 0;
    /* no preparation reserved this draw, though the caches hold its group and programs */
    CHECK(poulsback_frame_draw_gpu(w, &solid, &d) == -EOPNOTSUPP && !poulsback_frame_draws(w));
    /* a draw that the last preparation has no item for voids the items it has */
    const struct poulsback_frame_shape other = solid;
    CHECK(!prepare_gpu(w, &solid, &d));
    CHECK(poulsback_frame_draw_gpu(w, &other, &d) == -EOPNOTSUPP);
    CHECK(poulsback_frame_draw_gpu(w, &solid, &d) == -EOPNOTSUPP && !poulsback_frame_draws(w));
    while (poulsback_frame_room(w, &s)) {
        CHECK(!prepared_draw_gpu(w, &solid, &d));
        ++n;
    }
    CHECK(n == (TA_WINDOW - WINDOW_GPU_DRAW) / TA_GPU_ENTRY + 1u && n > 1024u &&
          n <= POULSBACK_FRAME_MAX_DRAWS && w->window_bytes == n * TA_GPU_ENTRY);
    CHECK(w->gpu_pds_bytes < POULSBACK_FRAME_PDS_BYTES - POULSBACK_FRAME_GPU_PDS -
                                 BACKGROUND_PDS_RESERVE - 1024u); /* not the PDS area */
    /* a draw prepared while the window had room */
    const uint32_t window_full = w->window_bytes;
    w->window_bytes = 0;
    CHECK(!prepare_gpu(w, &solid, &d));
    w->window_bytes = window_full;
    before = *w;
    CHECK(poulsback_frame_draw_gpu(w, &solid, &d) == -EOPNOTSUPP);
    CHECK(!memcmp(w, &before, sizeof(before)) && poulsback_frame_draws(w) == n);
    s = (struct poulsback_frame_space){.objects = 1};
    CHECK(!poulsback_frame_room(w, &s));
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target->handle, 256, target->gpu_va, target->size},
        &(struct poulsback_frame_buffer){depth->handle, 0, depth->gpu_va, depth->size}, &ready));
    const uint8_t *ta = ta_stream(&ready);
    CHECK(ta + TA_HEADER + n * TA_GPU_ENTRY + TA_TRAILER <= pds->map + POULSBACK_FRAME_GPU_PDS);
    CHECK(!memcmp(ta + TA_HEADER + n * TA_GPU_ENTRY, w->fs->words.end, TA_TRAILER));
    for (uint32_t i = 1; i < n; ++i)
        CHECK(!memcmp(ta + TA_HEADER + i * TA_GPU_ENTRY, ta + TA_HEADER, TA_STATE));
    void *cpu;
    uint64_t va;
    uint32_t handle;
    /* SELFCHECK: a planned draw whose actual use passes its plan (here stream the caller
     * did not declare) is refused, -EPROTO. */
    if (POULSBACK_SELFCHECK) {
        begin_slot(w, pds, stream);
        s = (struct poulsback_frame_space){.objects = 1, .items = &item, .item_count = 1};
        CHECK(!poulsback_frame_prepare(w, &s, &item, 1));
        CHECK(!poulsback_frame_stream(w, 4096, 16, &cpu, &va, &handle));
        CHECK(poulsback_frame_draw_gpu(w, &solid, &d) == -EPROTO && !poulsback_frame_draws(w));
        poulsback_frame_discard(w);
        s = (struct poulsback_frame_space){.objects = 1};
    }
    /* A merged run's list (gpu_draw, up to POULSBACK_FRAME_SEQUENCE indices) takes one entry of
     * the TA window, as a three-index draw does; its indices take the frame stream, which, not
     * the window, ends a batch of such lists. Each list takes 65,535 shorts plus its alignment.
     * The planner reserves three alignment bytes, so the last list no longer fits. */
    begin_slot(w, pds, stream);
    struct poulsback_frame_gpu_draw merged = d;
    merged.count = POULSBACK_FRAME_SEQUENCE - 1u;
    const struct poulsback_frame_prepare merged_item = {.shape = &solid, .gpu = &merged};
    const struct poulsback_frame_space lists = {.objects = 1,
                                                .items = &merged_item,
                                                .item_count = 1,
                                                .stream_bytes = 2u * merged.count + 3u};
    n = 0;
    while (poulsback_frame_room(w, &lists)) {
        CHECK(!poulsback_frame_stream(w, 2u * merged.count, 4, &cpu, &va, &handle));
        merged.index_handle = handle, merged.index_address = va;
        CHECK(!prepared_draw_gpu(w, &solid, &merged));
        ++n;
    }
    CHECK(n == POULSBACK_FRAME_VERTEX_BYTES / (2u * POULSBACK_FRAME_SEQUENCE) - 1u);
    CHECK(w->window_bytes == n * TA_GPU_ENTRY && poulsback_frame_draws(w) == n);
    before = *w;
    CHECK(poulsback_frame_prepare(w, &lists, &merged_item, 1) == POULSBACK_PREPARE_NO_FIT);
    CHECK(!memcmp(w, &before, sizeof(before)));
    poulsback_frame_discard(w);
    begin_slot(w, pds, stream);
    CHECK(!poulsback_frame_stream(w, POULSBACK_FRAME_VERTEX_BYTES - 16u, 16, &cpu, &va, &handle));
    s.stream_bytes = 16;
    CHECK(poulsback_frame_room(w, &s));
    s.stream_bytes = 17;
    CHECK(!poulsback_frame_room(w, &s));
    poulsback_frame_discard(w);
}

/* A state_build that fails after some of its BOs leaves none behind: the
 * retry (perhaps from another group with larger minimums) allocates a full
 * set, and destroy then frees every BO the writer allocated. */
static unsigned alloc_failures; /* writer allocations until one fails, 0: none */
static int failing_alloc(void *data, uint32_t bo_class, uint64_t bytes,
                         struct poulsback_frame_bo *out)
{
    if (alloc_failures && !--alloc_failures)
        return -ENOSPC;
    return fake_alloc(data, bo_class, bytes, out);
}
static void failed_state_build_frees(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, failing_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream;
    static const uint32_t vertices[3][4] = {{0xbf000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0x3f000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0, 0x3f000000u, 0, 0x3f800000u}};
    const struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    const struct poulsback_frame_prepare item = {.shape = &solid, .vertex_bytes = sizeof(vertices)};
    const struct poulsback_frame_space space = {.items = &item, .item_count = 1, .objects = 1};
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    begin_slot(w, &pds, &stream);
    const uint32_t owned = fake_count; /* the writer's index BO, the slot's */
    alloc_failures = 3;
    CHECK(poulsback_frame_prepare(w, &space, &item, 1) == -ENOSPC && fake_count == owned + 2u);
    CHECK(!fakes[owned].live && !fakes[owned + 1u].live);
    CHECK(!poulsback_frame_prepare(w, &space, &item, 1));
    poulsback_frame_abort(w);
    poulsback_frame_writer_destroy(w);
    for (uint32_t i = owned; i < fake_count; i++)
        CHECK(!fakes[i].live);
    checks++;
    printf("failed state_build: no BO left behind PASS\n");
}

/* Opens a frame of HEIGHT (X keys its band states by height), prepares one solid draw and aborts
 * the frame; the writer keeps that size's state. */
static void prepare_height(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                           const struct poulsback_frame_bo *stream, uint32_t height)
{
    static const uint32_t vertices[3][4] = {{0xbf000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0x3f000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0, 0x3f000000u, 0, 0x3f800000u}};
    struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    solid.height = height;
    const struct poulsback_frame_prepare item = {.shape = &solid, .vertex_bytes = sizeof(vertices)};
    const struct poulsback_frame_space space = {.items = &item, .item_count = 1, .objects = 1};
    begin_slot(w, pds, stream);
    CHECK(!poulsback_frame_prepare(w, &space, &item, 1));
    poulsback_frame_abort(w);
}
/* The states' CODE count is their live CODE BOs, less the slot's background code and the
 * writer's program chunks. */
static uint64_t state_code_live(const struct poulsback_frame_writer *w)
{
    uint64_t code = 0;
    for (uint32_t i = 0; i < fake_count; i++)
        if (fakes[i].live && fakes[i].bo_class == POULSBACK_BO_CLASS_CODE)
            code += fakes[i].size;
    for (uint32_t i = 0; i < w->program_chunks; i++)
        code -= w->program[i].size;
    return code - 4096u;
}
static struct state *state_of(const struct poulsback_frame_writer *w, uint32_t height)
{
    for (unsigned i = 0; i < STATES; i++)
        if (w->states[i] && w->states[i]->height == height)
            return w->states[i];
    return NULL;
}

/* A target size past STATES evicts the least recently used frame state without a
 * drain: closing its BOs waits for their own jobs in the kernel. The states'
 * CODE count matches their live CODE BOs and stays within STATE_CODE_BYTES. */
static void state_eviction_no_drain(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    const unsigned idles = idle_calls;
    prepare_height(w, &pds, &stream, 32);
    const uint32_t first_bo = state_of(w, 32)->bo[SGX535_FRAME_VERTEX_CODE].handle - 1000u;
    for (uint32_t height = 64; height <= 32u * (STATES + 1u); height += 32)
        prepare_height(w, &pds, &stream, height);
    CHECK(idle_calls == idles && !fakes[first_bo].live && !state_of(w, 32));
    const uint64_t code = state_code_live(w);
    CHECK(w->state_code == code && code && code <= STATE_CODE_BYTES);
    poulsback_frame_writer_destroy(w);
    checks++;
    printf("state eviction: no drain, the evicted state's BOs freed PASS\n");
}

/* The CODE bound evicts before STATES does: four states whose code arenas are filled to
 * ARENA_CHUNKS (synthetic chunks, counted as state_alloc counts them) pass STATE_CODE_BYTES, so a
 * fifth size's first CODE BO frees the least recently used one (by frame end, set here), and only
 * it. Re-preparing a cached state makes no BO. */
static void state_code_budget_evicts(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    for (uint32_t height = 32; height <= 128; height += 32) {
        prepare_height(w, &pds, &stream, height);
        struct state *fs = state_of(w, height);
        CHECK(fs);
        fs->last_use = height; /* as if its frame had ended, in height order */
        /* a code arena's first chunk is one page */
        for (unsigned which = SGX535_FRAME_VERTEX_CODE; which <= SGX535_FRAME_FRAGMENT_CODE;
             which++)
            CHECK(!fs->arena[which].count || fs->arena[which].bo[0].size == CODE_FIRST_CHUNK);
        CHECK(fs->arena[SGX535_FRAME_FRAGMENT_CODE].count);
        for (unsigned which = SGX535_FRAME_VERTEX_CODE; which <= SGX535_FRAME_FRAGMENT_CODE;
             which++)
            for (struct arena *a = &fs->arena[which]; a->count < ARENA_CHUNKS; a->count++) {
                CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE,
                                  code_chunk_bytes(a->count, ARENA_CODE_CHUNK), &a->bo[a->count]));
                w->state_code += a->bo[a->count].size;
            }
    }
    CHECK(w->state_code == state_code_live(w) && w->state_code > STATE_CODE_BYTES);
    const uint32_t made = fake_count;
    const uint32_t oldest = state_of(w, 64)->bo[SGX535_FRAME_VERTEX_CODE].handle - 1000u;
    prepare_height(w, &pds, &stream, 32); /* cached: no BO */
    CHECK(fake_count == made);
    state_of(w, 32)->last_use = 256; /* its frame ended last */
    const unsigned idles = idle_calls;
    prepare_height(w, &pds, &stream, 160);
    CHECK(idle_calls == idles && !fakes[oldest].live && !state_of(w, 64));
    CHECK(state_of(w, 32) && state_of(w, 96) && state_of(w, 128) && state_of(w, 160));
    CHECK(w->state_code == state_code_live(w) && w->state_code <= STATE_CODE_BYTES);
    poulsback_frame_writer_destroy(w);
    checks++;
    printf("state CODE bound: the least recently used state evicted, no drain PASS\n");
}

/* Prepare keeps the origin of a cache error: a failed wait while the full group cache is
 * emptied reports that wait's errno (not -ENOMEM or a capacity miss), an unusable shape
 * -EINVAL, and a full cache with a draw open the capacity miss. */
static void group_errors_keep_origin(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    const struct poulsback_frame_prepare item = {.shape = &solid, .vertex_bytes = 48};
    const struct poulsback_frame_space space = {.items = &item, .item_count = 1, .objects = 1};
    begin_slot(w, &pds, &stream);
    CHECK(!poulsback_frame_prepare(w, &space, &item, 1));
    poulsback_frame_abort(w);
    /* the state's group cache filled with groups no shape matches */
    struct state *fs = w->states[0];
    CHECK(fs && fs->group_count == 1);
    for (uint32_t i = fs->group_count; i < GROUPS; i++) {
        fs->groups[i] = calloc(1, sizeof(*fs->groups[i]));
        CHECK(fs->groups[i]);
    }
    fs->group_count = GROUPS;
    struct poulsback_frame_shape other = shape(POULSBACK_FRAME_SOLID);
    other.colour[0] ^= 1u; /* another group */
    const struct poulsback_frame_prepare next = {.shape = &other, .vertex_bytes = 48};
    const struct poulsback_frame_space nspace = {.items = &next, .item_count = 1, .objects = 1};
    begin_slot(w, &pds, &stream);
    idle_error = -EIO;
    CHECK(poulsback_frame_prepare(w, &nspace, &next, 1) == -EIO);
    CHECK(fs->group_count == GROUPS && !w->prepared);
    idle_error = 0;
    CHECK(!poulsback_frame_prepare(w, &nspace, &next, 1) && fs->group_count == 1);
    /* a draw open or the frame prepared: the emptying is not allowed, a capacity miss */
    for (uint32_t i = fs->group_count; i < GROUPS; i++) {
        fs->groups[i] = calloc(1, sizeof(*fs->groups[i]));
        CHECK(fs->groups[i]);
    }
    fs->group_count = GROUPS;
    CHECK(poulsback_frame_prepare(w, &space, &item, 1) == POULSBACK_PREPARE_NO_FIT);
    poulsback_frame_abort(w);
    poulsback_frame_writer_destroy(w);
    checks++;
    printf("group cache errors: an idle failure and a full cache keep their origin PASS\n");
}

/* One typed reservation covers an own-ISP CPU helper and a GPU draw with
 * fragment constants. Submitted/cached bytes are never
 * patched: only this fixture's idle slot stream/PDS may change during emit. */
/* Region frames of one size, each in a colour of its own, past the shapes that a frame state holds:
 * the region's state starts afresh, without a wait of its own, and the frame is a region still
 * whose job names no BO of the old state. The window's state, full at the same frame, is emptied
 * after the one wait. */
static void region_state_starts_afresh(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream, colour, depth;
    struct poulsback_frame_job job;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 1024u * 256u, &colour));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 1024u * 256u, &depth));
    const struct poulsback_frame_buffer region = {colour.handle,       1024,
                                                  colour.gpu_va,       colour.size,
                                                  .region_width = 128, .region_height = 64},
                                        zs = {depth.handle, 0, depth.gpu_va, depth.size};
    static const float corner[3][4] = {{-1, 1, .5f, 1}, {-.5f, 1, .5f, 1}, {-1, .5f, .5f, 1}};
    uint32_t words[3][4];
    memcpy(words, corner, sizeof(words));
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    const unsigned idles = idle_calls;
    for (uint32_t k = 0; k <= GROUPS; k++) {
        const uint32_t colours[4] = {k, 0, 0, 0x3f800000u};
        struct poulsback_frame_shape s = sized(POULSBACK_FRAME_SOLID, 256, 256);
        memcpy(s.colour, colours, sizeof(s.colour));
        begin_slot(w, &pds, &stream);
        CHECK(!prepared_draw(w, &s,
                             &(struct poulsback_frame_vertices){.count = 3, .clip = words[0]}));
        CHECK(!poulsback_frame_end(w, &region, &zs, &job));
        CHECK(job.width == 128 && job.height == 64);
        const struct state *fs = state_of(w, 64);
        CHECK(fs && fs == w->fs && fs->group_count == (k < GROUPS ? k + 1u : 1u));
        CHECK(!memcmp(fs->groups[fs->group_count - 1u]->shape.colour, colours, sizeof(colours)));
        CHECK(idle_calls == idles + (k == GROUPS));
        for (uint32_t i = 0; i < job.bo_count; i++)
            CHECK(fakes[job.bos[i].handle - 1000u].live);
    }
    CHECK(w->state_code == state_code_live(w));
    const uint32_t others = 6; /* the four above and the slot's background's two */
    poulsback_frame_writer_destroy(w);
    uint32_t live = 0;
    for (uint32_t i = 0; i < fake_count; i++)
        live += fakes[i].live;
    CHECK(live == others);
    checks++;
    printf("region frames past a state's shapes: a fresh state, no BO left behind PASS\n");
}

static void prepared_mixed_frame(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream, vbo, ibo, target, depth;
    struct poulsback_frame_job job;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 64u * 256u, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 64u * 256u, &depth));
    const struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    const struct poulsback_frame_shape smooth = shape(POULSBACK_FRAME_SMOOTH);
    const struct poulsback_frame_gpu_program vs = program(true, 0xf401);
    static const uint32_t fs_words[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    const uint32_t fs_constants[3] = {0, 0x3f800000u, 0x3e800000u};
    const uint32_t vs_constants[5] = {0, 0, 0x3f800000u, 0x3f400000u, 0x12345678u};
    const struct poulsback_frame_fragment fs = {(UINT64_C(1) << 63) | 0xf401u,
                                                fs_words,
                                                2,
                                                2,
                                                2,
                                                4,
                                                1,
                                                {0x09d0a00fu},
                                                fs_constants,
                                                3,
                                                .per_instance = 1};
    const uint16_t indices[3] = {0, 1, 2};
    memcpy(ibo.map, indices, sizeof(indices));
    const struct poulsback_frame_gpu_draw gpu = {
        .program = &vs,
        .fragment = &fs,
        .constants = vs_constants,
        .constant_count = 5,
        .element_count = 2,
        .element = {{vbo.handle, vbo.gpu_va, 4, 32}, {vbo.handle, vbo.gpu_va + 16u, 4, 32}},
        .index_handle = ibo.handle,
        .index_address = ibo.gpu_va,
        .count = 3,
        .color = true};
    static const uint32_t vertices[3][4] = {{0xbf000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0x3f000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0, 0x3f000000u, 0, 0x3f800000u}};
    static const uint32_t isp[6] = {0x01f00307u, 0, 0x0e02ffffu};
    const struct poulsback_frame_vertices helper = {
        .count = 3, .clip = vertices[0], .isp_groups = 7, .isp = isp};
    const struct poulsback_frame_prepare items[2] = {
        {.shape = &solid, .vertex_bytes = sizeof(vertices), .isp_groups = 7},
        {.shape = &smooth, .gpu = &gpu}};
    const struct poulsback_frame_space space = {.items = items, .item_count = 2, .objects = 2};
    uint8_t *pds_before = malloc((size_t)pds.size), *stream_before = malloc((size_t)stream.size);
    uint8_t *cache[FAKES] = {0};
    CHECK(pds_before && stream_before);
    memset(pds.map, 0x5a, (size_t)pds.size);
    memset(stream.map, 0xa5, (size_t)stream.size);
    memcpy(pds_before, pds.map, (size_t)pds.size);
    memcpy(stream_before, stream.map, (size_t)stream.size);
    begin_slot(w, &pds, &stream);
    CHECK(poulsback_frame_room(w, &space));
    CHECK(!poulsback_frame_prepare(w, &space, items, 2));
    CHECK(w->prepared && w->fs && !w->draw_count && !w->vertex_bytes && !w->gpu_pds_bytes);
    CHECK(!memcmp(pds_before, pds.map, (size_t)pds.size) &&
          !memcmp(stream_before, stream.map, (size_t)stream.size));
    const unsigned allocated = fake_count, waits = idle_calls;
    for (unsigned i = 0; i < allocated; ++i)
        if (fakes[i].live && fakes[i].handle != pds.handle &&
            fakes[i].handle != w->background_code.handle &&
            (fakes[i].bo_class == POULSBACK_BO_CLASS_CODE ||
             fakes[i].bo_class == POULSBACK_BO_CLASS_PDS)) {
            cache[i] = malloc((size_t)fakes[i].size);
            CHECK(cache[i]);
            memcpy(cache[i], fakes[i].bytes, (size_t)fakes[i].size);
        }
    CHECK(!poulsback_frame_draw(w, &solid, &helper));
    CHECK(!poulsback_frame_draw_gpu(w, &smooth, &gpu));
    CHECK(w->prepared && w->draw_count == 2);
    const uint32_t draw_end = POULSBACK_FRAME_GPU_PDS + w->gpu_pds_bytes;
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
    CHECK(fake_count == allocated && idle_calls == waits);
    for (unsigned i = 0; i < allocated; ++i)
        if (cache[i]) {
            CHECK(fakes[i].live && !memcmp(cache[i], fakes[i].bytes, (size_t)fakes[i].size));
            free(cache[i]);
        }
    uint32_t own[9], draw[13];
    const uint8_t *ta = ta_stream(&job) + TA_HEADER;
    memcpy(own, ta, sizeof(own));
    memcpy(draw, ta + sizeof(own), sizeof(draw));
    check_isp_state(own + 2, 7, isp);
    check_pixel(draw + 2, &fs);
    check_secondary(draw + 4, vs_constants, 5);
    check_indexlist(draw + 8, 3, gpu.index_address, 0, gpu.element, 2, &vs, 8);
    CHECK(listed(&job, vbo.handle) && listed(&job, ibo.handle) && listed(&job, stream.handle));
    const uint64_t primary =
        SGX535_FRAME_PDS_EXEC_BASE +
        ((uint64_t)(word_at(w->background_object.gpu_va + 8u) & 0xffffffu) << 4);
    CHECK(primary >= pds.gpu_va + draw_end && primary + 68u <= pds.gpu_va + pds.size);
    const uint32_t bg_at = (uint32_t)(primary - pds.gpu_va), pds_end = bg_at + 68u;
    CHECK(pds_end < pds.size && w->vertex_bytes < stream.size);
    CHECK(!memcmp(pds_before + draw_end, (uint8_t *)pds.map + draw_end, bg_at - draw_end));
    CHECK(!memcmp(pds_before + bg_at + 56u, (uint8_t *)pds.map + bg_at + 56u, 8));
    CHECK(!memcmp(pds_before + pds_end, (uint8_t *)pds.map + pds_end, (size_t)pds.size - pds_end));
    CHECK(!memcmp(stream_before + w->vertex_bytes, (uint8_t *)stream.map + w->vertex_bytes,
                  (size_t)stream.size - w->vertex_bytes));
    free(pds_before);
    free(stream_before);
    /* The TA window's edge with frame objects and GPU draws mixed: helper + draw operations
     * (charged 100 + 60, taking 100 + 52) while the plan takes them; then helpers alone by
     * the draw path until one no longer fits, refused (-EOPNOTSUPP) with the frame as it was,
     * as is a GPU draw; the frame then ends with its stream below the GPU programs, its event
     * after the packed helper sections. */
    begin_slot(w, &pds, &stream);
    uint32_t pairs = 0, helpers = 0;
    while (poulsback_frame_room(w, &space)) {
        CHECK(!poulsback_frame_prepare(w, &space, items, 2));
        CHECK(!poulsback_frame_draw(w, &solid, &helper));
        CHECK(!poulsback_frame_draw_gpu(w, &smooth, &gpu));
        ++pairs;
    }
    CHECK(pairs == (TA_WINDOW - window_cpu_draw(w->core) - WINDOW_GPU_DRAW) / 152u + 1u &&
          w->window_bytes == pairs * 152u);
    helpers = pairs;
    while (w->window_bytes <= TA_WINDOW - window_cpu_draw(w->core)) {
        CHECK(!prepared_draw(w, &solid, &helper));
        ++helpers;
    }
    CHECK(helpers > pairs && TA_WINDOW - w->window_bytes < window_cpu_draw(w->core));
    struct poulsback_frame_writer *edge = malloc(sizeof(*edge));
    CHECK(edge);
    /* both draws prepared while the window had room */
    const uint32_t window_full = w->window_bytes;
    w->window_bytes = 0;
    CHECK(!poulsback_frame_prepare(w, &space, items, 2));
    w->window_bytes = window_full;
    memcpy(edge, w, sizeof(*edge));
    CHECK(poulsback_frame_draw(w, &solid, &helper) == -EOPNOTSUPP);
    CHECK(!memcmp(edge, w, sizeof(*edge)));
    if (TA_WINDOW - w->window_bytes < WINDOW_GPU_DRAW) {
        CHECK(poulsback_frame_draw_gpu(w, &smooth, &gpu) == -EOPNOTSUPP);
        CHECK(!memcmp(edge, w, sizeof(*edge)));
    }
    free(edge);
    CHECK(!poulsback_frame_room(w, &(struct poulsback_frame_space){.objects = 1}));
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
    const uint32_t ta_at = (uint32_t)(ta_stream(&job) - pds.map);
    CHECK(event_at(&job) == helpers * VERTEX_PDS_DRAW &&
          ta_at >= helpers * VERTEX_PDS_DRAW + EVENT_BYTES + PBE_BYTES);
    CHECK(ta_at + TA_HEADER + w->window_bytes - helpers * VERTEX_PDS_DRAW + TA_TRAILER <=
          POULSBACK_FRAME_GPU_PDS);
    CHECK(!memcmp(ta_stream(&job) + TA_HEADER + w->window_bytes - helpers * VERTEX_PDS_DRAW,
                  w->fs->words.end, TA_TRAILER));
    poulsback_frame_writer_destroy(w);
    fake_reset();
    puts(
        "mixed helper/F32/FS constants: prepared emit/end BOalloc0 idle0; cached bytes and slot tails PASS");
}

/* A vertex program's texture images are BOs of the job: the TA reads them, so SUBMIT must list
 * them (the kernel orders the job after their writers and holds them until it ends) once each,
 * even when one is a BO the draw lists already. A list over the draw's room is refused whole, and
 * a frame whose BO list is full refuses the draw (-EOPNOTSUPP, as any full frame), in the plan and in the draw, with the
 * frame as it was. */
static void vertex_texture_bos(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream, vbo, ibo, tex_a, tex_b, target, depth;
    struct poulsback_frame_job job;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &tex_a));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &tex_b));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 64u * 256u, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 64u * 256u, &depth));
    const struct poulsback_frame_shape smooth = shape(POULSBACK_FRAME_SMOOTH);
    const struct poulsback_frame_gpu_program vs = program(true, 0xf402);
    static const uint32_t fs_words[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    const uint32_t fs_constants[3] = {0, 0x3f800000u, 0x3e800000u};
    const uint32_t vs_constants[5] = {0, 0, 0x3f800000u, 0x3f400000u, 0x12345678u};
    const struct poulsback_frame_fragment fs = {(UINT64_C(1) << 63) | 0xf402u,
                                                fs_words,
                                                2,
                                                2,
                                                0,
                                                4,
                                                1,
                                                {0x09d0a00fu},
                                                fs_constants,
                                                3,
                                                .per_instance = 1};
    const uint16_t indices[3] = {0, 1, 2};
    memcpy(ibo.map, indices, sizeof(indices));
    struct poulsback_frame_gpu_draw gpu = {.program = &vs,
                                           .fragment = &fs,
                                           .constants = vs_constants,
                                           .constant_count = 5,
                                           .element_count = 1,
                                           .element = {{vbo.handle, vbo.gpu_va, 4, 32}},
                                           .index_handle = ibo.handle,
                                           .index_address = ibo.gpu_va,
                                           .count = 3,
                                           .color = true,
                                           .texture_bo_count = 3,
                                           .texture_bo = {tex_a.handle, vbo.handle, tex_b.handle}};
    const struct poulsback_frame_prepare items[1] = {{.shape = &smooth, .gpu = &gpu}};
    const struct poulsback_frame_space space = {.items = items, .item_count = 1, .objects = 1};
    uint32_t seen[8] = {0};

    /* listed once each: the textures, the vertex BO it shares, the index BO */
    begin_slot(w, &pds, &stream);
    CHECK(poulsback_frame_room(w, &space));
    CHECK(!prepared_draw_gpu(w, &smooth, &gpu) && poulsback_frame_draws(w) == 1);
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
    for (uint32_t i = 0; i < job.bo_count; i++) {
        const uint32_t h = job.bos[i].handle;
        seen[0] += h == tex_a.handle, seen[1] += h == tex_b.handle, seen[2] += h == vbo.handle;
        seen[3] += h == ibo.handle;
    }
    /* its TA samples them: SUBMIT without TA_NO_TEXTURES */
    CHECK(seen[0] == 1 && seen[1] == 1 && seen[2] == 1 && seen[3] == 1 && job.ta_samples);

    /* the draw without them lists neither */
    begin_slot(w, &pds, &stream);
    gpu.texture_bo_count = 0;
    CHECK(!prepared_draw_gpu(w, &smooth, &gpu));
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
    CHECK(!listed(&job, tex_a.handle) && !listed(&job, tex_b.handle) && listed(&job, vbo.handle) &&
          !job.ta_samples);

    /* a fragment program with a texture on every unit: each is in the job's list */
    {
        struct poulsback_frame_fragment many = fs;
        struct poulsback_frame_gpu_draw draw = gpu;
        many.texture_bo_count = POULSBACK_FRAME_FRAGMENT_TEXTURES;
        for (uint32_t i = 0; i < POULSBACK_FRAME_FRAGMENT_TEXTURES; i++)
            many.texture_bo[i] = 0x9000u + i;
        draw.fragment = &many;
        begin_slot(w, &pds, &stream);
        CHECK(!prepared_draw_gpu(w, &smooth, &draw));
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
        for (uint32_t i = 0; i < POULSBACK_FRAME_FRAGMENT_TEXTURES; i++)
            CHECK(listed(&job, 0x9000u + i));
    }

    /* a texturing draw refused after its texture BOs are listed (no index BO): the frame as it
     * was, its TA without samples */
    begin_slot(w, &pds, &stream);
    CHECK(!prepared_draw_gpu(w, &smooth, &gpu));
    gpu.texture_bo_count = 2;
    gpu.texture_bo[0] = tex_a.handle, gpu.texture_bo[1] = tex_b.handle;
    gpu.index_handle = 0;
    CHECK(prepared_draw_gpu(w, &smooth, &gpu) == -EINVAL && poulsback_frame_draws(w) == 1);
    gpu.index_handle = ibo.handle;
    gpu.texture_bo_count = 0;
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
    CHECK(!listed(&job, tex_a.handle) && !listed(&job, tex_b.handle) && !job.ta_samples);

    /* a program that samples units and a draw that lists none of their BOs: refused, the frame
     * as it was; with a BO it is drawn */
    begin_slot(w, &pds, &stream);
    {
        struct poulsback_frame_gpu_program sampling = vs;
        struct poulsback_frame_gpu_draw bare = gpu;
        sampling.samplers = 1u << 5;
        bare.program = &sampling;
        bare.texture_bo_count = 0;
        CHECK(prepared_draw_gpu(w, &smooth, &bare) == -EINVAL && !poulsback_frame_draws(w) &&
              !w->extra_count);
        bare.texture_bo_count = 1;
        bare.texture_bo[0] = tex_a.handle;
        CHECK(!prepared_draw_gpu(w, &smooth, &bare) && poulsback_frame_draws(w) == 1);
        poulsback_frame_discard(w);
    }
    /* more than a draw's room: refused, the frame, prepared for the draw without, as it was */
    CHECK(!prepare_gpu(w, &smooth, &gpu));
    gpu.texture_bo_count = POULSBACK_FRAME_VERTEX_TEXTURES + 1u;
    CHECK(!poulsback_frame_room(w, &space));
    CHECK(poulsback_frame_draw_gpu(w, &smooth, &gpu) == -EINVAL && !poulsback_frame_draws(w) &&
          !w->extra_count);

    /* a BO list with two places left: the elements and the index take them, and a texture the
     * list holds already costs none; a second texture does not fit */
    for (uint32_t i = 0; i + 3u < POULSBACK_FRAME_EXTRA_BOS; i++)
        w->extra[w->extra_count++] = 0x7000u + i;
    w->extra[w->extra_count++] = tex_a.handle;
    CHECK(w->extra_count == POULSBACK_FRAME_EXTRA_BOS - 2u);
    gpu.texture_bo_count = 2;
    gpu.texture_bo[0] = tex_a.handle, gpu.texture_bo[1] = tex_b.handle;
    CHECK(!poulsback_frame_room(w, &space));
    CHECK(poulsback_frame_draw_gpu(w, &smooth, &gpu) == -EOPNOTSUPP && !poulsback_frame_draws(w) &&
          w->extra_count == POULSBACK_FRAME_EXTRA_BOS - 2u && !w->gpu_pds_bytes &&
          !w->vertex_bytes);
    gpu.texture_bo_count = 1;
    CHECK(poulsback_frame_room(w, &space));
    CHECK(!prepared_draw_gpu(w, &smooth, &gpu) && poulsback_frame_draws(w) == 1 &&
          w->extra_count == POULSBACK_FRAME_EXTRA_BOS);
    poulsback_frame_discard(w);
    poulsback_frame_writer_destroy(w);
    fake_reset();
    puts("vertex texture BOs: listed once each in SUBMIT, TA samples (none after a refused draw), "
         "over-room refused, full list "
         "refused PASS");
}

/* Rows of 16 words or fewer and a CPU draw's own state: every byte of the frame
 * and each row's planned charges. */
static uint32_t digest_bytes(uint32_t h, const void *bytes, size_t n)
{
    const uint8_t *p = bytes;
    for (size_t i = 0; i < n; ++i)
        h = (h ^ p[i]) * 16777619u;
    return h;
}
static void unsplit_rows_digest(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream, vbo, ibo, target, depth;
    struct poulsback_frame_job job;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 64u * 256u, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 64u * 256u, &depth));
    const struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    const struct poulsback_frame_shape smooth = shape(POULSBACK_FRAME_SMOOTH);
    const struct poulsback_frame_gpu_program vs = program(true, 0xf601);
    static const uint32_t fs_words[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    static const uint32_t range[6] = {0x41800000u, 0x41800000u, 0x41800000u,
                                      0xc1800000u, 0x3f400000u, 0x3e800000u};
    const uint32_t fs_constants[3] = {0, 0x3f800000u, 0x3e800000u};
    const uint32_t vs_constants[5] = {0, 0, 0x3f800000u, 0x3f400000u, 0x12345678u};
    static const uint32_t rows[6][3] = {/* ISP groups, viewport, outputs */
                                        {0, 0, 0}, {7, 0, 0},    {0x3f, 1, 0},
                                        {7, 1, 1}, {0x3f, 0, 1}, {3, 0, 1}};
    struct poulsback_frame_fragment f[6];
    struct poulsback_frame_gpu_draw d[6];
    struct poulsback_frame_prepare items[8];
    static const uint32_t vertices[3][4] = {{0xbf000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0x3f000000u, 0xbf000000u, 0, 0x3f800000u},
                                            {0, 0x3f000000u, 0, 0x3f800000u}};
    static const uint32_t isp[6] = {0x01f00307u, 0, 0x0e02ffffu};
    const struct poulsback_frame_vertices helper = {
        .count = 3, .clip = vertices[0], .isp_groups = 7, .isp = isp};
    uint32_t h = 2166136261u;
    begin_slot(w, &pds, &stream);
    for (unsigned i = 0; i < 6; ++i) {
        f[i] = (struct poulsback_frame_fragment){(UINT64_C(1) << 63) | 0xf601u,
                                                 fs_words,
                                                 2,
                                                 2,
                                                 0,
                                                 4,
                                                 1,
                                                 {0x09d0a00fu},
                                                 fs_constants,
                                                 3,
                                                 .per_instance = 1};
        f[i].isp_groups = rows[i][0];
        for (unsigned k = 0; k < 6; ++k)
            f[i].isp[k] = 0x0bd00b00u + k;
        f[i].has_viewport = rows[i][1] != 0;
        if (rows[i][1])
            memcpy(f[i].viewport, range, sizeof(range));
        d[i] = (struct poulsback_frame_gpu_draw){
            .program = &vs,
            .fragment = &f[i],
            .constants = vs_constants,
            .constant_count = 5,
            .element_count = 2,
            .element = {{vbo.handle, vbo.gpu_va, 4, 32}, {vbo.handle, vbo.gpu_va + 16u, 4, 32}},
            .index_handle = ibo.handle,
            .index_address = ibo.gpu_va,
            .count = 3,
            .color = true,
            .tc_count = rows[i][2],
            .tc = {4}};
        items[i] = (struct poulsback_frame_prepare){.shape = &smooth, .gpu = &d[i]};
        struct poulsback_frame_plan planned;
        const struct poulsback_frame_space one = {
            .items = &items[i], .item_count = 1, .objects = 1};
        CHECK(poulsback_frame_space_plan(w, &one, &planned));
        h = digest_bytes(h, &planned.stream_bytes, sizeof(planned.stream_bytes));
        h = digest_bytes(h, &planned.gpu_pds_bytes, sizeof(planned.gpu_pds_bytes));
    }
    items[6] = (struct poulsback_frame_prepare){.shape = &smooth, .gpu = &d[3]};
    items[7] = (struct poulsback_frame_prepare){
        .shape = &solid, .vertex_bytes = sizeof(vertices), .isp_groups = 7};
    const struct poulsback_frame_space space = {.items = items, .item_count = 8, .objects = 8};
    CHECK(!poulsback_frame_prepare(w, &space, items, 8));
    for (unsigned i = 0; i < 7; ++i)
        CHECK(!poulsback_frame_draw_gpu(w, &smooth, &d[i < 6 ? i : 3]));
    CHECK(!poulsback_frame_draw(w, &solid, &helper));
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
    h = digest_bytes(h, pds.map, (size_t)pds.size);
    h = digest_bytes(h, stream.map, (size_t)stream.size);
    for (uint32_t i = 0; i < w->program_chunks; ++i)
        h = digest_bytes(h, w->program[i].map, (size_t)w->program[i].size);
    printf("unsplit rows digest %08x, %u stream, %u PDS\n", h, w->vertex_bytes, w->gpu_pds_bytes);
    poulsback_frame_writer_destroy(w);
    fake_reset();
}

/* A draw whose record would hold 19 words: two state tasks, delivered exactly
 * and in EMGD's order, through reuse, a full frame, the reservation and a
 * refusal between them. */
/* Large fragment-sized programs retain their bytes, alignment and valid
 * PDS entries when they must move to a fresh 32 KiB chunk: the small one fills
 * the first chunk (a page), the first long one goes to a page of its own and
 * the second, which no longer fits beside it, to the next. */
static void long_program_placement(void)
{
    enum { LONG_INSTRUCTIONS = 2047 + 32 };
    static uint32_t first[2u * LONG_INSTRUCTIONS], second[2u * LONG_INSTRUCTIONS];
    static const uint32_t small[2] = {0x12345678u, 0x87654321u};
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    static const uint32_t constants[1];
    const struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    struct poulsback_frame_gpu_program program[3];
    struct poulsback_frame_gpu_draw d[3];
    struct poulsback_frame_prepare items[3];
    struct poulsback_frame_space s = {.items = items, .item_count = 3, .objects = 3};
    struct poulsback_frame_plan planned;
    for (unsigned i = 0; i < 3; i++) {
        d[i] = (struct poulsback_frame_gpu_draw){.program = &program[i],
                                                 .constants = constants,
                                                 .constant_count = 1,
                                                 .element_count = 1,
                                                 .element = {{.dwords = 4, .stride = 16}},
                                                 .count = 3};
        items[i] = (struct poulsback_frame_prepare){.shape = &solid, .gpu = &d[i]};
    }
    fake_reset();
    for (unsigned i = 0; i < 2u * LONG_INSTRUCTIONS; i++)
        first[i] = 0x12340000u ^ i, second[i] = 0xabcd0000u ^ i;
    program[0] = (struct poulsback_frame_gpu_program){9101, small, 1, 0};
    program[1] = (struct poulsback_frame_gpu_program){9102, first, LONG_INSTRUCTIONS, 0};
    program[2] = (struct poulsback_frame_gpu_program){9103, second, LONG_INSTRUCTIONS, 0};
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(poulsback_frame_space_plan(w, &s, &planned));
    CHECK(!poulsback_frame_programs_prepare(w, &planned));
    /* the nop program first, then the draws' */
    CHECK(w->program_chunks == 3 && w->places == 4 && w->place[0].id == NOP_END_ID &&
          w->program[0].size == CODE_FIRST_CHUNK && w->program[1].size == PROGRAM_CHUNK &&
          w->program[2].size == PROGRAM_CHUNK);
    for (unsigned i = 1; i < 3; i++) {
        const struct program_place *p = &w->place[1u + i];
        const struct poulsback_frame_bo *bo = &w->program[p->chunk];
        struct sgx535_pds_use_link_projection link;
        struct sgx535_pixel_pds pixel;
        CHECK(p->id == 9101u + i && p->chunk == i && !p->offset);
        CHECK(!memcmp(bo->map + p->offset, i == 1 ? first : second, sizeof(first)));
        CHECK(sgx535_pds_use_link_project(
                  &(struct sgx535_use_code_bank_input){(uint32_t)bo->gpu_va, (uint32_t)bo->size,
                                                       (uint32_t)bo->gpu_va + p->offset, 4, 1},
                  &link) == SGX535_PDS_USE_LINK_OK);
        CHECK(sgx535_pixel_pds_build(
            &(struct sgx535_pixel_pds_request){.link = link.address_fields, .phase2 = 2048},
            &pixel));
    }
    /* two programs of more than a page that share a whole page: the second at a non-zero offset
     * there, its link still within that page */
    enum { MID_INSTRUCTIONS = 1024 };
    poulsback_frame_writer_destroy(w);
    fake_reset();
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    s.objects = s.item_count = 2;
    program[0] = (struct poulsback_frame_gpu_program){9201, first, MID_INSTRUCTIONS, 0};
    program[1] = (struct poulsback_frame_gpu_program){9202, second, MID_INSTRUCTIONS, 0};
    CHECK(poulsback_frame_space_plan(w, &s, &planned));
    CHECK(!poulsback_frame_programs_prepare(w, &planned));
    const struct program_place *mid = &w->place[w->places - 1u];
    const struct poulsback_frame_bo *page = &w->program[mid->chunk];
    struct sgx535_pds_use_link_projection mid_link;
    CHECK(mid->id == 9202u && mid->chunk && mid->offset == MID_INSTRUCTIONS * 8u &&
          page->size == PROGRAM_CHUNK &&
          !memcmp(page->map + mid->offset, second, MID_INSTRUCTIONS * 8u));
    CHECK(sgx535_pds_use_link_project(
              &(struct sgx535_use_code_bank_input){(uint32_t)page->gpu_va, (uint32_t)page->size,
                                                   (uint32_t)page->gpu_va + mid->offset, 4, 1},
              &mid_link) == SGX535_PDS_USE_LINK_OK);
    poulsback_frame_writer_destroy(w);
    fake_reset();
}

static void split_record_frames(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream, vbo, ibo, target, depth;
    struct poulsback_frame_job job;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 64u * 256u, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 64u * 256u, &depth));
    const struct poulsback_frame_buffer colour = {target.handle, 256, target.gpu_va, target.size};
    const struct poulsback_frame_buffer zs = {depth.handle, 0, depth.gpu_va, depth.size};
    const struct poulsback_frame_shape smooth = shape(POULSBACK_FRAME_SMOOTH);
    const struct poulsback_frame_gpu_program vs = program(true, 0xf602);
    static const uint32_t fs_words[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    static const uint32_t range[6] = {0x41800000u, 0x41800000u, 0x41800000u,
                                      0xc1800000u, 0x3f400000u, 0x3e800000u};
    static const uint32_t selects[2] = {0x08001000u, 7u}; /* one vec4 coordinate */
    const uint32_t fs_constants[3] = {0, 0x3f800000u, 0x3e800000u};
    const uint32_t vs_constants[5] = {0, 0, 0x3f800000u, 0x3f400000u, 0x12345678u};
    struct poulsback_frame_fragment two = {(UINT64_C(1) << 63) | 0xf602u,
                                           fs_words,
                                           2,
                                           2,
                                           0,
                                           4,
                                           1,
                                           {0x09d0a00fu},
                                           fs_constants,
                                           3,
                                           .per_instance = 1};
    two.isp_groups = 0x3f;
    two.isp[0] = 0x0bd00b22u, two.isp[1] = 0xf0u, two.isp[2] = 0x0e92ffffu;
    two.isp[3] = 0x0bd00b11u, two.isp[4] = 0x0fu, two.isp[5] = 0x0e02ffffu;
    two.has_viewport = true;
    memcpy(two.viewport, range, sizeof(range));
    struct poulsback_frame_fragment sixteen = two, plain = two, other[6];
    sixteen.isp_groups = 7;
    plain.isp_groups = 7, plain.has_viewport = false;
    struct poulsback_frame_gpu_draw d = {
        .program = &vs,
        .fragment = &two,
        .constants = vs_constants,
        .constant_count = 5,
        .element_count = 2,
        .element = {{vbo.handle, vbo.gpu_va, 4, 32}, {vbo.handle, vbo.gpu_va + 16u, 4, 32}},
        .index_handle = ibo.handle,
        .index_address = ibo.gpu_va,
        .count = 3,
        .color = true,
        .tc_count = 1,
        .tc = {4}};
    struct poulsback_frame_gpu_draw no_outputs = d, sixteen_draw = d;
    no_outputs.fragment = &plain, no_outputs.tc_count = 0;
    sixteen_draw.fragment = &sixteen;
    uint32_t e[5][15];
    const uint8_t *ta;

    /* The reservation of a new writer: the emit program comes from the
     * planner's NULL words, before any draw and with nothing allocated after. */
    const struct poulsback_frame_prepare items[5] = {{.shape = &smooth, .gpu = &d},
                                                     {.shape = &smooth, .gpu = &no_outputs},
                                                     {.shape = &smooth, .gpu = &d},
                                                     {.shape = &smooth, .gpu = &d},
                                                     {.shape = &smooth, .gpu = &sixteen_draw}};
    const struct poulsback_frame_space space = {.items = items, .item_count = 5, .objects = 5};
    struct poulsback_frame_plan planned;
    bool placed = false;
    uint32_t emit[4];
    begin_slot(w, &pds, &stream);
    CHECK(w->places == 0);
    CHECK(poulsback_frame_space_plan(w, &space, &planned));
    for (uint32_t i = 0; i < planned.program_count; ++i)
        if (planned.program[i].id == STATE_EMIT_ID)
            CHECK(!planned.program[i].words && planned.program[i].instruction_count == 2u);
    CHECK(!poulsback_frame_prepare(w, &space, items, 5));
    CHECK(sgx535_mte_emit_program(SGX535_MTE_EMIT_COUNT, emit) && emit[2] == 0xa0200800u &&
          emit[3] == 0xfb274000u);
    for (uint32_t i = 0; i < w->places; ++i)
        if (w->place[i].id == STATE_EMIT_ID) {
            placed = true;
            CHECK(!memcmp(w->program[w->place[i].chunk].map + w->place[i].offset, emit, 16));
        }
    CHECK(placed);
    const unsigned allocated = fake_count, waits = idle_calls, places = w->places;

    /* Split, unsplit, split again from the memo, again as the last state, and
     * the largest record that stays one: entries in order, the walk aligned. */
    CHECK(!poulsback_frame_draw_gpu(w, &smooth, &d));
    CHECK(!poulsback_frame_draw_gpu(w, &smooth, &no_outputs));
    CHECK(!poulsback_frame_draw_gpu(w, &smooth, &d));
    CHECK(!poulsback_frame_draw_gpu(w, &smooth, &d));
    CHECK(!poulsback_frame_draw_gpu(w, &smooth, &sixteen_draw));
    CHECK(w->vertex_bytes <= planned.stream_bytes && w->gpu_pds_bytes <= planned.gpu_pds_bytes);
    CHECK(!poulsback_frame_end(w, &colour, &zs, &job));
    CHECK(fake_count == allocated && idle_calls == waits && w->places == places);
    ta = ta_stream(&job) + TA_HEADER;
    memcpy(e[0], ta, 60);
    memcpy(e[1], ta + 60, 52);
    memcpy(e[2], ta + 112, 60);
    memcpy(e[3], ta + 172, 60);
    memcpy(e[4], ta + 232, 52);
    check_pixel_split(e[0] + 2, &two, selects);
    CHECK(word_at(word_at(state_task_va(e[0] + 2))) == 0x3fu);
    CHECK(word_at(state_task_va(e[0] + 2) + 4) == 6u);
    check_pixel(e[1] + 2, &plain);
    CHECK(!memcmp(e[2] + 2, e[0] + 2, 16) && !memcmp(e[3] + 2, e[0] + 2, 16));
    check_pixel_outputs(e[4] + 2, &sixteen, selects);
    CHECK(word_at(state_task_va(e[4] + 2) + 4) == 15u);
    CHECK(!memcmp(ta + 284, w->fs->words.end, TA_TRAILER));
    for (unsigned i = 0; i < 5; ++i) {
        const bool split = i == 0 || i == 2 || i == 3;
        CHECK(!memcmp(e[i], e[0], 8)); /* the group's STATE first, one kind */
        check_secondary(e[i] + (split ? 6 : 4), vs_constants, 5);
        check_indexlist(e[i] + (split ? 10 : 8), 3, d.index_address, 0, d.element, 2, &vs, 8);
    }

    /* A full frame of split draws: as many as the TA window takes at their 60 bytes, the
     * whole stream walked. */
    begin_slot(w, &pds, &stream);
    uint32_t full = 0;
    while (!prepared_draw_gpu(w, &smooth, &d))
        ++full;
    CHECK(full == (TA_WINDOW - WINDOW_GPU_DRAW) / 60u + 1u && poulsback_frame_draws(w) == full);
    CHECK(!poulsback_frame_end(w, &colour, &zs, &job));
    ta = ta_stream(&job) + TA_HEADER;
    for (uint32_t i = 0; i < full; ++i) {
        memcpy(e[1], ta + i * 60u, 60);
        if (!i)
            memcpy(e[0], e[1], 60);
        CHECK(!memcmp(e[1], e[0], 24));
        check_indexlist(e[1] + 10, 3, d.index_address, 0, d.element, 2, &vs, 8);
    }
    check_pixel_split(e[0] + 2, &two, selects);
    CHECK(!memcmp(ta + full * 60u, w->fs->words.end, TA_TRAILER));
    CHECK(ta + full * 60u + TA_TRAILER <= pds.map + POULSBACK_FRAME_GPU_PDS);
    /* AssaultCube-sized frames (699 and 906 draws) and 1024 draws, a new pixel
     * state every fourth draw: each is one job; the PDS area and the stream keep room. */
    {
        static struct poulsback_frame_fragment states[256];
        const uint32_t sizes[3] = {699, 906, 1024};
        for (unsigned k = 0; k < 3; ++k) {
            begin_slot(w, &pds, &stream);
            for (uint32_t i = 0; i < sizes[k]; ++i) {
                states[i / 4u] = two;
                states[i / 4u].viewport[4] = 0x3f000000u + i / 4u;
                d.fragment = &states[i / 4u];
                CHECK(!prepared_draw_gpu(w, &smooth, &d));
            }
            /* about 224 PDS bytes a draw: under half the area at 906 draws */
            CHECK(w->gpu_pds_bytes < (POULSBACK_FRAME_PDS_BYTES - POULSBACK_FRAME_GPU_PDS -
                                      BACKGROUND_PDS_RESERVE) /
                                         (k < 2 ? 2u : 1u) &&
                  2u * w->vertex_bytes < POULSBACK_FRAME_VERTEX_BYTES);
            CHECK(!poulsback_frame_end(w, &colour, &zs, &job));
            CHECK(!memcmp(ta_stream(&job) + w->window_bytes + TA_HEADER, w->fs->words.end,
                          TA_TRAILER));
        }
        d.fragment = &two;
    }
    /* A caller's whole collection (the DDX's Render rects) fits one empty batch:
     * POULSBACK_FRAME_WINDOW_DRAWS GPU draws with pixel state are planned and drawn in one
     * frame; one more is not planned (the window). */
    {
        static struct poulsback_frame_prepare all[POULSBACK_FRAME_WINDOW_DRAWS + 1u];
        for (uint32_t i = 0; i <= POULSBACK_FRAME_WINDOW_DRAWS; ++i)
            all[i] = (struct poulsback_frame_prepare){.shape = &smooth, .gpu = &d};
        struct poulsback_frame_space every = {.items = all,
                                              .item_count = POULSBACK_FRAME_WINDOW_DRAWS + 1u,
                                              .objects = POULSBACK_FRAME_WINDOW_DRAWS + 1u};
        begin_slot(w, &pds, &stream);
        CHECK(!poulsback_frame_room(w, &every));
        every.item_count = every.objects = POULSBACK_FRAME_WINDOW_DRAWS;
        CHECK(!poulsback_frame_prepare(w, &every, all, POULSBACK_FRAME_WINDOW_DRAWS));
        for (uint32_t i = 0; i < POULSBACK_FRAME_WINDOW_DRAWS; ++i)
            CHECK(!poulsback_frame_draw_gpu(w, &smooth, &d));
        CHECK(!poulsback_frame_end(w, &colour, &zs, &job));
    }

    /* Other ISP masks over 16 words split the same way. */
    for (unsigned i = 0; i < 2; ++i) {
        struct poulsback_frame_fragment mask = two;
        mask.isp_groups = i ? 0x1fu : 0x0fu;
        d.fragment = &mask;
        begin_slot(w, &pds, &stream);
        CHECK(!prepared_draw_gpu(w, &smooth, &d));
        CHECK(!poulsback_frame_end(w, &colour, &zs, &job));
        memcpy(e[0], ta_stream(&job) + TA_HEADER, 60);
        check_pixel_split(e[0] + 2, &mask, selects);
        d.fragment = &two;
    }

    /* A BASE colour (the program iterates COL0 from V0): the four outputs after POSITION go out
     * as BASE (EMGD's 0x08001800, TEXSIZE 0 without coordinates) and a coordinate after the
     * colour is TC0; a BASE draw without a colour, or whose first coordinate is not the colour's
     * four, is refused. */
    {
        struct poulsback_frame_fragment based = sixteen;
        based.base = true;
        struct poulsback_frame_gpu_draw alone = d, coord = d;
        alone.fragment = coord.fragment = &based;
        alone.tc_count = 0;
        coord.tc_count = 2, coord.tc[0] = 4, coord.tc[1] = 2;
        static const uint32_t alone_selects[2] = {0x08001800u, 0},
                              coord_selects[2] = {0x0a001800u, 1};
        const struct poulsback_frame_gpu_draw *draws[2] = {&alone, &coord};
        const uint32_t *want[2] = {alone_selects, coord_selects};
        for (unsigned i = 0; i < 2; ++i) {
            begin_slot(w, &pds, &stream);
            CHECK(!prepared_draw_gpu(w, &smooth, draws[i]));
            CHECK(!poulsback_frame_end(w, &colour, &zs, &job));
            memcpy(e[0], ta_stream(&job) + TA_HEADER, 52);
            check_pixel_outputs(e[0] + 2, &based, want[i]);
        }
        struct poulsback_frame_gpu_draw bad = coord;
        bad.tc[0] = 2;
        begin_slot(w, &pds, &stream);
        CHECK(prepared_draw_gpu(w, &smooth, &bad) == -EINVAL);
        bad = alone, bad.color = false;
        CHECK(prepared_draw_gpu(w, &smooth, &bad) == -EINVAL);
        CHECK(!prepared_draw_gpu(w, &smooth, &alone)); /* the refusals left no draw */
        CHECK(!poulsback_frame_end(w, &colour, &zs, &job));
    }

    /* The charges: one more whole record over the largest unsplit row, and
     * they cover draws that all miss the memo. */
    begin_slot(w, &pds, &stream);
    struct poulsback_frame_plan split_plan, whole_plan;
    const struct poulsback_frame_space split_one = {
        .items = &items[0], .item_count = 1, .objects = 1};
    const struct poulsback_frame_space whole_one = {
        .items = &items[4], .item_count = 1, .objects = 1};
    CHECK(poulsback_frame_space_plan(w, &split_one, &split_plan));
    CHECK(poulsback_frame_space_plan(w, &whole_one, &whole_plan));
    CHECK(split_plan.stream_bytes - whole_plan.stream_bytes == 79u);
    CHECK(split_plan.gpu_pds_bytes - whole_plan.gpu_pds_bytes ==
          64u); /* 60 bytes on the 32-byte line */
    struct poulsback_frame_gpu_draw many[6];
    struct poulsback_frame_prepare many_items[6];
    for (unsigned i = 0; i < 6; ++i) {
        other[i] = two;
        other[i].viewport[4] = 0x3f000000u + i;
        many[i] = d;
        many[i].fragment = &other[i];
        many_items[i] = (struct poulsback_frame_prepare){.shape = &smooth, .gpu = &many[i]};
    }
    const struct poulsback_frame_space many_space = {
        .items = many_items, .item_count = 6, .objects = 6};
    CHECK(poulsback_frame_space_plan(w, &many_space, &planned));
    CHECK(!poulsback_frame_prepare(w, &many_space, many_items, 6));
    for (unsigned i = 0; i < 6; ++i)
        CHECK(!poulsback_frame_draw_gpu(w, &smooth, &many[i]));
    CHECK(w->vertex_bytes <= planned.stream_bytes && w->gpu_pds_bytes <= planned.gpu_pds_bytes);
    poulsback_frame_discard(w);
    /* The plan bounds the area the placements use from any word offset of the first start. */
    for (uint32_t start = 4; start < 32u; start += 4u) {
        begin_slot(w, &pds, &stream);
        w->gpu_pds_bytes = start;
        CHECK(poulsback_frame_space_plan(w, &many_space, &planned));
        CHECK(!poulsback_frame_prepare(w, &many_space, many_items, 6));
        for (unsigned i = 0; i < 6; ++i)
            CHECK(!poulsback_frame_draw_gpu(w, &smooth, &many[i]));
        CHECK(w->gpu_pds_bytes - start <= planned.gpu_pds_bytes);
        poulsback_frame_discard(w);
    }

    /* No room for the second task, or anything before it: refused, as if the
     * draw had not been. The start moves in steps of 16 around FIRST, the last
     * 32-aligned one at which the draw fits: the draw begins at the start's next
     * multiple of 32, so a start 16 below FIRST still fits, paying 16 bytes of
     * padding, and every start above it is refused (K 32: A placed, B not). */
    const uint32_t limit = POULSBACK_FRAME_PDS_BYTES - POULSBACK_FRAME_GPU_PDS;
    begin_slot(w, &pds, &stream);
    CHECK(!prepared_draw_gpu(w, &smooth, &d));
    const uint32_t use = w->gpu_pds_bytes;
    poulsback_frame_discard(w);
    const int32_t first = (int32_t)(limit - ((use + 31u) & ~31u));
    for (int32_t k = -32; k <= 160; k += 16) {
        begin_slot(w, &pds, &stream);
        /* prepared at the slot's start: a plan at the cursor would refuse before the draw does */
        CHECK(!prepare_gpu(w, &smooth, &d));
        w->gpu_pds_bytes = (uint32_t)(first + k);
        w->plan.pds = UINT32_MAX;
        const uint32_t stream_before = w->vertex_bytes, pds_before = w->gpu_pds_bytes;
        static struct pixel_memo memo_before[PIXEL_STATES];
        const uint32_t epoch = w->memo_epoch;
        memcpy(memo_before, w->memo, sizeof(memo_before));
        const int ret = poulsback_frame_draw_gpu(w, &smooth, &d);
        if (k <= 0) {
            CHECK(!ret && w->draw_count == 1u &&
                  w->gpu_pds_bytes == ((pds_before + 31u) & ~31u) + use);
        } else {
            CHECK(ret == -EOPNOTSUPP && !w->draw_count && w->memo_epoch == epoch &&
                  !memcmp(memo_before, w->memo, sizeof(memo_before)) &&
                  w->vertex_bytes == stream_before && w->gpu_pds_bytes == pds_before &&
                  !w->last_fragment);
        }
        poulsback_frame_discard(w);
    }
    poulsback_frame_writer_destroy(w);
    fake_reset();
    puts("split state record: delivered, ordered, reused, full frame, charges, refusal PASS");
}

/* Follow the job's private constant leaf, independently of cached state. */
static uint32_t constant_payload(const struct poulsback_frame_job *job,
                                 const struct poulsback_frame_bo *pds, const struct fake *slot)
{
    const struct poulsback_frame_bo *code = &slot->background_code;
    const struct poulsback_frame_bo *object = &slot->background_object;
    bool found = false;
    for (uint32_t i = 0; i < job->raster_count; ++i)
        if (job->raster[i].offset == 0x4c4) {
            const struct poulsback_submit_reg *r = &job->raster[i];
            CHECK(r->value == 0x02000000u && r->bo && r->bo <= job->bo_count && !r->bo_offset);
            CHECK(job->bos[r->bo - 1u].handle == object->handle);
            found = true;
        }
    CHECK(found && listed(job, code->handle) && listed(job, object->handle));
    const uint64_t primary =
        SGX535_FRAME_PDS_EXEC_BASE + ((uint64_t)(word_at(object->gpu_va + 8u) & 0xffffffu) << 4);
    CHECK(primary >= pds->gpu_va + POULSBACK_FRAME_GPU_PDS &&
          primary + 68u <= pds->gpu_va + pds->size);
    const uint64_t entry = code_va(word_at(primary), 1);
    CHECK(entry >= code->gpu_va + 1536u && entry + 8u <= code->gpu_va + code->size);
    const uint32_t low = word_at(entry), high = word_at(entry + 4u);
    CHECK(!(low & 0xffe00000u) && (high & ~0x0003f1f0u) == 0xfca40001u);
    return low | ((high >> 4 & 31u) << 21) | ((high >> 12 & 63u) << 26);
}
/* Two simulated in-flight slots share immutable frame states, never their
 * mutable payload owners. No fence success or physical execution is modeled. */
static void payload_slot_isolation(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds[2], stream[2], vbo, ibo, target, depth;
    struct poulsback_frame_job jobs[2];
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds[i]));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES,
                          &stream[i]));
        begin_slot(w, &pds[i], &stream[i]);
        poulsback_frame_discard(w);
    }
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 64u * 256u, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 64u * 256u, &depth));
    const struct poulsback_frame_gpu_program vs = program(false, 0xf501);
    const uint32_t constants[3] = {0, 0, 0x3f800000u};
    const uint16_t indices[3] = {0, 1, 2};
    memcpy(ibo.map, indices, sizeof(indices));
    const struct poulsback_frame_gpu_draw draw = {.program = &vs,
                                                  .element_count = 1,
                                                  .element = {{vbo.handle, vbo.gpu_va, 4, 16}},
                                                  .constants = constants,
                                                  .constant_count = 3,
                                                  .index_handle = ibo.handle,
                                                  .index_address = ibo.gpu_va,
                                                  .count = 3};
    struct poulsback_frame_shape s = shape(POULSBACK_FRAME_SOLID);
    const uint32_t colors[2] = {0xff102030u, 0xffe01020u};
    struct fake *first = &fakes[pds[0].handle - 1000u];
    struct fake *second = &fakes[pds[1].handle - 1000u];
    uint8_t *saved[3];
    const struct poulsback_frame_bo *held[3] = {&pds[0], &first->background_code,
                                                &first->background_object};
    const void *state = NULL;
    unsigned allocated = 0;
    for (unsigned i = 0; i < 2; ++i) {
        s.clear_argb = colors[i];
        begin_slot(w, &pds[i], &stream[i]);
        CHECK(!prepared_draw_gpu(w, &s, &draw));
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &jobs[i]));
        CHECK(constant_payload(&jobs[i], &pds[i], i ? second : first) == colors[i]);
        if (!i) {
            state = w->fs;
            allocated = fake_count;
            for (unsigned k = 0; k < 3; ++k) {
                saved[k] = malloc((size_t)held[k]->size);
                CHECK(saved[k]);
                memcpy(saved[k], held[k]->map, (size_t)held[k]->size);
            }
        } else {
            CHECK(w->fs == state && fake_count == allocated);
            CHECK(!listed(&jobs[i], first->background_code.handle) &&
                  !listed(&jobs[i], first->background_object.handle));
            for (unsigned k = 0; k < 3; ++k) {
                CHECK(!memcmp(saved[k], held[k]->map, (size_t)held[k]->size));
                free(saved[k]);
            }
        }
    }
    /* Colours that take turns in one slot: its code changes once for each. */
    uint8_t turns[4096];
    for (unsigned i = 0; i < 6; ++i) {
        s.clear_argb = colors[i & 1u];
        begin_slot(w, &pds[0], &stream[0]);
        CHECK(!prepared_draw_gpu(w, &s, &draw));
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &jobs[0]));
        CHECK(constant_payload(&jobs[0], &pds[0], first) == colors[i & 1u]);
        CHECK(first->background_code.size == sizeof(turns));
        CHECK(i < 2 || !memcmp(turns, first->background_code.map, sizeof(turns)));
        memcpy(turns, first->background_code.map, sizeof(turns));
    }
    /* Every place, and colours that share one: the program found there holds the frame's colour. */
    uint64_t places = 0;
    for (unsigned i = 0; i < 1024; ++i) {
        const uint32_t argb = i * 0x00010307u ^ 0xff000000u;
        s.clear_argb = argb;
        begin_slot(w, &pds[0], &stream[0]);
        CHECK(!prepared_draw_gpu(w, &s, &draw));
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &jobs[0]));
        CHECK(constant_payload(&jobs[0], &pds[0], first) == argb);
    }
    for (unsigned i = 0; i < 64; ++i)
        places |= (uint64_t)(word_at(first->background_code.gpu_va + 1536u + 32u * i + 4u) != 0)
                  << i;
    CHECK(places == UINT64_MAX);
    poulsback_frame_writer_destroy(w);
    fake_reset();
    puts("A payload owners: two simulated pending slots retain exact CODE/PDS/object bytes PASS");
}

/* The shared initializer is used by both Mesa and Render. Reusing its
 * output must clear a preceding isolated task's MODE and cached payload. */
static void fragment_metadata_reset(void)
{
    struct sgx535_fs_variant *v = calloc(1, sizeof(*v));
    struct poulsback_frame_fragment out;
    const uint32_t constants[2] = {0, 0x3f800000u};
    CHECK(v != NULL);
    v->instruction_count = 2;
    v->temps = v->primary = 4;
    v->iteration_count = 1;
    v->constant_count = 2;
    v->per_instance = 1;
    memset(&out, 0xa5, sizeof(out));
    poulsback_frame_fragment_init(v, 7, constants, &out);
    CHECK(out.per_instance == 1 && out.words == v->words && out.id == 7);
    CHECK(out.instruction_count == 2 && out.temps == 4 && out.primary == 4);
    CHECK(out.constants == constants && out.constant_count == 2 && out.iteration_count == 1);
    out.generation = 19;
    out.texture_mask = 1;
    v->per_instance = 0;
    poulsback_frame_fragment_init(v, 7, constants, &out);
    CHECK(!out.per_instance && !out.generation && !out.texture_mask);
    CHECK(out.words == v->words && out.id == 7 && out.constants == constants);
    free(v);
}

/* A failed second face refuses the pair, whose frame no caller submits; in a frame begun again both
 * entries appear in original order. Neither allocates. */
static void prepared_gpu_pair(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream, vbo, ibo;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    const struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    const struct poulsback_frame_gpu_program vs = program(false, 0xf600);
    const uint32_t constants[] = {0};
    struct poulsback_frame_gpu_draw d[2] = {{.program = &vs,
                                             .constants = constants,
                                             .constant_count = 1,
                                             .element_count = 1,
                                             .element = {{vbo.handle, vbo.gpu_va, 4, 16}},
                                             .index_handle = ibo.handle,
                                             .index_address = ibo.gpu_va,
                                             .count = 3}};
    d[1] = d[0];
    d[1].index_address += 6;
    struct poulsback_frame_shape other = solid;
    other.cull = POULSBACK_FRAME_CULL_CW;
    const struct poulsback_frame_shape *shapes[2] = {&solid, &other};
    const struct poulsback_frame_prepare items[2] = {{.shape = shapes[0], .gpu = &d[0]},
                                                     {.shape = shapes[1], .gpu = &d[1]}};
    const struct poulsback_frame_space space = {.items = items, .item_count = 2, .objects = 2};
    begin_slot(w, &pds, &stream);
    CHECK(!poulsback_frame_prepare(w, &space, items, 2));
    const unsigned allocated = fake_count;
    d[1].index_address++;
    CHECK(poulsback_frame_draw_gpu_pair(w, shapes, d) == -EINVAL && fake_count == allocated);
    d[1].index_address--;
    poulsback_frame_discard(w);
    begin_slot(w, &pds, &stream);
    CHECK(!poulsback_frame_prepare(w, &space, items, 2));
    CHECK(!poulsback_frame_draw_gpu_pair(w, shapes, d));
    CHECK(w->draw_count == 2 && w->draws[0].tail[5] == d[0].index_address &&
          w->draws[1].tail[5] == d[1].index_address && fake_count == allocated);
    CHECK(w->draws[0].g != w->draws[1].g);
    CHECK(w->draws[0].g->shape.cull == POULSBACK_FRAME_CULL_NONE);
    CHECK(w->draws[1].g->shape.cull == POULSBACK_FRAME_CULL_CW);
    poulsback_frame_writer_destroy(w);
}

/* Vertex constants named by a serial: a repeated name takes the frame's block again, in that frame
 * alone, and another serial, another program or no name makes one. */
static void named_constants_frame(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream, vbo, ibo;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    const struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    const struct poulsback_frame_gpu_program vs = program(false, 0xf600),
                                             other = program(false, 0xf601);
    const uint32_t constants[2][3] = {{0, 1, 2}, {0, 1, 3}};
    struct poulsback_frame_gpu_draw d = {.program = &vs,
                                         .constants = constants[0],
                                         .constant_count = 3,
                                         .constants_serial = 7,
                                         .element_count = 1,
                                         .element = {{vbo.handle, vbo.gpu_va, 4, 16}},
                                         .index_handle = ibo.handle,
                                         .index_address = ibo.gpu_va,
                                         .count = 3};
    for (unsigned frame = 0; frame < 2; frame++) {
        begin_slot(w, &pds, &stream);
        CHECK(!prepared_draw_gpu(w, &solid, &d));
        const uint32_t used = w->vertex_bytes;
        CHECK(used && !prepared_draw_gpu(w, &solid, &d));
        CHECK(w->vertex_bytes == used && !memcmp(w->draws[1].tail, w->draws[0].tail, 16));
        /* a refused draw's block is taken back: the name stays the frame's block */
        d.constants = constants[1];
        d.constants_serial = 8;
        d.index_handle = 0;
        CHECK(prepared_draw_gpu(w, &solid, &d) == -EINVAL && w->vertex_bytes == used);
        d.index_handle = ibo.handle;
        CHECK(!prepared_draw_gpu(w, &solid, &d) && w->vertex_bytes > used);
        d.program = &other;
        CHECK(!prepared_draw_gpu(w, &solid, &d));
        d.constants_serial = 0;
        CHECK(!prepared_draw_gpu(w, &solid, &d));
        CHECK(!prepared_draw_gpu(w, &solid, &d));
        CHECK(w->draw_count == 6);
        for (unsigned i = 0; i < 6; i++) {
            check_secondary(w->draws[i].tail, constants[i > 1], 3);
            CHECK(i < 2 || w->draws[i].tail[0] != w->draws[i - 1u].tail[0]);
        }
        d.program = &vs;
        d.constants = constants[0];
        d.constants_serial = 7;
        /* the name the next frame starts with is its own block's, never this one's */
        CHECK(!prepared_draw_gpu(w, &solid, &d));
        memset(stream.map, 0xa5, POULSBACK_FRAME_VERTEX_BYTES);
        poulsback_frame_discard(w);
    }
    poulsback_frame_writer_destroy(w);
}

/* The frame's use (poulsback_frame_use): what each kind of append adds to the record, which only
 * its caller starts over. */
static bool use_is(struct poulsback_frame_writer *w, bool whole, bool zs, int32_t x0, int32_t y0,
                   int32_t x1, int32_t y1)
{
    const struct poulsback_frame_use *use = poulsback_frame_use(w);
    return use->whole == whole && use->zs == zs && use->box.x0 == x0 && use->box.y0 == y0 &&
           use->box.x1 == x1 && use->box.y1 == y1;
}
static void use_start(struct poulsback_frame_writer *w)
{
    *poulsback_frame_use(w) = (struct poulsback_frame_use){0};
}
static void frame_use_record(void)
{
    fake_reset();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream, vbo, ibo, target, depth;
    struct poulsback_frame_job job;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 64u * 256u, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 64u * 256u, &depth));
    const struct poulsback_frame_buffer colour = {target.handle, 256, target.gpu_va, target.size};
    const struct poulsback_frame_buffer zs = {depth.handle, 0, depth.gpu_va, depth.size};
    const struct poulsback_frame_shape smooth = shape(POULSBACK_FRAME_SMOOTH),
                                       solid = shape(POULSBACK_FRAME_SOLID);
    const struct poulsback_frame_gpu_program vs = program(true, 0xf700);
    static const uint32_t fs_words[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    static const uint32_t range[6] = {0x41800000u, 0x41800000u, 0x41800000u,
                                      0xc1800000u, 0x3f400000u, 0x3e800000u};
    const uint32_t fs_constants[3] = {0, 0x3f800000u, 0x3e800000u};
    const uint32_t vs_constants[5] = {0, 0, 0x3f800000u, 0x3f400000u, 0x12345678u};
    /* ISPA and ISPB of its own: depth ALWAYS without a depth write, no stencil word */
    struct poulsback_frame_fragment free_ranged = {(UINT64_C(1) << 63) | 0xf701u,
                                                   fs_words,
                                                   2,
                                                   2,
                                                   0,
                                                   4,
                                                   1,
                                                   {0x09d0a00fu},
                                                   fs_constants,
                                                   3,
                                                   .per_instance = 1};
    free_ranged.isp_groups = 3;
    free_ranged.isp[0] = 0x01d00200u, free_ranged.isp[1] = 0xf0u;
    free_ranged.has_viewport = true;
    memcpy(free_ranged.viewport, range, sizeof(range));
    /* the same with a depth compare and write, and with the window's default viewport */
    struct poulsback_frame_fragment tested = free_ranged, free_default = free_ranged;
    tested.id++, tested.isp[0] = 0x00400200u;
    free_default.id += 2, free_default.has_viewport = false;
    const struct sgx535_rect corner = {0, 0, 40, 24}, strip = {30, 10, 50, 40}, none = {0};
    struct poulsback_frame_gpu_draw d = {
        .program = &vs,
        .fragment = &free_ranged,
        .constants = vs_constants,
        .constant_count = 5,
        .element_count = 2,
        .element = {{vbo.handle, vbo.gpu_va, 4, 32}, {vbo.handle, vbo.gpu_va + 16u, 4, 32}},
        .index_handle = ibo.handle,
        .index_address = ibo.gpu_va,
        .count = 3,
        .color = true,
        .tc_count = 1,
        .tc = {4},
        .cover = &corner};
    /* a frame object as the context draws one: a clip-space quad with ISP words of its own */
    const float quad[6][4] = {{-1, -1, 0, 1}, {1, -1, 0, 1}, {1, 1, 0, 1},
                              {-1, -1, 0, 1}, {1, 1, 0, 1},  {-1, 1, 0, 1}};
    uint32_t words[6][4];
    memcpy(words, quad, sizeof(words));
    struct poulsback_frame_vertices object = {
        .count = 6, .clip = words[0], .isp_groups = 3, .isp = free_ranged.isp, .cover = &strip};

    /* nothing appended: nothing used */
    CHECK(use_is(w, false, false, 0, 0, 0, 0));
    begin_slot(w, &pds, &stream);
    CHECK(use_is(w, false, false, 0, 0, 0, 0));
    /* a GPU draw with viewport words of its own: its cover, and its ISP words */
    CHECK(!prepared_draw_gpu(w, &smooth, &d));
    CHECK(use_is(w, false, false, 0, 0, 40, 24));
    /* a frame object: the bounding box grows by its cover; an empty cover (a draw-mask object's)
     * adds none */
    CHECK(!prepared_draw(w, &solid, &object));
    CHECK(use_is(w, false, false, 0, 0, 50, 40));
    object.cover = &none;
    CHECK(!prepared_draw(w, &solid, &object));
    CHECK(use_is(w, false, false, 0, 0, 50, 40));
    /* a refused draw adds nothing */
    object.count = 5;
    object.cover = NULL, object.isp = tested.isp;
    CHECK(prepared_draw(w, &solid, &object) == -EINVAL);
    d.count = 2, d.fragment = &tested, d.cover = NULL;
    CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL);
    CHECK(use_is(w, false, false, 0, 0, 50, 40));
    object.count = 6, d.count = 3;
    /* depth or stencil in an object's words, for the rest of the frame */
    object.cover = &none;
    CHECK(!prepared_draw(w, &solid, &object));
    CHECK(use_is(w, false, true, 0, 0, 50, 40));
    object.isp = free_ranged.isp;
    CHECK(!prepared_draw(w, &solid, &object));
    CHECK(use_is(w, false, true, 0, 0, 50, 40));
    /* the writer never starts the record over: not when the draws are dropped, the frame ends
     * (the caller reads an ended frame's use) or the next one begins (a clear that the frame
     * carries without a draw comes before the frame opens) */
    poulsback_frame_discard(w);
    CHECK(use_is(w, false, true, 0, 0, 50, 40));
    d.cover = &corner;
    CHECK(!prepared_draw_gpu(w, &smooth, &d));
    CHECK(!poulsback_frame_end(w, &colour, &zs, &job));
    CHECK(use_is(w, false, true, 0, 0, 50, 40));
    begin_slot(w, &pds, &stream);
    poulsback_frame_abort(w);
    begin_slot(w, &pds, &stream);
    poulsback_frame_load(w, NULL, NULL);
    CHECK(use_is(w, false, true, 0, 0, 50, 40));
    /* its caller does; depth or stencil in a GPU draw's words */
    use_start(w);
    d.cover = &strip;
    CHECK(!prepared_draw_gpu(w, &smooth, &d));
    CHECK(use_is(w, false, true, 30, 10, 50, 40));
    /* a draw without a cover may write any pixel */
    use_start(w);
    object.cover = NULL;
    CHECK(!prepared_draw(w, &solid, &object));
    CHECK(use_is(w, true, false, 0, 0, 0, 0));
    /* so may a GPU draw with the window's default viewport, whatever its cover: a region frame
     * would give it the region's */
    use_start(w);
    d.fragment = &free_default, d.cover = &corner;
    CHECK(!prepared_draw_gpu(w, &smooth, &d));
    CHECK(use_is(w, true, false, 0, 0, 0, 0));
    /* the group's ISP state (a GPU draw without a fragment, an object without words of its own)
     * counts as using depth and stencil */
    use_start(w);
    d.fragment = NULL, d.tc_count = 0;
    CHECK(!prepared_draw_gpu(w, &smooth, &d));
    CHECK(use_is(w, true, true, 0, 0, 0, 0));
    use_start(w);
    object.isp_groups = 0, object.isp = NULL, object.cover = &corner;
    CHECK(!prepared_draw(w, &solid, &object));
    CHECK(use_is(w, false, true, 0, 0, 40, 24));
    /* a pair counts both faces; one refused at its second face ends its frame */
    struct poulsback_frame_shape back = smooth;
    back.cull = POULSBACK_FRAME_CULL_CW;
    const struct poulsback_frame_shape *shapes[2] = {&smooth, &back};
    struct poulsback_frame_gpu_draw faces[2] = {d, d};
    faces[0].fragment = &free_ranged, faces[0].tc_count = 1, faces[0].cover = &corner;
    faces[1].fragment = &tested, faces[1].tc_count = 1, faces[1].cover = &strip;
    const struct poulsback_frame_prepare items[2] = {{.shape = shapes[0], .gpu = &faces[0]},
                                                     {.shape = shapes[1], .gpu = &faces[1]}};
    const struct poulsback_frame_space space = {.items = items, .item_count = 2, .objects = 2};
    poulsback_frame_discard(w);
    use_start(w);
    CHECK(!poulsback_frame_prepare(w, &space, items, 2));
    faces[1].count = 2;
    CHECK(poulsback_frame_draw_gpu_pair(w, shapes, faces) == -EINVAL);
    faces[1].count = 3;
    poulsback_frame_discard(w);
    use_start(w);
    CHECK(!poulsback_frame_prepare(w, &space, items, 2));
    CHECK(!poulsback_frame_draw_gpu_pair(w, shapes, faces));
    CHECK(use_is(w, false, true, 0, 0, 50, 40));
    poulsback_frame_writer_destroy(w);
}

int main(void)
{
    fragment_metadata_reset();
    fake_reset();
    load_program();
    failed_state_build_frees();
    state_eviction_no_drain();
    state_code_budget_evicts();
    group_errors_keep_origin();
    region_state_starts_afresh();
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    static struct poulsback_frame_job job;
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, stream, vbo, ibo, target, depth, many[FRAME_BO_POOL];
    struct poulsback_frame_shape smooth = shape(POULSBACK_FRAME_SMOOTH);
    struct poulsback_frame_shape flat = shape(POULSBACK_FRAME_FLAT);
    struct poulsback_frame_shape solid = shape(POULSBACK_FRAME_SOLID);
    struct poulsback_frame_gpu_program colour = program(true, 7), position = program(false, 8);
    const uint32_t constants[5] = {0, 0, 0x3f800000u, 0x3f400000u, 0x12345678u};
    const uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
    uint32_t cpu_vertices[3][4], seq_handle;
    uint64_t seq;
    struct poulsback_frame_gpu_draw d;
    const uint8_t *ta;
    uint32_t entry[16], smooth_state[2], cpu[2][7];
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &stream));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &vbo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &ibo));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 256 * 256, &target));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 64 * 64 * 4, &depth));
    for (unsigned i = 0; i < FRAME_BO_POOL; i++)
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &many[i]));
    room_boundaries(w, &pds, &stream, &vbo, &ibo, &target, &depth);
    memcpy(ibo.map + 64, indices, sizeof(indices));
    for (unsigned v = 0; v < 3; v++)
        for (unsigned k = 0; k < 4; k++)
            cpu_vertices[v][k] = k == 3 ? 0x3f800000u : (v + k) * 0x3e000000u;
    begin_slot(w, &pds, &stream);
    poulsback_frame_sequence(w, &seq, &seq_handle);
    CHECK(word_at(seq + 2 * 4095) == 4095u + (4096u << 16) &&
          word_at(seq + 2 * 65534) == 0xffff0000u + 65534u);
    /* 1: smooth, elements in the VBO, u16 indices in place. */
    d = (struct poulsback_frame_gpu_draw){
        .program = &colour,
        .element_count = 2,
        .element = {{vbo.handle, vbo.gpu_va + 16, 4, 32}, {vbo.handle, vbo.gpu_va + 32, 4, 32}},
        .constants = constants,
        .constant_count = 5,
        .index_handle = ibo.handle,
        .index_address = ibo.gpu_va + 64,
        .count = 6,
        .color = true};
    CHECK(!prepared_draw_gpu(w, &smooth, &d));
    /* 2: a CPU draw, position alone. */
    CHECK(!prepared_draw(w, &solid,
                         &(struct poulsback_frame_vertices){.count = 3, .clip = cpu_vertices[0]}));
    /* 3: flat, from the sequence, a 3-dword element. */
    d.element[1].dwords = 3;
    d.flat = true;
    d.index_handle = seq_handle;
    d.index_address = seq + 2 * 10;
    d.count = 3;
    CHECK(!prepared_draw_gpu(w, &flat, &d));
    /* 4: no inputs, one element, u32 indices. */
    d = (struct poulsback_frame_gpu_draw){.program = &position,
                                          .element_count = 1,
                                          .element = {{vbo.handle, vbo.gpu_va, 3, 0}},
                                          .constants = constants,
                                          .constant_count = 3,
                                          .index_handle = ibo.handle,
                                          .index_address = ibo.gpu_va + 128,
                                          .count = 3,
                                          .index32 = true};
    CHECK(!prepared_draw_gpu(w, &solid, &d));
    /* 5: the no-input shape on the CPU again. */
    CHECK(!prepared_draw(w, &solid,
                         &(struct poulsback_frame_vertices){.count = 3, .clip = cpu_vertices[0]}));
    /* A mismatched colour flag, odd counts and unaligned indices are refused. */
    d.color = true;
    CHECK(prepared_draw_gpu(w, &solid, &d) == -EOPNOTSUPP);
    d.color = false;
    d.count = 4;
    CHECK(prepared_draw_gpu(w, &solid, &d) == -EINVAL);
    d.count = 3;
    d.index_address += 2;
    CHECK(prepared_draw_gpu(w, &solid, &d) == -EINVAL);
    d.index_address -= 2;
    /* A BO list that would overflow: refused, the frame unchanged. */
    const unsigned limit = frame_extra_limit(w);
    CHECK(limit > POULSBACK_FRAME_EXTRA_BOS + 1u && limit <= FRAME_BO_POOL);
    CHECK(limit + w->fs->arena[SGX535_FRAME_PDS].count +
              w->fs->arena[SGX535_FRAME_VERTEX_CODE].count +
              w->fs->arena[SGX535_FRAME_FRAGMENT_CODE].count ==
          FRAME_BO_POOL);
    for (unsigned i = 0; i < limit; i++) {
        if (w->extra_count == POULSBACK_FRAME_EXTRA_BOS + 1u || w->extra_count == limit) {
            /* A new kind cannot grow an arena into a borrowed BO place, even
             * when the draw's own buffers and programs are already present. */
            struct poulsback_frame_shape other = solid;
            const uint32_t colour_words[4] = {7, 3, 19, 37};
            const uint32_t draws = w->draw_count, bos = w->extra_count;
            memcpy(other.colour, colour_words, sizeof(other.colour));
            CHECK(prepare_gpu(w, &other, &d) == POULSBACK_PREPARE_NO_FIT);
            CHECK(w->draw_count == draws && w->extra_count == bos && frame_extra_limit(w) == limit);
            CHECK(w->fs->last_group && !w->fs->last_group->built);
        }
        /* prepared with a listed BO: the plan would refuse the new one before the draw does */
        CHECK(!prepare_gpu(w, &solid, &d));
        d.element[0].handle = many[i].handle;
        const int ret = poulsback_frame_draw_gpu(w, &solid, &d);
        CHECK(i < limit - 2u ? !ret : ret == -EOPNOTSUPP); /* vbo, ibo listed */
        if (ret)
            break;
    }
    CHECK(!poulsback_frame_end(
        w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
    CHECK(listed(&job, vbo.handle) && listed(&job, ibo.handle) && listed(&job, stream.handle) &&
          listed(&job, seq_handle) && job.bo_count <= POULSBACK_SUBMIT_MAX_BOS);
    CHECK(listed(&job, many[limit - 3u].handle) && !listed(&job, many[limit - 2u].handle));
    /* The TA stream: header, draws 1 (GPU, 44 bytes), 2 (CPU, 28), 3, 4 (GPU). */
    memcpy(header_words, ta_stream(&job), sizeof(header_words));
    /* The stream's first INDEXLIST, the depth clear's (6 indices), sets IDXPRES3 and sends the
     * WRAPCOUNT word after word 2; no mask entry. */
    CHECK(header_words[0] >> 30 == 1 && header_words[2] == 0x81c00006u && header_words[4] == 0 &&
          header_words[5] == 0x003fffffu && header_words[6] >> 30 == 0 &&
          header_words[7] == 0x02000103u);
    CHECK(!memcmp(header_words, w->fs->words.clear, TA_HEADER) &&
          memcmp(header_words, w->fs->words.mask, TA_HEADER));
    ta = ta_stream(&job) + TA_HEADER;
    memcpy(entry, ta, 44);
    memcpy(smooth_state, ta, 8);
    /* The CPU draws (2, and 5 after draws 3 and 4) have a 4-dword output vertex: their lists set
     * IDXPRES2 and IDXPRES45 (no IDXPRES3), word 2 declares 16 input instances, word 4 PARTSIZE 15
     * (16 vertices per 64-dword partition) and word 5 VERTEXSIZE 1, VTXADVANCE 3. */
    memcpy(cpu[0], ta + 44, sizeof(cpu[0]));
    memcpy(cpu[1], ta + 44 + 28 + 44 + 44, sizeof(cpu[1]));
    for (unsigned i = 0; i < 2; i++)
        CHECK(cpu[i][2] >> 22 == 0x205u && cpu[i][4] == 0xf0000000u && cpu[i][5] >> 28 == 15u &&
              cpu[i][6] == 0x03800203u);
    CHECK(!memcmp(cpu[0], cpu[1], 8) && memcmp(cpu[0], smooth_state, 8));
    check_secondary(entry + 2, constants, 5);
    check_indexlist(entry + 6, 6, ibo.gpu_va + 64, 0,
                    (struct poulsback_frame_gpu_element[]){{vbo.handle, vbo.gpu_va + 16, 4, 32},
                                                           {vbo.handle, vbo.gpu_va + 32, 4, 32}},
                    2, &colour, 8);
    memcpy(entry, ta + 44 + 28, 44);
    CHECK(memcmp(entry, smooth_state, 8)); /* the flat kind */
    check_secondary(entry + 2, constants, 5);
    check_indexlist(entry + 6, 3, seq + 20, 2u << 25,
                    (struct poulsback_frame_gpu_element[]){{vbo.handle, vbo.gpu_va + 16, 4, 32},
                                                           {vbo.handle, vbo.gpu_va + 32, 3, 32}},
                    2, &colour, 8);
    memcpy(entry, ta + 44 + 28 + 44, 44);
    CHECK(!memcmp(entry, cpu[0], 8)); /* one kind for the CPU's and the GPU's draws */
    check_secondary(entry + 2, constants, 3);
    check_indexlist(entry + 6, 3, ibo.gpu_va + 128, 1u << 24,
                    (struct poulsback_frame_gpu_element[]){{vbo.handle, vbo.gpu_va, 3, 0}}, 1,
                    &position, 4);
    /* A backend program in two draws of one shape with other
     * uniforms: one kind, each draw its own pixel state after it. */
    {
        static const uint32_t fs_words[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
        const uint32_t u1[3] = {0, 0x3f800000u, 0x3e800000u}, u2[3] = {0, 0x3f000000u, 0};
        struct poulsback_frame_fragment f = {
            (UINT64_C(1) << 63) | 1u, fs_words, 2, 2, 0, 4, 1, {0x0dc0a00fu}, u1, 3};
        struct poulsback_frame_fragment
            g = f,
            h, none = {(UINT64_C(1) << 63) | 2u, NULL, 0, 0, 0, 0, 0, {0}, NULL, 0, 3,
                       {0x0bf00200u, 0}};
        uint32_t first[13], second[13], third[13], fourth[13], fifth[13];
        g.constants = u2;
        g.isp_groups = 7; /* ISPA, ISPB, ISPC */
        g.isp[0] = 0x0bd00340u, g.isp[1] = 0x000000f0u, g.isp[2] = 0x0e92ffffu;
        h = g;
        h.isp_groups = 0x3f; /* and the BF groups: a two-sided stencil */
        h.isp[0] = 0x0bd00b22u, h.isp[3] = 0x0bd00b11u, h.isp[4] = 0, h.isp[5] = 0x0e02ffffu;
        begin_slot(w, &pds, &stream);
        d = (struct poulsback_frame_gpu_draw){
            .program = &colour,
            .fragment = &f,
            .element_count = 2,
            .element = {{vbo.handle, vbo.gpu_va + 16, 4, 32}, {vbo.handle, vbo.gpu_va + 32, 4, 32}},
            .constants = constants,
            .constant_count = 5,
            .index_handle = ibo.handle,
            .index_address = ibo.gpu_va + 64,
            .count = 6,
            .color = true};
        CHECK(!prepared_draw_gpu(w, &smooth, &d));
        d.fragment = &g;
        CHECK(!prepared_draw_gpu(w, &smooth, &d));
        d.fragment = &h;
        CHECK(!prepared_draw_gpu(w, &smooth, &d));
        d.fragment = &f; /* the first draw's state again */
        CHECK(!prepared_draw_gpu(w, &smooth, &d));
        d.fragment = &none; /* no colour written */
        CHECK(!prepared_draw_gpu(w, &smooth, &d));
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
        ta = ta_stream(&job) + TA_HEADER;
        memcpy(first, ta, 52);
        memcpy(second, ta + 52, 52);
        memcpy(third, ta + 104, 52);
        memcpy(fourth, ta + 156, 52);
        memcpy(fifth, ta + 208, 52);
        check_pixel(fifth + 2, &none);
        /* the same program, iterations, constants and ISP words: the first
         * draw's state task, built once */
        CHECK(!memcmp(first, fourth, 16));
        CHECK(!memcmp(first, second, 8) && !memcmp(first, third, 8)); /* one kind */
        check_pixel(first + 2, &f);
        check_pixel(second + 2, &g);
        check_pixel(third + 2, &h);
        CHECK(memcmp(first + 2, second + 2, 8)); /* two state tasks */
        check_secondary(first + 4, constants, 5);
        check_indexlist(
            first + 8, 6, ibo.gpu_va + 64, 0,
            (struct poulsback_frame_gpu_element[]){{vbo.handle, vbo.gpu_va + 16, 4, 32},
                                                   {vbo.handle, vbo.gpu_va + 32, 4, 32}},
            2, &colour, 8);
        /* One fragment twice, its constants changed in place between the
         * draws and its generation with them: two state tasks, the second
         * with the new constants (the last state is reused only while the
         * generation holds). */
        {
            uint32_t k[3] = {0, 0x3f800000u, 0};
            struct poulsback_frame_fragment e = f;
            e.constants = k;
            begin_slot(w, &pds, &stream);
            d.fragment = &e;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            k[2] = 0x3f000000u;
            e.generation++;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(!prepared_draw_gpu(w, &smooth, &d)); /* the last state again */
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            ta = ta_stream(&job) + TA_HEADER;
            memcpy(first, ta, 52);
            memcpy(second, ta + 52, 52);
            memcpy(third, ta + 104, 52);
            CHECK(memcmp(first + 2, second + 2, 8) && !memcmp(second + 2, third + 2, 8));
            check_pixel(second + 2, &e);
        }
        /* Two frames: the second's first draw builds its state where the
         * first frame built f's, so f's draw after it builds its own: a memo
         * names its frame's state tasks alone. */
        begin_slot(w, &pds, &stream);
        d.fragment = &f;
        CHECK(!prepared_draw_gpu(w, &smooth, &d));
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
        begin_slot(w, &pds, &stream);
        d.fragment = &g;
        CHECK(!prepared_draw_gpu(w, &smooth, &d));
        d.fragment = &f;
        CHECK(!prepared_draw_gpu(w, &smooth, &d));
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
        ta = ta_stream(&job) + TA_HEADER;
        memcpy(first, ta, 52);
        memcpy(second, ta + 52, 52);
        CHECK(memcmp(first + 2, second + 2, 8)); /* g's state task, then f's own */
        check_pixel(first + 2, &g);
        check_pixel(second + 2, &f);
        /* A tiny raw volume level: the aliased texture and target name one
         * WRITE BO, with a clipped four-byte PBE span rather than a padded row. */
        {
            struct poulsback_frame_shape tiny = smooth;
            tiny.width = tiny.height = 1;
            struct poulsback_frame_bo continuation_code, continuation_object;
            CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &continuation_code));
            CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &continuation_object));
            f.texture_bo_count = 1;
            f.texture_bo[0] = target.handle;
            begin_slot(w, &pds, &stream);
            poulsback_frame_continuation(w, &continuation_code, &continuation_object);
            d.fragment = &f;
            CHECK(!prepared_draw_gpu(w, &tiny, &d));
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 128, target.gpu_va + 4, 4},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            unsigned target_count = 0;
            for (uint32_t i = 0; i < job.bo_count; i++)
                if (job.bos[i].handle == target.handle) {
                    ++target_count;
                    CHECK(job.bos[i].flags == POULSBACK_SUBMIT_BO_WRITE);
                }
            CHECK(target_count == 1 && !job.continuation);
            const uint32_t *words = pbe_words(&pds, target.gpu_va + 4);
            CHECK((words[3] & 0x00ffffffu) == 0);
            begin_slot(w, &pds, &stream);
            poulsback_frame_continuation(w, &continuation_code, &continuation_object);
            CHECK(!prepared_draw_gpu(w, &tiny, &d));
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 128, target.gpu_va + 4, 128},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            CHECK(job.continuation);
            /* Uniform scratch alternative: preservation samples the canonical
             * volume, foreground samples staging, and the padded target has a continuation. */
            struct poulsback_frame_bo scratch, staged;
            CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 128, &scratch));
            CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 128, &staged));
            f.texture_bo_count = 1;
            f.texture_bo[0] = target.handle;
            g.texture_bo_count = 1;
            g.texture_bo[0] = staged.handle;
            begin_slot(w, &pds, &stream);
            poulsback_frame_continuation(w, &continuation_code, &continuation_object);
            d.fragment = &f;
            CHECK(!prepared_draw_gpu(w, &tiny, &d));
            d.fragment = &g;
            CHECK(!prepared_draw_gpu(w, &tiny, &d));
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){scratch.handle, 128, scratch.gpu_va, 128},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            CHECK(job.continuation);
            unsigned read_volume = 0, read_stage = 0, write_scratch = 0;
            for (uint32_t i = 0; i < job.bo_count; i++) {
                if (job.bos[i].handle == target.handle) {
                    CHECK(!job.bos[i].flags);
                    ++read_volume;
                } else if (job.bos[i].handle == staged.handle) {
                    CHECK(!job.bos[i].flags);
                    ++read_stage;
                } else if (job.bos[i].handle == scratch.handle) {
                    CHECK(job.bos[i].flags == POULSBACK_SUBMIT_BO_WRITE);
                    ++write_scratch;
                }
            }
            CHECK(read_volume == 1 && read_stage == 1 && write_scratch == 1);
            f.texture_bo_count = g.texture_bo_count = 0;
            d.fragment = &f;
            puts(
                "tiny raw volume: exact alias lacks continuation; padded scratch has continuation and separate BOs");
        }
        /* A twiddled target (a texture's level, here 4096 bytes into its
         * BO): the PBE words name it, the second emit's source 0 with
         * MEMLAYOUT TWIDDLED, the first's with 64 / 16 = 4 tiles each way
         * (log2 2); the stride target's words have neither. One past its BO
         * is refused. */
        {
            const uint32_t *words, *stride_words;
            begin_slot(w, &pds, &stream);
            d.fragment = &f;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(!poulsback_frame_end(
                w,
                &(struct poulsback_frame_buffer){target.handle, 0, target.gpu_va + 4096,
                                                 target.size - 4096, true},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            words = pbe_words(&pds, target.gpu_va + 4096);
            CHECK((words[0] >> 26 & 3u) == 2u && words[2] >> 24 == 0x22u &&
                  !(words[2] & 0x00ffffffu) && (words[3] & 0x00ffffffu) == (63u << 12 | 63u));
            begin_slot(w, &pds, &stream);
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            stride_words = pbe_words(&pds, target.gpu_va);
            CHECK(!(stride_words[0] >> 26 & 3u) && !(stride_words[2] >> 24));
            CHECK((words[0] & ~(3u << 26)) == stride_words[0]);
            /* An RGB565 stride target (a texture's level of 64 pixels, rows
             * of 128 bytes, its BO no larger than its rows, where a stride
             * image's extent would be twice that): PACKMODE 3 and LINESTRIDE
             * in pixel pairs, (128 / 2 - 1) / 2; rows narrower than its
             * pixels or not of whole pairs are refused. */
            begin_slot(w, &pds, &stream);
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(!poulsback_frame_end(
                w,
                &(struct poulsback_frame_buffer){target.handle, 128, target.gpu_va + 8192,
                                                 128u * 64u, false, POULSBACK_FRAME_TARGET_R5G6B5},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            words = pbe_words(&pds, target.gpu_va + 8192);
            CHECK(words[0] >> 28 == 3u && (words[0] >> 16 & 0x3ffu) == 31u &&
                  (words[0] & 0xffffu) == (stride_words[0] & 0xffffu) &&
                  words[2] == stride_words[2] && words[3] == stride_words[3]);
            /* An A8 stride target (rows of 64 bytes): MONO8, PACKMODE 8, and
             * LINESTRIDE (64 - 1) / 2; a twiddled A8 target is refused */
            {
                const struct poulsback_frame_buffer a8 = {
                    target.handle, 64,    target.gpu_va + 16384,
                    64u * 64u,     false, POULSBACK_FRAME_TARGET_A8};
                struct poulsback_frame_buffer twiddled_a8 = a8;
                begin_slot(w, &pds, &stream);
                CHECK(!prepared_draw_gpu(w, &smooth, &d));
                CHECK(!poulsback_frame_end(
                    w, &a8,
                    &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size},
                    &job));
                words = pbe_words(&pds, target.gpu_va + 16384);
                CHECK(words[0] >> 28 == 8u && (words[0] >> 16 & 0x3ffu) == 31u &&
                      words[2] == stride_words[2]);
                uint8_t a8_event[EVENT_BYTES];
                memcpy(a8_event, pds.map + event_at(&job), EVENT_BYTES);
                /* R8 (MONO8, rows of 64 bytes) and R8G8 (MONO16, rows of 128): PACKMODE 8 and 7,
                 * LINESTRIDE 31; their final emit selects SRCSEL 1 through the event's one link to
                 * a copy of its PIXELBE pair, so the event differs from A8's in that word only */
                for (unsigned k = 0; k < 2; k++) {
                    const struct poulsback_frame_buffer mono = {target.handle,
                                                                k ? 128u : 64u,
                                                                target.gpu_va + 16384,
                                                                k ? 128u * 64u : 64u * 64u,
                                                                false,
                                                                k ? POULSBACK_FRAME_TARGET_R8G8
                                                                  : POULSBACK_FRAME_TARGET_R8};
                    begin_slot(w, &pds, &stream);
                    CHECK(!prepared_draw_gpu(w, &smooth, &d));
                    CHECK(!poulsback_frame_end(
                        w, &mono,
                        &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size},
                        &job));
                    words = pbe_words(&pds, target.gpu_va + 16384);
                    CHECK(words[0] >> 28 == (k ? 7u : 8u) && (words[0] >> 16 & 0x3ffu) == 31u &&
                          words[2] == stride_words[2]);
                    /* A8's event names the program's own pair, the others the copy */
                    uint32_t want[EVENT_BYTES / 4u];
                    memcpy(want, a8_event, sizeof(want));
                    CHECK(want[4] == (1u << 21 | w->fs->words.tile_out[0]));
                    want[4] = 1u << 21 | w->fs->words.tile_out[1];
                    CHECK(w->fs->words.tile_out[0] != w->fs->words.tile_out[1] &&
                          !memcmp(pds.map + event_at(&job), want, sizeof(want)));
                }
                /* the copy, in the page of the state's programs: the event's own pair, only the
                 * final emit's SRCSEL (its high word's bits 5:3) set to 1 */
                {
                    const uint32_t *pair = sgx535_pixel_event.use_words + 4;
                    const uint64_t at = code_va(w->fs->words.tile_out[1], 1);
                    const struct poulsback_frame_bo *use = &w->fs->bo[SGX535_FRAME_FRAGMENT_CODE];
                    uint32_t copy[4];
                    CHECK(use->size == 4096u && at >= use->gpu_va &&
                          at + sizeof(copy) <= use->gpu_va + use->size);
                    memcpy(copy, use->map + (at - use->gpu_va), sizeof(copy));
                    CHECK(!memcmp(copy, pair, 12) && !(pair[3] & 0x38u) &&
                          copy[3] == (pair[3] | 1u << 3));
                }
                /* LINESTRIDE reaches 2048 pixels: 2048 is accepted and 2050 refused for R8 and
                 * R8G8 alike; twiddled R8 and R8G8 targets are refused */
                for (unsigned k = 0; k < 2; k++)
                    for (unsigned px = 2048; px <= 2050; px += 2) {
                        const uint32_t bytes = k ? 2u : 1u;
                        const struct poulsback_frame_buffer wide = {
                            target.handle,
                            px * bytes,
                            target.gpu_va,
                            px * bytes * 64u,
                            false,
                            k ? POULSBACK_FRAME_TARGET_R8G8 : POULSBACK_FRAME_TARGET_R8};
                        begin_slot(w, &pds, &stream);
                        CHECK(!prepared_draw_gpu(w, &smooth, &d));
                        const int e =
                            poulsback_frame_end(w, &wide,
                                                &(struct poulsback_frame_buffer){
                                                    depth.handle, 0, depth.gpu_va, depth.size},
                                                &job);
                        if (px == 2048) {
                            CHECK(!e);
                            words = pbe_words(&pds, target.gpu_va);
                            CHECK((words[0] >> 16 & 0x3ffu) == 1023u);
                        } else {
                            CHECK(e == -EINVAL);
                            poulsback_frame_abort(w);
                        }
                    }
                for (unsigned k = 0; k < 2; k++) {
                    const struct poulsback_frame_buffer twiddled = {
                        target.handle, 0,
                        target.gpu_va, 64u * 64u * 2u,
                        true,          k ? POULSBACK_FRAME_TARGET_R8G8 : POULSBACK_FRAME_TARGET_R8};
                    begin_slot(w, &pds, &stream);
                    CHECK(!prepared_draw_gpu(w, &smooth, &d));
                    CHECK(poulsback_frame_end(w, &twiddled,
                                              &(struct poulsback_frame_buffer){
                                                  depth.handle, 0, depth.gpu_va, depth.size},
                                              &job) == -EINVAL);
                    poulsback_frame_abort(w);
                }
                twiddled_a8.twiddled = true, twiddled_a8.stride = 0;
                begin_slot(w, &pds, &stream);
                CHECK(!prepared_draw_gpu(w, &smooth, &d));
                CHECK(poulsback_frame_end(w, &twiddled_a8,
                                          &(struct poulsback_frame_buffer){
                                              depth.handle, 0, depth.gpu_va, depth.size},
                                          &job) == -EINVAL);
                poulsback_frame_abort(w);
            }
            for (unsigned k = 0; k < 2; k++) {
                begin_slot(w, &pds, &stream);
                CHECK(!prepared_draw_gpu(w, &smooth, &d));
                CHECK(poulsback_frame_end(w,
                                          &(struct poulsback_frame_buffer){
                                              target.handle, k ? 126u : 64u, target.gpu_va,
                                              target.size, false, POULSBACK_FRAME_TARGET_R5G6B5},
                                          &(struct poulsback_frame_buffer){
                                              depth.handle, 0, depth.gpu_va, depth.size},
                                          &job) == -EINVAL);
                poulsback_frame_abort(w);
            }
            begin_slot(w, &pds, &stream);
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(poulsback_frame_end(
                      w,
                      &(struct poulsback_frame_buffer){target.handle, 0, target.gpu_va + 61440,
                                                       target.size - 61440, true},
                      &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size},
                      &job) == -EINVAL);
            poulsback_frame_abort(w);
        }
        /* A flat draw of a backend program takes the colour from TC0: its group's
         * MTE record has the header of the F32 family. */
        begin_slot(w, &pds, &stream);
        f.iteration[0] = 0x09d0000fu; /* TC0, F32, FLATSHADE vertex 2 */
        d.fragment = &f;
        d.flat = true;
        CHECK(!prepared_draw_gpu(w, &flat, &d));
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
        ta = ta_stream(&job) + TA_HEADER;
        memcpy(first, ta, 52);
        CHECK(word_at(word_at(state_task_va(first))) == 0xdd41u);
        check_pixel(first + 2, &f);
        /* A depth range: the draw's viewport in its record, so not the state
         * of the same draw without it. Both faces' ISP groups fit beside it
         * (16 dwords); with the draw's own output selects too they are split
         * (split_record_frames). */
        {
            static const uint32_t range[6] = {0x41800000u, 0x41800000u, 0x41800000u,
                                              0xc1800000u, 0x3f400000u, 0x3e800000u};
            struct poulsback_frame_fragment v = g, both = h;
            v.has_viewport = both.has_viewport = true;
            memcpy(v.viewport, range, sizeof(range));
            memcpy(both.viewport, range, sizeof(range));
            /* the least change of the depth translation alone, as a polygon offset makes */
            struct poulsback_frame_fragment deeper = v;
            uint32_t fourth[13];
            deeper.viewport[4]++;
            begin_slot(w, &pds, &stream);
            d.flat = false;
            d.fragment = &g;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            d.fragment = &v;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            d.fragment = &deeper;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            d.fragment = &both;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(poulsback_frame_draws(w) == 4);
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            ta = ta_stream(&job) + TA_HEADER;
            memcpy(first, ta, 52);
            memcpy(second, ta + 52, 52);
            memcpy(third, ta + 104, 52);
            memcpy(fourth, ta + 156, 52);
            CHECK(memcmp(first + 2, second + 2, 8) && memcmp(second + 2, third + 2, 8));
            check_pixel(first + 2, &g);
            check_pixel(second + 2, &v);
            check_pixel(third + 2, &deeper);
            check_pixel(fourth + 2, &both);
            CHECK(!poulsback_frame_draws(w)); /* none open */
        }
        /* A frame the TA window fills at 52 bytes a draw: the next is refused (the
         * frame is not split), and the frame's PDS words fit. */
        begin_slot(w, &pds, &stream);
        d.fragment = &g;
        uint32_t drawn = 0;
        while (!prepared_draw_gpu(w, &smooth, &d))
            ++drawn;
        CHECK(drawn == (TA_WINDOW - WINDOW_GPU_DRAW) / 52u + 1u);
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
        /* Varyings: texture coordinates of the draw's own, TC0 of
         * two components and TC1 of four (10 dwords: 48-byte vertices, four
         * per partition), then TC0 of three (32 bytes); each record selects
         * its own, so the second draw is not the first's state. */
        {
            const uint32_t own[2] = {0x0a001000u, 1u | 7u << 3}, three[2] = {0x07001000u, 3u};
            begin_slot(w, &pds, &stream);
            d.fragment = NULL;
            d.flat = false;
            d.tc_count = 1;
            d.tc[0] = 3;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL); /* no program */
            d.fragment = &f;
            d.tc[0] = 5;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL);
            d.tc_count = POULSBACK_FRAME_TCS + 1u;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL);
            f.iteration[0] = 0x0dc0a00fu;
            d.tc_count = 2;
            d.tc[0] = 2;
            d.tc[1] = 4;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            d.tc_count = 1;
            d.tc[0] = 3;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            ta = ta_stream(&job) + TA_HEADER;
            memcpy(first, ta, 52);
            memcpy(second, ta + 52, 52);
            check_pixel_outputs(first + 2, &f, own);
            check_pixel_outputs(second + 2, &f, three);
            CHECK(memcmp(first + 2, second + 2, 8));
            check_indexlist(
                first + 8, 6, ibo.gpu_va + 64, 0,
                (struct poulsback_frame_gpu_element[]){{vbo.handle, vbo.gpu_va + 16, 4, 32},
                                                       {vbo.handle, vbo.gpu_va + 32, 4, 32}},
                2, &colour, 10);
            check_indexlist(
                second + 8, 6, ibo.gpu_va + 64, 0,
                (struct poulsback_frame_gpu_element[]){{vbo.handle, vbo.gpu_va + 16, 4, 32},
                                                       {vbo.handle, vbo.gpu_va + 32, 4, 32}},
                2, &colour, 7);
            d.tc_count = 0;
        }
        /* User clip planes: K dwords end the vertex and PLANE0..K-1 join the selects, with or
         * without texture coordinates (VTXSIZE counts them, the partition follows it); more
         * than 8, or planes without a fragment program to carry the selects, are refused. */
        {
            const uint32_t planes_only[2] = {0x06001003u, 0u};
            const uint32_t with_tc[2] = {0x0a001007u, 3u}, eight[2] = {0x0c0010ffu, 0u};
            const struct poulsback_frame_gpu_element e2[2] = {{vbo.handle, vbo.gpu_va + 16, 4, 32},
                                                              {vbo.handle, vbo.gpu_va + 32, 4, 32}};
            begin_slot(w, &pds, &stream);
            d.fragment = &f;
            d.flat = false;
            d.clip_planes = 9;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL);
            d.fragment = NULL;
            d.clip_planes = 1;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL);
            d.fragment = &f;
            d.clip_planes = 2;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            d.tc_count = 1;
            d.tc[0] = 3;
            d.clip_planes = 3;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            d.tc_count = 0;
            d.clip_planes = 8;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            d.clip_planes = 0;
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            ta = ta_stream(&job) + TA_HEADER;
            memcpy(first, ta, 52);
            memcpy(second, ta + 52, 52);
            memcpy(third, ta + 104, 52);
            check_pixel_outputs(first + 2, &f, planes_only);
            check_pixel_outputs(second + 2, &f, with_tc);
            check_pixel_outputs(third + 2, &f, eight);
            check_indexlist(first + 8, 6, ibo.gpu_va + 64, 0, e2, 2, &colour, 6);
            check_indexlist(second + 8, 6, ibo.gpu_va + 64, 0, e2, 2, &colour, 10);
            check_indexlist(third + 8, 6, ibo.gpu_va + 64, 0, e2, 2, &colour, 12);
            CHECK(memcmp(first + 2, second + 2, 8) && memcmp(second + 2, third + 2, 8));
        }
        /* An EDGETRIS list (polygon mode LINE or POINT): VDM type 5 with the count in shorts,
         * four per triangle; a count that is not a multiple of four, 32-bit indices, or a
         * points or lines flag with it are refused. Word 2 and the vertex PDS
         * stay a triangle list's. */
        {
            const struct poulsback_frame_gpu_element e2[2] = {{vbo.handle, vbo.gpu_va + 16, 4, 32},
                                                              {vbo.handle, vbo.gpu_va + 32, 4, 32}};
            begin_slot(w, &pds, &stream);
            d.edges = true;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL); /* 6 shorts */
            d.count = 8;
            d.index32 = true;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL);
            d.index32 = false;
            d.lines = true;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL);
            d.lines = false;
            d.points = true;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL);
            d.points = false;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            ta = ta_stream(&job) + TA_HEADER;
            memcpy(first, ta, 52);
            check_indexlist(first + 8, 5u << 26 | 8u, ibo.gpu_va + 64, 0, e2, 2, &colour, 8);
            d.edges = false;
            d.count = 6;
        }
        /* The draws a vertex of 4 + varyings + point size + K dwords has (the vertex program tests link
         * these layouts and read K = 1, 2 and 6 planes back as the last K dwords): VTXSIZE is that
         * count, the PLANE bits are the packed 0..K-1, the varyings' sizes and the point flag are
         * as without planes, and the index list's vertex size follows. */
        {
            static const struct {
                uint32_t tc_count, tc, planes, selects[2], dwords;
                bool points;
            } rows[] = {
                /* solid: POSITION alone */
                {0, 0, 1, {0x05001001u, 0}, 5, false},
                {0, 0, 2, {0x06001003u, 0}, 6, false},
                {0, 0, 6, {0x0a00103fu, 0}, 10, false},
                /* colour: a varying of four components */
                {1, 4, 1, {0x09001001u, 7}, 9, false},
                {1, 4, 2, {0x0a001003u, 7}, 10, false},
                {1, 4, 6, {0x0e00103fu, 7}, 14, false},
                /* a varying of two components and the point size */
                {1, 2, 1, {0x08001101u, 1}, 8, true},
                {1, 2, 2, {0x09001103u, 1}, 9, true},
                {1, 2, 6, {0x0d00113fu, 1}, 13, true},
            };
            const struct poulsback_frame_gpu_element e2[2] = {{vbo.handle, vbo.gpu_va + 16, 4, 32},
                                                              {vbo.handle, vbo.gpu_va + 32, 4, 32}};
            for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
                begin_slot(w, &pds, &stream);
                d.fragment = &f;
                d.flat = false;
                d.tc_count = rows[i].tc_count;
                d.tc[0] = (uint8_t)rows[i].tc;
                d.points = rows[i].points;
                d.clip_planes = (uint8_t)rows[i].planes;
                CHECK(!prepared_draw_gpu(w, &smooth, &d));
                CHECK(!poulsback_frame_end(
                    w,
                    &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va,
                                                     target.size},
                    &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size},
                    &job));
                ta = ta_stream(&job) + TA_HEADER;
                memcpy(first, ta, 52);
                check_pixel_outputs(first + 2, &f, rows[i].selects);
                /* a points list is primitive 2 of the INDEXLIST's word 0 */
                check_indexlist(first + 8, (rows[i].points ? 2u << 26 : 0u) | 6u, ibo.gpu_va + 64,
                                0, e2, 2, &colour, rows[i].dwords);
            }
            d.tc_count = 0;
            d.points = false;
            d.clip_planes = 0;
        }
        /* Texture reads: the read's iteration a DOUTT of its words in the
         * pixel PDS, the BO sampled in the frame's list; other words another
         * state; a mask past the iterations or too many BOs refused. */
        {
            struct poulsback_frame_bo tex;
            struct poulsback_frame_fragment t = f;
            uint32_t zls = 0, plain = 0;
            for (uint32_t i = 0; i < job.raster_count; i++) /* the last frame's: no load */
                if (job.raster[i].offset == 0x480)
                    plain = job.raster[i].value;
            CHECK((plain & 0x004000d0u) == 0x004000d0u && !(plain & 0x00200026u));
            CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &tex));
            t.iteration_count = 2;
            t.iteration[1] = 0x0c00f100u; /* TEXISSUE TC0, TEXPROJ RHW, no USE issue */
            t.texture_mask = 2;
            t.texture[1].word[0] = 0x5a5a0001u, t.texture[1].word[1] = 0x5a5a0002u,
            t.texture[1].word[2] = 0x5a5a0003u;
            t.texture_bo_count = 1;
            t.texture_bo[0] = tex.handle;
            begin_slot(w, &pds, &stream);
            d.fragment = &t;
            d.tc_count = 1;
            d.tc[0] = 2;
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            poulsback_frame_load(w, NULL, NULL); /* the render loads its depth and stencil */
            t.texture[1].word[2] = 0x5a5a0004u;
            t.generation++; /* its words changed */
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            t.texture_mask = 4;
            CHECK(prepared_draw_gpu(w, &smooth, &d) == -EINVAL);
            t.texture_mask = 2;
            CHECK(!prepare_gpu(w, &smooth, &d));
            t.texture_bo_count = POULSBACK_FRAME_FRAGMENT_TEXTURES + 1u;
            CHECK(poulsback_frame_draw_gpu(w, &smooth, &d) == -EINVAL);
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            CHECK(listed(&job, tex.handle));
            /* ZLSCTL: the frame's store, and the load (SLOADEN, ZLOADEN,
             * FORCEZLOAD, LOADMASK) */
            for (uint32_t i = 0; i < job.raster_count; i++)
                if (job.raster[i].offset == 0x480)
                    zls = job.raster[i].value;
            CHECK((zls & 0x004000d0u) == 0x004000d0u && (zls & 0x00200026u) == 0x00200026u);
            CHECK(pds_holds(0x5a5a0001u) && pds_holds(0x5a5a0002u) && pds_holds(0x5a5a0003u) &&
                  pds_holds(0x5a5a0004u));
            /* the loading render opens with the mask entry instead of the depth clear, then
             * the draws */
            {
                uint32_t mask_entry[TA_HEADER / 4u];
                memcpy(mask_entry, ta_stream(&job), sizeof(mask_entry));
                CHECK(!memcmp(mask_entry, w->fs->words.mask, TA_HEADER) &&
                      memcmp(mask_entry, header_words, TA_HEADER));
                CHECK(mask_entry[1] == header_words[1] && mask_entry[2] == header_words[2] &&
                      mask_entry[5] == header_words[5] && mask_entry[0] != header_words[0]);
            }
            ta = ta_stream(&job) + TA_HEADER;
            memcpy(first, ta, 52);
            memcpy(second, ta + 52, 52);
            CHECK(memcmp(first + 2, second + 2, 8)); /* two states */
            /* the target sampled (the load draw): listed once, as written */
            t.texture_bo[0] = target.handle;
            t.texture_bo_count = 1;
            begin_slot(w, &pds, &stream);
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            {
                unsigned listings = 0;
                for (uint32_t i = 0; i < job.bo_count; i++)
                    listings += job.bos[i].handle == target.handle;
                CHECK(listings == 1);
            }
            d.tc_count = 0;
            d.fragment = &f;
        }
        /* The pixel PDS program takes 24 outputs (the task, each iteration, each texture read):
         * a plain iteration and eleven texture reads are 24, planned and drawn; twelve texture
         * reads are 25, refused by the space plan and by the descriptor (-EINVAL, as a mask past
         * the iterations is) before the builder could refuse and skip the draw. */
        {
            struct poulsback_frame_bo tex;
            struct poulsback_frame_fragment t = f;
            struct poulsback_frame_plan planned;
            struct poulsback_frame_prepare item = {.shape = &smooth, .gpu = &d};
            const struct poulsback_frame_space one = {
                .items = &item, .item_count = 1, .objects = 1};
            CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &tex));
            t.iteration_count = POULSBACK_FRAME_FRAGMENT_ITERATIONS;
            for (uint32_t k = 0; k < t.iteration_count; k++) {
                t.iteration[k] = k ? 0x0c00f100u : 0x0dc0a00fu; /* TEXISSUE TC0, no USE issue */
                t.texture[k].word[0] = 0x5b5b0000u + k, t.texture[k].word[1] = 0x5c5c0000u + k,
                t.texture[k].word[2] = 0x5d5d0000u + k;
            }
            t.texture_mask = 0xffeu;
            t.texture_bo_count = 1;
            t.texture_bo[0] = tex.handle;
            begin_slot(w, &pds, &stream);
            d.fragment = &t;
            d.tc_count = 1;
            d.tc[0] = 2;
            CHECK(sgx535_pixel_pds_outputs(t.iteration_count, t.texture_mask) ==
                  SGX535_PIXEL_PDS_MAX_OUTPUTS);
            CHECK(poulsback_frame_space_plan(w, &one, &planned));
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            CHECK(!prepare_gpu(w, &smooth, &d));
            t.texture_mask = 0xfffu;
            t.generation++;
            CHECK(sgx535_pixel_pds_outputs(t.iteration_count, t.texture_mask) ==
                  SGX535_PIXEL_PDS_MAX_OUTPUTS + 1u);
            CHECK(!poulsback_frame_space_plan(w, &one, &planned));
            CHECK(poulsback_frame_draw_gpu(w, &smooth, &d) == -EINVAL);
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            d.tc_count = 0;
            d.fragment = &f;
        }
    }
    /* Frames whose draws each bring a new pixel program (relinked variants):
     * the places never run out mid-frame, the chunks are emptied at a
     * frame's first preparation. */
    {
        static const uint32_t fs_words[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
        unsigned idles = idle_calls;
        for (unsigned frame = 0; frame < 50; frame++) {
            begin_slot(w, &pds, &stream);
            for (unsigned k = 0; k < 12; k++) {
                struct poulsback_frame_fragment fresh = {(UINT64_C(1) << 62) | (frame * 12u + k),
                                                         fs_words,
                                                         2,
                                                         2,
                                                         0,
                                                         4,
                                                         1,
                                                         {0x0dc0a00fu},
                                                         constants,
                                                         3};
                d = (struct poulsback_frame_gpu_draw){
                    .program = &colour,
                    .fragment = &fresh,
                    .element_count = 2,
                    .element = {{vbo.handle, vbo.gpu_va + 16, 4, 32},
                                {vbo.handle, vbo.gpu_va + 32, 4, 32}},
                    .constants = constants,
                    .constant_count = 5,
                    .index_handle = ibo.handle,
                    .index_address = ibo.gpu_va + 64,
                    .count = 6,
                    .color = true};
                CHECK(!prepared_draw_gpu(w, &smooth, &d));
            }
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
        }
        CHECK(idle_calls > idles); /* emptied, between frames */
    }
    /* The quick answer in an open frame says yes only where the plan does, with at least its figures:
     * a preparation refuses at the plan's own point, whichever of the TA window, the stream, the
     * PDS area and the BOs runs out first, and most draws before it take the quick answer. */
    {
        enum { WINDOW, STREAM, PDS, BOS, LIMITS };
        for (unsigned limit = 0; limit < LIMITS; limit++) {
            static const uint32_t fs_words[4] = {0x11111111u, 0x22222222u, 0x33333333u,
                                                 0x44444444u};
            struct poulsback_frame_fragment pixel = {
                (UINT64_C(1) << 62) | 5000u, fs_words, 2, 2, 0, 4, 1, {0x0dc0a00fu}, constants, 3};
            const struct poulsback_frame_prepare item = {.shape = &smooth, .gpu = &d};
            const struct poulsback_frame_space one = {.items = &item,
                                                      .item_count = 1,
                                                      .objects = 1,
                                                      .stream_bytes = limit == STREAM ? 5003u : 0u};
            struct poulsback_frame_plan planned;
            /* a slot whose PDS area runs out before the window */
            struct poulsback_frame_bo slot = pds;
            struct poulsback_frame_gpu_program vertex = colour;
            uint32_t most_stream, most_pds, n = 0, quick = 0;
            slot.size = limit == PDS ? 128u << 10 : pds.size;
            d.program = &vertex, d.fragment = &pixel;
            if (limit == PDS ||
                limit == STREAM) /* each draw the most: a pixel state in two records */
                d.tc_count = 1, d.tc[0] = 4, pixel.isp_groups = 0x3f, pixel.has_viewport = true;
            begin_slot(w, &slot, &stream);
            for (;; n++) {
                if (limit == BOS)
                    d.index_handle = 100000u + n;
                const bool room = poulsback_frame_space_plan(w, &one, &planned);
                const bool yes = poulsback_frame_space_quick(w, &one, &most_stream, &most_pds);
                if (yes) {
                    CHECK(room && poulsback_frame_quick_agrees(w, &planned, most_stream, most_pds));
                    CHECK(!poulsback_frame_quick_agrees(w, &planned, planned.stream_bytes - 1u,
                                                        most_pds));
                    CHECK(!poulsback_frame_quick_agrees(w, &planned, most_stream,
                                                        planned.gpu_pds_bytes - 1u));
                }
                quick += yes;
                CHECK(poulsback_frame_prepare(w, &one, &item, 1) ==
                      (room ? 0 : POULSBACK_PREPARE_NO_FIT));
                if (!room)
                    break;
                if (limit == STREAM) {
                    void *cpu;
                    uint64_t va;
                    uint32_t handle;
                    CHECK(!poulsback_frame_stream(w, 5000, 4, &cpu, &va, &handle));
                }
                CHECK(!poulsback_frame_draw_gpu(w, &smooth, &d));
            }
            CHECK(n > 20u && quick < n && quick + 8u >= n);
            poulsback_frame_discard(w);
            d.index_handle = ibo.handle;
            /* a program the frame does not hold yet is the plan's: the quick answer once placed */
            begin_slot(w, &pds, &stream);
            CHECK(!poulsback_frame_space_quick(w, &one, &most_stream, &most_pds));
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            if (limit & 1u)
                vertex.id += (UINT64_C(1) << 61) + limit;
            else
                pixel.id += 1u + limit, pixel.generation++;
            CHECK(!poulsback_frame_space_quick(w, &one, &most_stream, &most_pds));
            CHECK(poulsback_frame_space_plan(w, &one, &planned) &&
                  !poulsback_frame_quick_agrees(w, &planned, UINT32_MAX, UINT32_MAX));
            CHECK(!poulsback_frame_prepare(w, &one, &item, 1));
            CHECK(poulsback_frame_space_quick(w, &one, &most_stream, &most_pds));
            poulsback_frame_discard(w);
            d.program = &colour, d.tc_count = 0;
        }
        /* every kind of BO a draw brings, each new to the frame: two elements, the index buffer,
         * two vertex and two fragment textures and the caller's three. Both answers turn at the
         * same number of free places. */
        const struct poulsback_frame_gpu_draw plain = d;
        struct poulsback_frame_fragment sampled = {(UINT64_C(1) << 62) | 5100u,
                                                   (const uint32_t[4]){1, 2, 3, 4},
                                                   2,
                                                   2,
                                                   0,
                                                   4,
                                                   1,
                                                   {0x0dc0a00fu},
                                                   constants,
                                                   3};
        const struct poulsback_frame_prepare item = {.shape = &smooth, .gpu = &d};
        const struct poulsback_frame_space one = {
            .items = &item, .item_count = 1, .objects = 1, .anonymous_bos = 3};
        struct poulsback_frame_plan planned;
        uint32_t most_stream, most_pds;
        for (uint32_t left = 0; left <= 11u; left++) {
            d = plain, d.fragment = &sampled, sampled.texture_bo_count = 0;
            begin_slot(w, &pds, &stream);
            CHECK(!prepared_draw_gpu(w, &smooth, &d));
            while (w->extra_count < frame_extra_limit(w) - left)
                w->extra[w->extra_count] = 200000u + w->extra_count, w->extra_count++;
            d.element[0].handle = 300000u, d.element[1].handle = 300001u;
            d.index_handle = 300002u;
            d.texture_bo[0] = 300003u, d.texture_bo[1] = 300004u, d.texture_bo_count = 2;
            sampled.texture_bo[0] = 300005u, sampled.texture_bo[1] = 300006u;
            sampled.texture_bo_count = 2;
            CHECK(d.element_count == 2u);
            CHECK(poulsback_frame_space_quick(w, &one, &most_stream, &most_pds) == (left >= 10u));
            CHECK(poulsback_frame_space_plan(w, &one, &planned) == (left >= 10u));
            poulsback_frame_discard(w);
        }
        d = plain;
    }
    /* A CPU-shaded draw with ISP words of its own (the stencil
     * object): the group's STATE, the draw's after it, then the rest of the
     * entry as without them. */
    {
        static const uint32_t isp[6] = {0x01f00307u, 0, 0x0e02ffffu};
        struct poulsback_frame_vertices in = {.count = 3, .clip = cpu_vertices[0]};
        uint32_t plain[7], own[9];
        for (unsigned k = 0; k < 2; k++) {
            begin_slot(w, &pds, &stream);
            in.isp_groups = k ? 7u : 0u, in.isp = k ? isp : NULL;
            CHECK(!prepared_draw(w, &solid, &in));
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
            memcpy(k ? own : plain, ta_stream(&job) + TA_HEADER, k ? 36 : 28);
        }
        CHECK(!memcmp(plain, own, 8) && !memcmp(plain + 2, own + 4, 20));
        check_isp_state(own + 2, 7, isp);
        in.isp_groups = 6; /* no ISPA */
        begin_slot(w, &pds, &stream);
        CHECK(prepared_draw(w, &solid, &in) == -EINVAL);
        poulsback_frame_abort(w);
    }
    /* Unchanged planes (docs/internals/mesa/frames.md#unchanged-depth): a job that loads its depth stores it
     * only when a draw may write depth or stencil. ISPA LESS with NO_DEPTH_WRITE (glDepthMask
     * off), the same with the write, a stencil face (C present) with KEEP ops and with REPLACE
     * under its write mask, a draw taking its group's words (counted as writing), and the
     * unwritten draw in a job that loads nothing or that loads a chain's scratch and stores the
     * attachment: those store. A discarded depth (NO_DEPTH_STORE) stores nothing, written or not.
     * Each skip needs a kernel that splits a job without store bits (NOSTORE_SPLIT): on an older
     * one every row stores, its ZLSCTL the same word but for the store bits. */
    {
        enum { STORE = 0x004000d0, LOAD = 0x00200026 };
        static const uint32_t tested[6] = {0x00500200u}, written[6] = {0x00400200u},
                              keep[6] = {0x01d00300u, 0, 0x0e00ffffu},
                              replace[6] = {0x01d00300u, 0, 0x0e02ffffu};
        static const struct {
            const uint32_t *isp;
            uint32_t groups;
            bool load, chain, discard, store;
        } rows[] = {
            {tested, 3, true, false, false, false}, {written, 3, true, false, false, true},
            {keep, 7, true, false, false, false},   {replace, 7, true, false, false, true},
            {NULL, 0, true, false, false, true},    {tested, 3, false, false, false, true},
            {tested, 3, true, true, false, true},   {written, 3, true, false, true, false},
            {written, 3, true, true, true, false},
        };
        const unsigned count = sizeof(rows) / sizeof(rows[0]);
        uint32_t skipping[sizeof(rows) / sizeof(rows[0])];
        const uint64_t bytes = poulsback_frame_scratch_bytes(256u, 256u, false);
        struct poulsback_frame_bo scratch;
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH, bytes, &scratch));
        /* job n of a chain: it loads the scratch and stores the attachment */
        const struct poulsback_frame_depth_chain chain = {scratch.handle, bytes, 256u, 256u,
                                                          false,          true,  false};
        struct poulsback_frame_vertices in = {.count = 3, .clip = cpu_vertices[0]};
        for (unsigned n = 0; n < 2 * count; n++) {
            const unsigned r = n % count;
            const bool nostore = n < count; /* each row with NOSTORE_SPLIT, then without */
            begin_slot(w, &pds, &stream);
            *poulsback_frame_use(w) = (struct poulsback_frame_use){0}; /* as the context does */
            if (rows[r].load)
                poulsback_frame_load(w, NULL, NULL);
            in.isp_groups = rows[r].groups, in.isp = rows[r].isp;
            CHECK(!prepared_draw(w, &solid, &in));
            CHECK(w->use.zs_written == (rows[r].isp != tested && rows[r].isp != keep));
            CHECK(!poulsback_frame_end(
                w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
                &(struct poulsback_frame_buffer){
                    depth.handle, 0, depth.gpu_va, depth.size, .no_depth_store = rows[r].discard,
                    .nostore_split = nostore, .chain = rows[r].chain ? &chain : NULL},
                &job));
            const uint32_t zls = raster_value(&job, 0x480);
            CHECK(!rows[r].load || (zls & 4u)); /* ZLOADEN */
            CHECK((zls & STORE) == (rows[r].store || !nostore ? STORE : 0u));
            if (nostore)
                skipping[r] = zls;
            else
                CHECK(zls == (skipping[r] | STORE));
        }
        fake_free(NULL, &scratch);
    }
    {
        const struct poulsback_frame_gpu_draw solid_draw = {
            .program = &position,
            .element_count = 1,
            .element = {{vbo.handle, vbo.gpu_va, 4, 16}},
            .constants = constants,
            .constant_count = 3,
            .index_handle = ibo.handle,
            .index_address = ibo.gpu_va + 64,
            .count = 3,
        };
        for (unsigned side = 32; side <= 128; side *= 2)
            mip_chain_frame(w, &pds, &stream, &solid_draw, side);
        sampled_load_frame(w, &pds, &stream, &solid_draw, 256, 1024, 0x6c0ff0ffu, false);
        sampled_load_frame(w, &pds, &stream, &solid_draw, 300, 1280, 0x6c12b12bu, false);
        sampled_load_frame(w, &pds, &stream, &solid_draw, 512, 2048, 0x6c1ff1ffu, true);
        mixed_height_frame(w, &pds, &stream, &solid_draw, 256, 192);
        mixed_height_frame(w, &pds, &stream, &solid_draw, 192, 256);
        mixed_axes_frame(w, &pds, &stream, &solid_draw);
        depth_chain_frames(w, &pds, &stream, &solid_draw);
        region_frames(w, &pds, &stream, &solid_draw);
        region_sampled_frames(w, &pds, &stream, &solid_draw);
        mixed_level_frames(w, &pds, &stream, &solid_draw);
        region_offset_frames(w, &pds, &stream, &solid_draw);
        depth_load_store_flags(w, &pds, &stream, &solid_draw);
        zfree_frames(w, &pds, &stream, &solid_draw);
        multi_context_depth_sharing(w, &pds, &stream, &solid_draw);
    }
    /* Eight live inputs and POSITION alone: the output partition must fit
     * the fourteen input instances, even though sixteen outputs fit storage. */
    const unsigned live_inputs[] = {8, 9, 16, 17, 29, 32};
    const unsigned high_temps[] = {
        0, 34, SGX535_VERTEX_USUAL_TEMPS, SGX535_VERTEX_USUAL_TEMPS + 1u, 63, SGX535_VERTEX_TEMPS};
    for (unsigned form = 0; form < 6u * ARRAY_SIZE(high_temps); form++) {
        unsigned inputs = live_inputs[form / ARRAY_SIZE(high_temps)],
                 high = high_temps[form % ARRAY_SIZE(high_temps)];
        struct sgx535_vertex_instruction ir[128] = {{0}};
        struct sgx535_vertex_code encoded;
        for (unsigned c = 0; c < 4; c++)
            for (unsigned i = 0; i < inputs; i++) {
                unsigned k = inputs * c + i;
                ir[k] = (struct sgx535_vertex_instruction){
                    .opcode = SGX535_VERTEX_MAD,
                    .output = i + 1u == inputs ? (int8_t)c : -1,
                    .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u * i + c)},
                               {SGX535_VERTEX_CONSTANT, 0, 0, 2},
                               {i ? SGX535_VERTEX_VALUE : SGX535_VERTEX_CONSTANT, 0, 0,
                                i ? (uint16_t)(k - 1u) : 1u}}};
            }
        CHECK(sgx535_vertex_encode(ir, 4u * inputs, 4, &encoded) == SGX535_VERTEX_OK);
        if (high)
            encoded = many_temps(high);
        const struct poulsback_frame_gpu_program live = {1000u + form, encoded.words,
                                                         encoded.instruction_count, encoded.temps};
        d = (struct poulsback_frame_gpu_draw){.program = &live,
                                              .element_count = 8,
                                              .constants = constants,
                                              .constant_count = 3,
                                              .index_handle = ibo.handle,
                                              .index_address = ibo.gpu_va + 64,
                                              .count = 3};
        if (inputs == 8) {
            for (unsigned i = 0; i < 8; i++)
                d.element[i] =
                    (struct poulsback_frame_gpu_element){vbo.handle, vbo.gpu_va + 16u * i, 4, 128};
        } else {
            d.element_count = (inputs + 3u) / 4u;
            for (unsigned i = 0; i < d.element_count; i++) {
                unsigned remaining = inputs - 4u * i;
                d.element[i] = (struct poulsback_frame_gpu_element){
                    vbo.handle, vbo.gpu_va + 64u * i, remaining < 4u ? 4u * remaining : 16u,
                    16u * inputs};
            }
        }
        begin_slot(w, &pds, &stream);
        CHECK(!prepared_draw_gpu(w, &solid, &d));
        CHECK(!poulsback_frame_end(
            w, &(struct poulsback_frame_buffer){target.handle, 256, target.gpu_va, target.size},
            &(struct poulsback_frame_buffer){depth.handle, 0, depth.gpu_va, depth.size}, &job));
        memcpy(entry, ta_stream(&job) + TA_HEADER, 44);
        check_indexlist(entry + 6, 3, d.index_address, 0, d.element, d.element_count, &live, 4);
        /* more than 48 temporaries: three instances in 192, and no fourth vertex in the
         * partition */
        CHECK(high <= SGX535_VERTEX_USUAL_TEMPS || (entry[8] >> 28 == 2u && entry[9] >> 28 == 2u));
    }
    poulsback_frame_writer_destroy(w);
    prepared_mixed_frame();
    prepared_gpu_pair();
    named_constants_frame();
    vertex_texture_bos();
    unsplit_rows_digest();
    long_program_placement();
    split_record_frames();
    payload_slot_isolation();
    isolated_mip_frames();
    frame_use_record();
    printf("poulsback-frame-gpu: %u checks\n", checks);
    return 0;
}
