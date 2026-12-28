// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The shared USSE encoder against pinned words (--dump prints the words and their text), and
 * the raw-word sequences it assembles, which the USSE model (sgx535_use_sim.c) then runs.
 * No GPU execution is implied. */
#include "sgx535_use_encode.h"
#include "sgx535_use_sim.c" /* the model, compiled with the test */
#include <stdio.h>
#include <string.h>

static unsigned failures;
#define EXPECT(x)                                                                                  \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)
#define EXPECT_RUN(sim, x)                                                                         \
    do {                                                                                           \
        if (!(x))                                                                                  \
            fprintf(stderr, "error: %s\n", (sim).error);                                           \
        EXPECT(x);                                                                                 \
    } while (0)

#define R(n) {SGX535_USE_R, n, 0}
#define O(n) {SGX535_USE_O, n, 0}
#define PA(n) {SGX535_USE_PA, n, 0}
#define SA(n) {SGX535_USE_SA, n, 0}
#define C(n) {SGX535_USE_C, n, 0}
#define G(n) {SGX535_USE_G, n, 0}
#define IMM(n) {SGX535_USE_IMM, n, 0}
#define NEG(b, n) {SGX535_USE_##b, n, SGX535_USE_NEG}
#define ABS(b, n) {SGX535_USE_##b, n, SGX535_USE_ABS}
#define NONE {SGX535_USE_R, 0, 0}

struct encoded {
    struct sgx535_use_instruction in;
    uint32_t w0, w1;
    const char *text; /* tools/usse535_decode.py's text for w0, w1 */
};

#define OP(o, ...) {.opcode = SGX535_USE_##o, __VA_ARGS__}
static const struct encoded cases[] = {
#include "sgx535_use_encode_cases.inc"
};

/* Instructions the encoder must refuse. */
static const struct sgx535_use_instruction refused[] = {
    OP(FMAD, .dst = R(124), .src = {R(0), R(0), R(0)}),
    OP(FMAD, .dst = R(1), .src = {SA(0), R(0), R(0)}), /* src0 has no extension */
    OP(FDSX, .dst = R(1), .src = {NONE, R(2), R(3)}),  /* sources differ */
    OP(FDSX, .dst = R(1), .src = {NONE, SA(2), SA(2)}),
    OP(FRCP, .dst = R(1), .src = {NONE, R(2), R(3)}),
    OP(MOV, .dst = R(1), .src = {NONE, NEG(R, 2), NONE}),
    /* the tested source has no extension; no modifiers, and four tests alone */
    OP(MOVC, .test = SGX535_USE_TEST_LT, .dst = R(1), .src = {SA(0), R(2), R(3)}),
    OP(MOVC, .test = SGX535_USE_TEST_LT, .dst = R(1), .src = {NEG(R, 0), R(2), R(3)}),
    OP(MOVC, .test = SGX535_USE_TEST_LT, .dst = R(1), .src = {R(0), NEG(R, 2), R(3)}),
    OP(MOVC, .test = SGX535_USE_TEST_LT, .dst = R(1), .src = {R(0), R(2), ABS(R, 3)}),
    OP(MOVC, .test = SGX535_USE_TEST_GT, .dst = R(1), .src = {R(0), R(2), R(3)}),
    OP(MOVC, .test = SGX535_USE_TEST_LE, .dst = R(1), .src = {R(0), R(2), R(3)}),
    OP(TEST, .test = 6, .src = {NONE, R(1), R(2)}),
    OP(TEST, .end = 1, .src = {NONE, R(1), R(2)}),
    OP(PCKU8F32, .mask = 7, .dst = O(0), .src = {NONE, R(0), R(1)}),
    /* F16 halves start at byte 0 or 2; an F16 destination is written whole (mask 15) */
    OP(PCKU8F16, .mask = 3, .lane1 = 1, .dst = O(0), .src = {NONE, R(0), R(1)}),
    OP(PCKU8F16, .mask = 3, .lane2 = 3, .dst = O(0), .src = {NONE, R(0), R(1)}),
    OP(UNPCKF16U8, .mask = 3, .dst = R(0), .src = {NONE, PA(0), PA(0)}),
    OP(UNPCKF16U8, .mask = 12, .dst = R(0), .src = {NONE, PA(0), PA(0)}),
    OP(UNPCKF16U8, .mask = 15, .lane1 = 4, .dst = R(0), .src = {NONE, PA(0), PA(0)}),
    OP(UNPCKF16U8, .mask = 15, .dst = R(0), .src = {NONE, NEG(PA, 0), PA(0)}),
    OP(FMAD16, .dst = R(1), .src = {SA(0), R(0), R(0)}), /* src0 has no extension */
    OP(SMP, .dst = O(0), .src = {R(0), SA(3), NONE}),
    OP(SMP, .end = 1, .dst = R(0), .src = {R(0), SA(3), NONE}),
    OP(SOP2, .dst = O(0), .src = {NONE, PA(64), O(0)}),
    OP(AND, .pred = 7, .dst = R(1), .src = {NONE, R(2), R(3)}), /* EPRED Pn */
    OP(BR, .immediate = 0x1000),
    OP(LIMM, .dst = SA(1)),
    OP(LIMM, .pred = 1, .dst = R(1)),
    OP(LIMM, .syncs = 1, .dst = R(1)),
    OP(LIMM, .repeat = 2, .dst = R(1)),
    OP(LIMM, .dst = R(1), .src = {NONE, R(2), NONE}),
    OP(IDF, .drc = 4),
    OP(IDF, .pred = 1),
    OP(IDF, .end = 1),
    OP(IDF, .dst = R(1)),
    /* FDPC: planes 1-8, and at least two iterations */
    OP(FDP, .repeat = 2, .clip_plane = 9, .dst = O(5), .src = {NONE, R(2), C(52)}),
    OP(FDP, .repeat = 1, .clip_plane = 1, .dst = O(5), .src = {NONE, R(2), C(52)}),
    OP(FMAD, .repeat = 2, .clip_plane = 1, .dst = R(1), .src = {R(2), R(3), R(4)}),
    OP(MOV, .clip_plane = 1, .dst = R(1), .src = {NONE, R(2), NONE}),
    {.opcode = 200},
};

/* ---- sequences of raw words ---- */

struct line {
    uint32_t w0, w1;
    const char *text; /* the model's text (sgx535_sim_text) */
};
struct sequence {
    enum sgx535_use_status (*build)(uint32_t *words);
    unsigned count;
    struct line line[5];
};
/* fetch4 is the constant-memory read the vertex and fragment backends emit: its first
 * two instructions are the local forms' too. */
static enum sgx535_use_status fetch4_pa(uint32_t *w)
{
    return sgx535_use_fetch4(w, 0, 4, SGX535_USE_PA, 2, 1, true);
}
static enum sgx535_use_status fetch4_r(uint32_t *w)
{
    return sgx535_use_fetch4(w, 9, 12, SGX535_USE_R, 3, 7, true);
}
static enum sgx535_use_status fetch4_sa(uint32_t *w)
{
    return sgx535_use_fetch4(w, 20, 21, SGX535_USE_SA, 5, 127, true);
}
static enum sgx535_use_status fetch4_invalid(uint32_t *w)
{
    return sgx535_use_fetch4(w, 0, 4, SGX535_USE_PA, 2, 1, false);
}
static enum sgx535_use_status index_pa(uint32_t *w)
{
    return sgx535_use_index(w, 4, SGX535_USE_PA, 2, 1, true);
}
static enum sgx535_use_status local(uint32_t *w, bool store, unsigned base_bank, unsigned base,
                                    bool skipinv)
{
    const struct sgx535_use_local x = {store, 3, 5, 4, 6, {(uint8_t)base_bank, (uint8_t)base, 0}};
    return sgx535_use_local(w, &x, skipinv);
}
static enum sgx535_use_status load_temp(uint32_t *w)
{
    return local(w, false, SGX535_USE_R, 7, true);
}
static enum sgx535_use_status load_sa(uint32_t *w)
{
    return local(w, false, SGX535_USE_SA, 9, true);
}
static enum sgx535_use_status store_temp(uint32_t *w)
{
    return local(w, true, SGX535_USE_R, 7, true);
}
static enum sgx535_use_status store_sa(uint32_t *w)
{
    return local(w, true, SGX535_USE_SA, 9, true);
}
static enum sgx535_use_status load_invalid(uint32_t *w)
{
    return local(w, false, SGX535_USE_R, 7, false);
}
static enum sgx535_use_status store_invalid(uint32_t *w)
{
    return local(w, true, SGX535_USE_R, 7, false);
}
static enum sgx535_use_status pipe_base(uint32_t *w)
{
    return sgx535_use_pipe_base(w, 10, 11, 12, 13, 64u * 176u, true);
}
static enum sgx535_use_status pipe_base_invalid(uint32_t *w)
{
    return sgx535_use_pipe_base(w, 10, 11, 12, 13, 64u * 176u, false);
}
/* the truncation witness's absolute store: one dword at an SA word's address */
static enum sgx535_use_status store_word_sa5(uint32_t *w)
{
    return sgx535_use_store_word(w, 5, 3);
}
static enum sgx535_use_status store_word_sa127(uint32_t *w)
{
    return sgx535_use_store_word(w, 127, 90);
}
#define IMAE_INDEX "imae.skipinv.u r5, r4.low, #4.low, sa6, u32"
static const struct sequence sequences[] = {
    {fetch4_pa,
     5,
     {{0xa0800100, 0x40811ccc, "pcku16f32.skipinv r4.bytemask0011, pa2.0, #0.0, nearest"},
      {0x30800201, 0x50a00000, "and.skipinv r4, r4, sa1"},
      {0xb0810200, 0xa8820080, "imae.skipinv.u r4, r4.low, #4.low, sa0, u32"},
      {0xa0010000, 0xe8833000, "ldad.skipinv.fetch4 r0, [r4,+#0], drc0"},
      {0x00000000, 0xf9200000, "wdf drc0"}}},
    {fetch4_r,
     5,
     {{0x21800180, 0x40811ccc, "pcku16f32.skipinv r12.bytemask0011, r3.0, #0.0, nearest"},
      {0x31800607, 0x50a00000, "and.skipinv r12, r12, sa7"},
      {0xb1830200, 0xa8820080, "imae.skipinv.u r12, r12.low, #4.low, sa0, u32"},
      {0xa1230000, 0xe8833000, "ldad.skipinv.fetch4 r9, [r12,+#0], drc0"},
      {0x00000000, 0xf9200000, "wdf drc0"}}},
    {fetch4_sa,
     5,
     {{0xe2a00280, 0x40811ccc, "pcku16f32.skipinv r21.bytemask0011, sa5.0, #0.0, nearest"},
      {0x32a00aff, 0x50a00000, "and.skipinv r21, r21, sa127"},
      {0xb2a54200, 0xa8820080, "imae.skipinv.u r21, r21.low, #4.low, sa0, u32"},
      {0xa2854000, 0xe8833000, "ldad.skipinv.fetch4 r20, [r21,+#0], drc0"},
      {0x00000000, 0xf9200000, "wdf drc0"}}},
    /* without .skipinv */
    {fetch4_invalid,
     5,
     {{0xa0800100, 0x40011ccc, "pcku16f32 r4.bytemask0011, pa2.0, #0.0, nearest"},
      {0x30800201, 0x50200000, "and r4, r4, sa1"},
      {0xb0810200, 0xa8020080, "imae.u r4, r4.low, #4.low, sa0, u32"},
      {0xa0010000, 0xe8033000, "ldad.fetch4 r0, [r4,+#0], drc0"},
      {0x00000000, 0xf9200000, "wdf drc0"}}},
    {index_pa,
     2,
     {{0xa0800100, 0x40811ccc, "pcku16f32.skipinv r4.bytemask0011, pa2.0, #0.0, nearest"},
      {0x30800201, 0x50a00000, "and.skipinv r4, r4, sa1"}}},
    /* a local dword: imae of the masked index by #4 plus stride << 16 | byte offset, then ldld
     * (bpcache) or stld, the base a temporary or an SA word */
    {load_temp,
     2,
     {{0xb0a10206, 0xa8820080, IMAE_INDEX},
      {0x2061c280, 0xe8a90400, "ldld.skipinv.bpcache r3, [r7,+r5], drc0"}}},
    {load_sa,
     2,
     {{0xb0a10206, 0xa8820080, IMAE_INDEX},
      {0x20624280, 0xe8ad0404, "ldld.skipinv.bpcache r3, [sa9,+r5], drc0"}}},
    {store_temp,
     2,
     {{0xb0a10206, 0xa8820080, IMAE_INDEX}, {0x0001c283, 0xf0a00400, "stld.skipinv [r7,+r5], r3"}}},
    {store_sa,
     2,
     {{0xb0a10206, 0xa8820080, IMAE_INDEX},
      {0x00024283, 0xf0a40404, "stld.skipinv [sa9,+r5], r3"}}},
    {load_invalid,
     2,
     {{0xb0a10206, 0xa8020080, "imae.u r5, r4.low, #4.low, sa6, u32"},
      {0x2061c280, 0xe8290400, "ldld.bpcache r3, [r7,+r5], drc0"}}},
    {store_invalid,
     2,
     {{0xb0a10206, 0xa8020080, "imae.u r5, r4.low, #4.low, sa6, u32"},
      {0x0001c283, 0xf0200400, "stld [r7,+r5], r3"}}},
    /* stad (ST, absolute AMODE, offset #0) of a temporary at an SA word's address, as the
     * microkernel's stad.bpcache with an SA base and skipinv */
    {store_word_sa5, 1, {{0x80014003, 0xf0ae0004, "stad.skipinv.bpcache [sa5, #0], r3"}}},
    {store_word_sa127, 1, {{0x801fc05a, 0xf0ae0004, "stad.skipinv.bpcache [sa127, #0], r90"}}},
    /* the pipe prologue: base + 64 x stride x the pipe number */
    {pipe_base,
     3,
     {{0x01602c00, 0xfca00000, "mov.skipinv r11, #0x00002C00"},
      {0x61802881, 0x50a30000, "and.skipinv r12, g17, #0x00000001"},
      {0x3142c60d, 0xa8800080, "imae.skipinv.u r10, r11.low, r12.low, sa13, u32"}}},
    {pipe_base_invalid,
     3,
     {{0x01602c00, 0xfc200000, "mov r11, #0x00002C00"},
      {0x61802881, 0x50230000, "and r12, g17, #0x00000001"},
      {0x3142c60d, 0xa8000080, "imae.u r10, r11.low, r12.low, sa13, u32"}}},
};

/* Instructions the local forms must refuse: the words stay untouched. */
static void test_local_refusals(void)
{
    const struct sgx535_use_operand pa = {SGX535_USE_PA, 7, 0}, sa127 = {SGX535_USE_SA, 127, 0},
                                    neg = {SGX535_USE_R, 7, SGX535_USE_NEG};
    const struct sgx535_use_local good = {false, 3, 5, 4, 6, {SGX535_USE_R, 7, 0}};
    struct sgx535_use_local bad[10];
    uint32_t w[10], before[10];
    unsigned n = 0;
    for (unsigned k = 0; k < 10; k++)
        bad[k] = good;
    bad[n++].base = pa; /* only a temporary or SA holds an area's base */
    bad[n++].base = neg;
    bad[n++].base.number = 124;
    bad[n++].reg = 124;
    bad[n++].offset = 124;
    bad[n++].index = 124;
    bad[n++].constant = 128;
    bad[n].store = 1, bad[n++].base = pa;
    bad[n].base = sa127, bad[n++].constant = 0;
    memset(w, 0x5a, sizeof(w));
    memcpy(before, w, sizeof(w));
    for (unsigned k = 0; k < n - 1u; k++)
        EXPECT(sgx535_use_local(w, &bad[k], true) == SGX535_USE_ERR_RANGE &&
               !memcmp(w, before, sizeof(w)));
    EXPECT(sgx535_use_local(w, &bad[n - 1u], true) == SGX535_USE_OK); /* the last base register */
    memcpy(w, before, sizeof(w));
    EXPECT(sgx535_use_index(w, 124, SGX535_USE_PA, 2, 1, true) == SGX535_USE_ERR_RANGE);
    EXPECT(sgx535_use_index(w, 4, 4, 2, 1, true) == SGX535_USE_ERR_RANGE);
    EXPECT(sgx535_use_index(w, 4, SGX535_USE_R, 124, 1, true) == SGX535_USE_ERR_RANGE);
    EXPECT(sgx535_use_index(w, 4, SGX535_USE_PA, 128, 1, true) == SGX535_USE_ERR_RANGE);
    EXPECT(sgx535_use_index(w, 4, SGX535_USE_PA, 2, 128, true) == SGX535_USE_ERR_RANGE);
    EXPECT(!memcmp(w, before, sizeof(w)));
    EXPECT(sgx535_use_pipe_base(w, 10, 11, 12, 13, 65536, true) == SGX535_USE_ERR_RANGE);
    EXPECT(sgx535_use_pipe_base(w, 124, 11, 12, 13, 1, true) == SGX535_USE_ERR_RANGE);
    EXPECT(sgx535_use_pipe_base(w, 10, 124, 12, 13, 1, true) == SGX535_USE_ERR_RANGE);
    EXPECT(sgx535_use_pipe_base(w, 10, 11, 124, 13, 1, true) == SGX535_USE_ERR_RANGE);
    EXPECT(sgx535_use_pipe_base(w, 10, 11, 12, 128, 1, true) == SGX535_USE_ERR_RANGE);
    EXPECT(!memcmp(w, before, sizeof(w)));
    EXPECT(sgx535_use_pipe_base(w, 10, 11, 12, 127, 65535, true) == SGX535_USE_OK);
    /* the store's base is a 7-bit SA number, its data a temporary below the internals */
    memcpy(w, before, sizeof(w));
    EXPECT(sgx535_use_store_word(w, 128, 3) == SGX535_USE_ERR_RANGE &&
           sgx535_use_store_word(w, 5, SGX535_USE_TEMPS) == SGX535_USE_ERR_RANGE &&
           !memcmp(w, before, sizeof(w)));
}

/* ---- the sequences on the USSE model ---- */

enum { STRIDE = 32, AREA_WORDS = 128 * STRIDE / 4, LOCAL_BASE = 0x60001000 };
struct program {
    uint32_t words[2 * 64];
    unsigned count;
};
static void append(struct program *p, const uint32_t *w, unsigned count)
{
    memcpy(p->words + 2u * p->count, w, count * 8u);
    p->count += count;
}
static void append_op(struct program *p, uint8_t opcode, uint8_t end)
{
    const struct sgx535_use_instruction in = {.opcode = opcode, .end = end};
    uint32_t w[2];
    EXPECT(sgx535_use_encode(&in, w) == SGX535_USE_OK);
    append(p, w, 1);
}
static void append_index(struct program *p, unsigned addr, unsigned pa)
{
    uint32_t w[4];
    EXPECT(sgx535_use_index(w, addr, SGX535_USE_PA, pa, 2, true) == SGX535_USE_OK);
    append(p, w, 2);
}
static void append_local(struct program *p, bool store, unsigned reg, unsigned index,
                         unsigned base_bank)
{
    const struct sgx535_use_local x = {
        (uint8_t)store, (uint8_t)reg, 5, (uint8_t)index, 3, {(uint8_t)base_bank, 1, 0}};
    uint32_t w[4];
    EXPECT(sgx535_use_local(w, &x, true) == SGX535_USE_OK);
    append(p, w, 2);
}

/* A store of r6 at the masked dword index pa0 (r4), fenced, then a load of the dword index
 * pa1 (r7) into r8, the offset in r5. The base is r1 from the pipe prologue (limm r2, and
 * r3, imae: sa1 plus 64 x stride x the pipe) or sa1 itself; sa2 the mask, sa3 the stride
 * and the second dword's byte offset. */
static void local_program(struct program *p, unsigned base_bank)
{
    uint32_t w[6];
    p->count = 0;
    if (base_bank == SGX535_USE_R) {
        EXPECT(sgx535_use_pipe_base(w, 1, 2, 3, 1, 64u * STRIDE, true) == SGX535_USE_OK);
        append(p, w, 3);
    }
    append_index(p, 4, 0);
    append_local(p, true, 6, 4, base_bank);
    append_op(p, SGX535_USE_IDF, 0);
    append_op(p, SGX535_USE_WDF, 0);
    append_index(p, 7, 1);
    append_local(p, false, 8, 7, base_bank);
    append_op(p, SGX535_USE_WDF, 0);
    append_op(p, SGX535_USE_NOP, 1);
}
/* A quad on USE pipe PIPE, its pixels in INSTANCE: pixel P stores 0x1000 x pipe + 0x100 x P + 1
 * at STORE_INDEX of its instance's area and loads LOAD_INDEX. */
static bool run_quad(struct sgx535_sim *sim, const struct program *p, unsigned pipe,
                     const uint32_t instance[4], unsigned store_index, unsigned load_index,
                     uint32_t base)
{
    sim->pipe = pipe;
    sim->sa[1] = base;
    sim->sa[2] = 7;
    sim->sa[3] = (uint32_t)STRIDE << 16 | 4u;
    for (unsigned px = 0; px < 4; px++) {
        sim->instance[px] = instance[px];
        sim->pixel[px].pa[0] = sgx535_sim_bits((float)store_index);
        sim->pixel[px].pa[1] = sgx535_sim_bits((float)load_index);
        sim->pixel[px].r[6] = 0x1000u * pipe + 0x100u * px + 1u;
        sim->pixel[px].r[8] = 0xdeadbeefu;
    }
    return sgx535_sim_run(sim, p->words, p->count);
}
static unsigned find(const struct program *p, uint32_t w1, uint32_t mask)
{
    for (unsigned i = 0; i < p->count; i++)
        if ((p->words[2u * i + 1u] & mask) == w1)
            return i;
    EXPECT(!"instruction not found");
    return 0;
}
static void drop(struct program *p, unsigned at)
{
    memmove(p->words + 2u * at, p->words + 2u * (at + 1u), (p->count - at - 1u) * 8u);
    p->count--;
}

/* imae multiplies the low halves of its sources and adds a 32-bit SA word; the other halves
 * are ignored. */
static void test_imae_sim(void)
{
    struct sgx535_sim sim;
    struct program p = {.count = 0};
    uint32_t w[10];
    memset(&sim, 0, sizeof(sim));
    /* the pipe prologue's imae r9 = r10.low x r11.low + sa12, then the index form's
     * imae r5 = r4.low x #4.low + sa6 */
    EXPECT(sgx535_use_pipe_base(w, 9, 10, 11, 12, 0, true) == SGX535_USE_OK);
    append(&p, w + 4, 1);
    {
        const struct sgx535_use_local x = {0, 3, 5, 4, 6, {SGX535_USE_R, 7, 0}};
        EXPECT(sgx535_use_local(w, &x, true) == SGX535_USE_OK);
        append(&p, w, 1);
    }
    append_op(&p, SGX535_USE_NOP, 1);
    sim.sa[12] = 100;
    sim.sa[6] = 0x00200000u;
    for (unsigned px = 0; px < 4; px++) {
        sim.pixel[px].r[10] = px ? 0x0000ffffu : 0xabcd0003u;
        sim.pixel[px].r[11] = px ? 0x0000ffffu : 0xffff0005u;
        sim.pixel[px].r[4] = 0x12340010u;
    }
    EXPECT_RUN(sim, sgx535_sim_run(&sim, p.words, p.count));
    EXPECT(sim.pixel[0].r[9] == 15u + 100u && sim.pixel[1].r[9] == 0xfffe0001u + 100u);
    for (unsigned px = 0; px < 4; px++)
        EXPECT(sim.pixel[px].r[5] == 0x00200000u + 4u * 0x10u);
}

/* The local accesses on the model: each (pipe, instance) has its own area when the
 * prologue sets the base, a round trip and the address, and every contract error. */
static void test_local_sim(void)
{
    static uint32_t area[AREA_WORDS + 4];
    static const uint32_t instance[4] = {0, 1, 63, 32};
    struct sgx535_sim sim;
    struct program p, q;
    memset(&sim, 0, sizeof(sim));
    sim.local = area;
    sim.local_base = LOCAL_BASE;
    sim.local_words = AREA_WORDS;
    local_program(&p, SGX535_USE_R);
    for (unsigned pipe = 0; pipe < 2; pipe++) {
        EXPECT(run_quad(&sim, &p, pipe, instance, 3, 3, LOCAL_BASE));
        for (unsigned px = 0; px < 4; px++) {
            EXPECT(sim.pixel[px].r[1] == LOCAL_BASE + pipe * 64u * STRIDE);
            EXPECT(sim.pixel[px].r[8] == sim.pixel[px].r[6]);
        }
    }
    /* Only each pixel's instance on its pipe holds a word: index 3 and the component's dword. */
    for (unsigned slot = 0; slot < 128; slot++)
        for (unsigned d = 0; d < STRIDE / 4u; d++) {
            uint32_t want = 0;
            for (unsigned px = 0; px < 4; px++)
                if (instance[px] == slot % 64u && d == 4u)
                    want = 0x1000u * (slot / 64u) + 0x100u * px + 1u;
            EXPECT(area[slot * STRIDE / 4u + d] == want);
        }
    /* A store at another index leaves the earlier one to a later load. */
    EXPECT(run_quad(&sim, &p, 1, instance, 2, 3, LOCAL_BASE));
    EXPECT(run_quad(&sim, &p, 0, instance, 6, 3, LOCAL_BASE));
    for (unsigned px = 0; px < 4; px++)
        EXPECT(sim.pixel[px].r[8] == 0x100u * px + 1u);
    /* The edge words of the area: the last dword of the last (pipe, instance). */
    {
        const uint32_t last[4] = {63, 62, 61, 60};
        EXPECT(run_quad(&sim, &p, 1, last, 6, 6, LOCAL_BASE));
        EXPECT(area[AREA_WORDS - 1] == 0x1000u + 1u);
        sim.local_words = AREA_WORDS - 1u;
        EXPECT(!run_quad(&sim, &p, 1, last, 6, 6, LOCAL_BASE) && strstr(sim.error, "outside"));
        sim.local_words = AREA_WORDS;
    }
    /* Without the pipe term both pipes' instance 0 share an area: the second quad overwrites. */
    memset(area, 0, sizeof(area));
    local_program(&q, SGX535_USE_SA);
    EXPECT_RUN(sim, run_quad(&sim, &q, 0, instance, 3, 3, LOCAL_BASE));
    EXPECT(run_quad(&sim, &q, 1, instance, 3, 3, LOCAL_BASE));
    for (unsigned px = 0; px < 4; px++)
        EXPECT(area[instance[px] * STRIDE / 4u + 4u] == 0x1000u + 0x100u * px + 1u);
    EXPECT(area[64u * STRIDE / 4u + 4u] == 0);

    /* The contract errors, each from one change to the fenced program. */
    local_program(&q, SGX535_USE_R);
    {
        const unsigned ld = find(&q, 0xe8a90400, 0xf8ff0400), st = find(&q, 0xf0a00400, 0xf8ff0400),
                       idf = find(&q, 0xf8200000, 0xfff00000);
        struct program x;
        x = q; /* no bpcache */
        x.words[2u * ld + 1u] &= ~UINT32_C(0x80000);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) && strstr(sim.error, "bpcache"));
        x = q; /* predicated */
        x.words[2u * ld + 1u] |= UINT32_C(1) << 24;
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) &&
               strstr(sim.error, "predicated"));
        x = q; /* an immediate offset */
        x.words[2u * ld] =
            (x.words[2u * ld] & ~UINT32_C(0xc0003f80)) | UINT32_C(0x80000000) | 5u << 7;
        x.words[2u * ld + 1u] |= UINT32_C(0x20000);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) &&
               strstr(sim.error, "not a register"));
        x = q; /* the store with an immediate offset too */
        x.words[2u * st] =
            (x.words[2u * st] & ~UINT32_C(0xc0003f80)) | UINT32_C(0x80000000) | 5u << 7;
        x.words[2u * st + 1u] |= UINT32_C(0x20000);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) &&
               strstr(sim.error, "not a register"));
        x = q; /* no idf, no wdf, neither, in the wrong order */
        drop(&x, idf);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) && strstr(sim.error, "fenced"));
        x = q;
        drop(&x, idf + 1u);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) && strstr(sim.error, "fenced"));
        x = q;
        drop(&x, idf);
        drop(&x, idf);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) && strstr(sim.error, "fenced"));
        x = q;
        memcpy(x.words + 2u * idf, q.words + 2u * (idf + 1u), 8);
        memcpy(x.words + 2u * (idf + 1u), q.words + 2u * idf, 8);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) && strstr(sim.error, "fenced"));
        x.count = 0; /* a second store after the fence is not fenced for the load */
        append_index(&x, 4, 0);
        append_local(&x, true, 6, 4, SGX535_USE_SA);
        append_op(&x, SGX535_USE_IDF, 0);
        append_op(&x, SGX535_USE_WDF, 0);
        append_local(&x, true, 6, 4, SGX535_USE_SA);
        append_index(&x, 7, 1);
        append_local(&x, false, 8, 7, SGX535_USE_SA);
        append_op(&x, SGX535_USE_WDF, 0);
        append_op(&x, SGX535_USE_NOP, 1);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) && strstr(sim.error, "fenced"));
        /* a store the program ends on, and one the exit fences */
        x.count = 0;
        append_index(&x, 4, 0);
        append_local(&x, true, 6, 4, SGX535_USE_SA);
        append_op(&x, SGX535_USE_NOP, 1);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) && strstr(sim.error, "ends"));
        x.count--;
        append_op(&x, SGX535_USE_IDF, 0);
        append_op(&x, SGX535_USE_NOP, 1);
        EXPECT(!run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE) && strstr(sim.error, "ends"));
        x.count--;
        append_op(&x, SGX535_USE_WDF, 0);
        append_op(&x, SGX535_USE_NOP, 1);
        EXPECT(run_quad(&sim, &x, 0, instance, 3, 3, LOCAL_BASE));
    }
    /* Outside the area: below its first word, past its last, misaligned (SA base, instance 0). */
    local_program(&q, SGX535_USE_SA);
    EXPECT(run_quad(&sim, &q, 0, (const uint32_t[4]){0, 1, 2, 3}, 0, 0, LOCAL_BASE - 4u));
    EXPECT(!run_quad(&sim, &q, 0, (const uint32_t[4]){0, 1, 2, 3}, 0, 0, LOCAL_BASE - 8u) &&
           strstr(sim.error, "outside"));
    EXPECT(!run_quad(&sim, &q, 0, (const uint32_t[4]){0, 1, 2, 3}, 0, 0, LOCAL_BASE + 2u) &&
           strstr(sim.error, "outside"));
    EXPECT(!run_quad(&sim, &q, 0, (const uint32_t[4]){0, 1, 2, 128}, 0, 0, LOCAL_BASE) &&
           strstr(sim.error, "outside"));
}

/* FDPC: every plane differs from the plain FDP by CLIPENABLE and its number, in word 0 only. */
/* The F16x2 words in the model: two U8 lanes unpacked, one FMAD16, both halves packed to bytes
 * (fs_emit.c color_matrix_f16's three kinds of words). */
static void test_f16_sim(void)
{
    static const struct sgx535_use_instruction program[] = {
        OP(UNPCKF16U8, .scale = 1, .mask = 15, .lane1 = 2, .lane2 = 1, .dst = R(0),
           .src = {NONE, PA(0), PA(0)}),
        OP(FMAD16, .dst = R(1), .src = {R(0), SA(1), SA(2)}),
        OP(PCKU8F16, .scale = 1, .writemask = 1, .mask = 6, .lane1 = 2, .lane2 = 0, .dst = O(0),
           .src = {NONE, R(1), R(1)}),
        OP(PCKU8F16, .scale = 1, .writemask = 1, .mask = 9, .lane1 = 0, .lane2 = 2, .dst = O(0),
           .src = {NONE, R(1), SA(3)}, .end = 1),
    };
    struct sgx535_sim sim;
    uint32_t w[8], count = 0;
    char text[128];
    for (unsigned i = 0; i < sizeof(program) / sizeof(program[0]); i++) {
        EXPECT(sgx535_use_append(w, &count, 4, &program[i]) == SGX535_USE_OK);
        EXPECT(sgx535_sim_text(w[2u * i], w[2u * i + 1u], text, sizeof(text)));
    }
    /* pa0 byte 2 = 255 (1.0), byte 1 = 0; sa1 = (0.5, 0.5), sa2 = (0.25, 0.5): r1 = (0.75, 0.5),
     * the bytes 0xbf, 0x80; sa3's high half 1.0 packs 0xff, out-of-range halves clamp */
    memset(&sim, 0, sizeof(sim));
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].pa[0] = UINT32_C(0x00ff0000);
    sim.sa[1] = UINT32_C(0x38003800);
    sim.sa[2] = UINT32_C(0x38003400);
    sim.sa[3] = UINT32_C(0x3c000000);
    EXPECT_RUN(sim, sgx535_sim_run(&sim, w, count));
    EXPECT(sim.pixel[0].o[0] == UINT32_C(0xffbf80bf));
    sim.sa[2] = UINT32_C(0x4000bc00); /* (-1.0, 2.0): r1 = (-0.5, 2.0) packs 0x00, 0xff */
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].o[0] = 0;
    EXPECT_RUN(sim, sgx535_sim_run(&sim, w, count));
    EXPECT(sim.pixel[0].o[0] == UINT32_C(0xff00ff00));
}

static void test_fdpc_planes(void)
{
    struct sgx535_use_instruction in = {.opcode = SGX535_USE_FDP,
                                        .skipinv = 1,
                                        .repeat = 2,
                                        .dst = O(5),
                                        .src = {NONE, R(2), C(52)}};
    uint32_t plain[2], w[2];
    EXPECT(sgx535_use_encode(&in, plain) == SGX535_USE_OK);
    for (unsigned plane = 1; plane <= 8; plane++) {
        in.clip_plane = (uint8_t)plane;
        EXPECT(sgx535_use_encode(&in, w) == SGX535_USE_OK);
        EXPECT(w[0] == (plain[0] | UINT32_C(0x4000) | (plane - 1u) << 15) && w[1] == plain[1]);
    }
}

/* MOVC chooses as IEEE 754 does for numbers, zeros, infinities and NaNs, but takes a denormal for
 * zero; the arms pass unchanged. */
static void test_movc_sim(void)
{
    enum { LT = 1, GE = 2, EQ = 4, NE = 8 };
    static const struct {
        uint32_t x;
        unsigned holds;
    } rows[] = {
        {0x00000000, GE | EQ}, {0x80000000, GE | EQ}, {0x00000001, GE | EQ}, {0x80000001, GE | EQ},
        {0x007fffff, GE | EQ}, {0x807fffff, GE | EQ}, {0x00800000, GE | NE}, {0x80800000, LT | NE},
        {0x3f800000, GE | NE}, {0xbf800000, LT | NE}, {0x7f7fffff, GE | NE}, {0xff7fffff, LT | NE},
        {0x7f800000, GE | NE}, {0xff800000, LT | NE}, {0x7fc00000, NE},      {0xffc00000, NE},
        {0x7fffffff, NE},      {0x7f800001, NE},
    };
    static const uint8_t test[] = {SGX535_USE_TEST_LT, SGX535_USE_TEST_GE, SGX535_USE_TEST_EQ,
                                   SGX535_USE_TEST_NE};
    for (unsigned r = 0; r < sizeof(rows) / sizeof(rows[0]); r++)
        for (unsigned t = 0; t < 4; t++) {
            const struct sgx535_use_instruction in =
                OP(MOVC, .test = test[t], .end = 1, .dst = R(1), .src = {R(0), SA(1), SA(2)});
            struct sgx535_sim sim = {.sa = {[1] = 0x80000001, [2] = 0xffc12345}};
            uint32_t w[2] = {0, 0};
            EXPECT(sgx535_use_encode(&in, w) == SGX535_USE_OK);
            for (unsigned p = 0; p < 4; p++)
                sim.pixel[p].r[0] = rows[r].x;
            EXPECT_RUN(sim, sgx535_sim_run(&sim, w, 1));
            EXPECT(sim.pixel[0].r[1] == sim.sa[rows[r].holds >> t & 1u ? 1 : 2]);
        }
}

int main(int argc, char **argv)
{
    unsigned i;
    int dump = argc == 2 && !strcmp(argv[1], "--dump");
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint32_t w[2] = {0, 0};
        enum sgx535_use_status status = sgx535_use_encode(&cases[i].in, w);
        if (dump) {
            printf("%08x %08x %s\n", w[0], w[1], cases[i].text);
            continue;
        }
        if (status != SGX535_USE_OK || w[0] != cases[i].w0 || w[1] != cases[i].w1) {
            fprintf(stderr, "case %u (%s): status %d words %08x %08x\n", i, cases[i].text, status,
                    w[0], w[1]);
            failures++;
        }
    }
    for (i = 0; !dump && i < sizeof(refused) / sizeof(refused[0]); i++) {
        uint32_t w[2] = {0x12345678, 0x9abcdef0};
        if (sgx535_use_encode(&refused[i], w) == SGX535_USE_OK || w[0] != 0x12345678 ||
            w[1] != 0x9abcdef0) {
            fprintf(stderr, "refusal %u encoded\n", i);
            failures++;
        }
    }
    for (i = 0; i < sizeof(sequences) / sizeof(sequences[0]); i++) {
        uint32_t w[10];
        enum sgx535_use_status status = sequences[i].build(w);
        for (unsigned k = 0; k < sequences[i].count; k++) {
            const struct line *l = &sequences[i].line[k];
            char text[160];
            if (dump) {
                printf("%08x %08x %s\n", w[2u * k], w[2u * k + 1u], l->text);
                continue;
            }
            /* the words and the model's reading of them */
            if (status != SGX535_USE_OK || w[2u * k] != l->w0 || w[2u * k + 1u] != l->w1) {
                fprintf(stderr, "sequence %u line %u (%s): status %d words %08x %08x\n", i, k,
                        l->text, status, w[2u * k], w[2u * k + 1u]);
                failures++;
            }
            if (!sgx535_sim_text(l->w0, l->w1, text, sizeof(text)) || strcmp(text, l->text)) {
                fprintf(stderr, "sequence %u line %u: model reads %s, expected %s\n", i, k, text,
                        l->text);
                failures++;
            }
        }
    }
    if (!dump) {
        test_fdpc_planes();
        test_local_refusals();
        test_imae_sim();
        test_local_sim();
        test_f16_sim();
        test_movc_sim();
    }
    if (!dump && sgx535_use_encode(NULL, NULL) != SGX535_USE_ERR_ARGUMENT)
        failures++;
    if (!dump)
        printf("use-encode: %zu encodings, %zu sequences, %zu refusals, %u failures\n",
               sizeof(cases) / sizeof(cases[0]), sizeof(sequences) / sizeof(sequences[0]),
               sizeof(refused) / sizeof(refused[0]), failures);
    return failures ? 1 : 0;
}
