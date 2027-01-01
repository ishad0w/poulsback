// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Vertex program, vertex PDS and SECONDARY PDS words (sgx535_vertex.h).
 *
 * - The PDS programs equal EMGD's captured ones word for word (docs/re/findings/vertex-fetch-and-output.md),
 * apart from
 *   data words the programs never read.
 * - Encoded vertex programs run on an independent model of the words (field
 *   layouts written apart from the encoder) and must give each output exactly
 *   as the IR evaluated directly. Both
 *   sides give the one-source operations the same distinct stand-in
 *   functions: the model checks data flow and encoding, not arithmetic.
 * - A texture read (SAMPLE, SAMPLE_CUBE) returns a texel from a callback of the sampler, the
 *   two or three coordinates and the LOD, at its wdf only; the USSE model of the fragment
 *   suites (sgx535_use_sim.c) decodes and runs the same words. */
#include "poulsback_selfcheck.h"
#include "sgx535_fs.h"
#include "sgx535_vertex_nir.h"
#include "sgx535_vertex_pds.h"
#define machine use_sim_machine /* the USSE model's own state, apart from this suite's */
#include "sgx535_use_sim.c"     /* the model, compiled with the test */
#undef machine
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                \
            abort();                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

/* ---- PDS programs against EMGD's ---- */

static void pds_equal(const struct sgx535_vertex_pds *p, const uint32_t *data, const int *used,
                      uint32_t data_words, const uint32_t *code, uint32_t code_words)
{
    CHECK(p->data_words == data_words && p->word_count == data_words + code_words);
    for (uint32_t i = 0; i < data_words; i++)
        if (used[i])
            CHECK(p->words[i] == data[i]);
    CHECK(!memcmp(p->words + data_words, code, code_words * 4u));
}

static void test_vertex_pds(void)
{
    /* tri, k6 user draw at f84001c0: pa0 and pa4, 4 dwords each, stride 32. */
    {
        const struct sgx535_vertex_pds_layout in = {2, {{0, 4, 0x20}, {4, 4, 0x20}}, {0xa1a, 0, 0}};
        const uint32_t data[12] = {0, 3, 0, 0x403, 0xa1a, 0, 0, 0, 0x20, 0};
        const int used[12] = {0, 1, 0, 1, 1, 1, 0, 0, 1, 1};
        const uint32_t code[] = {0x67800072, 0x2f032343, 0x2f072343, 0x030803e5, 0xaf000000};
        struct sgx535_vertex_pds p;
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_OK);
        pds_equal(&p, data, used, 12, code, 5);
        CHECK(p.source_word[0] == 0 && p.source_word[1] == 2);
    }
    /* vbo/tri frame 1's quad at f84000e0: 3 dwords to pa0, 4 to pa4, stride 28,
     * a phase-1 task. */
    {
        const struct sgx535_vertex_pds_layout in = {
            2, {{0, 3, 0x1c}, {4, 4, 0x1c}}, {0x61a, 0xf, 0}};
        const uint32_t data[12] = {0, 2, 0, 0x403, 0x61a, 0xf, 0, 0, 0x1c, 0};
        const int used[12] = {0, 1, 0, 1, 1, 1, 0, 0, 1, 1};
        const uint32_t code[] = {0x67800072, 0x2f032343, 0x2f072343, 0x030803e5, 0xaf000000};
        struct sgx535_vertex_pds p;
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_OK);
        pds_equal(&p, data, used, 12, code, 5);
    }
    /* ff at f84001c0: three elements, stride 44, 9 temporaries and phase 1. */
    {
        const struct sgx535_vertex_pds_layout in = {
            3, {{0, 4, 0x2c}, {4, 3, 0x2c}, {8, 4, 0x2c}}, {0xa1a, 0x48000017, 0}};
        const uint32_t data[12] = {0, 3, 0, 0x402, 0, 0x803, 0xa1a, 0x48000017, 0x2c, 0};
        const int used[12] = {0, 1, 0, 1, 0, 1, 1, 1, 1, 1};
        const uint32_t code[] = {0x67800072, 0x2f032343, 0x2f072343,
                                 0x2f0b2343, 0x030c03e5, 0xaf000000};
        struct sgx535_vertex_pds p;
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_OK);
        pds_equal(&p, data, used, 12, code, 6);
        CHECK(p.source_word[2] == 4);
    }
    /* Two strides and a constant element: one MUL per stride (temporaries 50,
     * 52), MOVS for the constant, DOUTU2 after the strides (ds1[2]). */
    {
        const struct sgx535_vertex_pds_layout in = {
            3, {{0, 3, 12}, {4, 4, 0}, {8, 2, 16}}, {0x11a, 9u << 27, 0}};
        struct sgx535_vertex_pds p;
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_OK);
        CHECK(p.data_words == 12 && p.words[8] == 12 && p.words[9] == 16 && p.words[10] == 0);
        CHECK(p.words[1] == 2 && p.words[3] == 0x403 && p.words[5] == 0x801);
        CHECK(p.words[12] == 0x67800072 && p.words[13] == (0x67800040u | 2u << 9 | 52u));
        CHECK(p.words[14] == 0x2f032343 && p.words[15] == 0x07070223);
        CHECK(p.words[16] == (0x2f000343u | 2u << 18 | 26u << 13));
        /* DOUTU2 at ds1[2]: pair 1, low dword (swizzle 2). */
        CHECK(p.words[17] == (0x03000005u | 3u << 18 | 1u << 13 | 0x1au << 5));
        CHECK(p.words[18] == 0xaf000000 && p.word_count == 19);
    }
    /* One element at stride 0, the first PDS with no moving stride (the draw of a vertex shader
     * that reads no input, whose one element is a zero vec4): no MUL, the DMA is the MOVS DOUTD
     * of a constant element, DOUTU2 is ds1[0], a low dword like ds1[2] in the case above. DS1
     * starts at word 8, so 12 data words and 15 in all: the size the frame reserves
     * (primary_pds_bytes). */
    {
        const struct sgx535_vertex_pds_layout in = {1, {{0, 4, 0}}, {0xa1a, 0x48000017, 3}};
        const struct sgx535_vertex_pds_layout two = {
            3, {{0, 3, 12}, {4, 4, 0}, {8, 2, 16}}, {0x11a, 9u << 27, 0}};
        const uint32_t data[12] = {0, 3, 0xa1a, 0x48000017, 0, 0, 0, 0, 3, 0, 0, 0};
        const uint32_t code[3] = {0x07030223, 0x03040345, 0xaf000000};
        struct sgx535_vertex_pds p, mixed;
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_OK);
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &two, &mixed) == SGX535_VERTEX_OK);
        CHECK(!memcmp(p.words, data, sizeof(data)) && !memcmp(p.words + 12, code, sizeof(code)));
        CHECK(p.data_words == 12 && p.word_count == 15 && p.source_word[0] == 0);
        /* the facts, apart from the words: nothing multiplies a stride, the DMA is the form the
         * constant element above has (its pair 1 word less pair 1), and the DOUTU2 word differs
         * from the two-stride case's only in the element count and the pair it reads */
        for (uint32_t i = p.data_words; i < p.word_count; i++)
            CHECK(p.words[i] >> 16 != 0x6780u);
        CHECK(p.words[12] == mixed.words[15] - (1u << 18));
        CHECK(p.words[13] == mixed.words[17] - (2u << 18) - (1u << 13));
        CHECK((p.words[13] >> 18 & 15u) == 1u && (p.words[13] >> 13 & 15u) == 0 &&
              (p.words[13] >> 5 & 0xffu) == 0x1au && p.words[14] == mixed.words[18]);
    }
    /* Eight elements: DS0 runs into its second row (data words 16..). */
    {
        struct sgx535_vertex_pds_layout in = {8, {{0}}, {1, 2, 3}};
        struct sgx535_vertex_pds p;
        for (uint32_t e = 0; e < 8; e++)
            in.element[e] = (struct sgx535_vertex_pds_element){4u * e, 4, 64};
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_OK);
        CHECK(p.source_word[4] == 16 && p.words[17] == (16u << 8 | 3u));
        CHECK(p.words[32] == 1 && p.words[33] == 2 && p.words[8] == 64 && p.words[9] == 3);
        CHECK(p.data_words == 36);
    }
    /* PRIMARY BSIZE is a 1..16-word span; AO reaches the last PA word.
     * Whole vec4 reservations preserve logical input I at PA 4I. */
    for (uint32_t words = 1; words <= 16; words++) {
        const uint32_t reserve = (words + 3u) & ~3u;
        for (uint32_t first = 0; first < 128; first += 4) {
            struct sgx535_vertex_pds_layout in = {1, {{first, words, 512}}, {1, 2, 3}};
            struct sgx535_vertex_pds p, before;
            memset(&p, 0x5a, sizeof(p));
            before = p;
            enum sgx535_vertex_status status = sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p);
            if (first + reserve > 128) {
                CHECK(status == SGX535_VERTEX_RANGE && !memcmp(&p, &before, sizeof(p)));
                continue;
            }
            CHECK(status == SGX535_VERTEX_OK);
            CHECK((p.words[1] >> 8 & 0x7ffu) == first);
            CHECK((p.words[1] & 15u) + 1u == words && !(p.words[1] & 0xf0u));
            CHECK(p.data_words == 12 && p.word_count == 16);
        }
    }
    {
        struct sgx535_vertex_pds_layout in = {8, {{0}}, {1, 2, 3}};
        struct sgx535_vertex_pds p;
        for (uint32_t e = 0; e < 8; e++)
            in.element[e] = (struct sgx535_vertex_pds_element){16u * e, 16, 512};
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_OK);
        CHECK(p.data_words == 36 && p.word_count == 47);
        CHECK(p.words[p.source_word[7] + 1u] == 0x700fu);
    }
    /* Refusals leave the output alone. */
    {
        struct sgx535_vertex_pds_layout in = {1, {{0, 4, 16}}, {0}};
        struct sgx535_vertex_pds p, before;
        memset(&p, 0x5a, sizeof(p));
        before = p;
        in.element[0].primary = 2;
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_RANGE);
        in.element[0] = (struct sgx535_vertex_pds_element){0, 17, 16};
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_RANGE);
        in.element[0] = (struct sgx535_vertex_pds_element){0, 4, 18};
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_RANGE);
        in.element[0] = (struct sgx535_vertex_pds_element){0, 4, 0x10000};
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_RANGE);
        in.element_count = 0;
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_INVALID);
        in.element_count = 5;
        for (uint32_t e = 0; e < 5; e++)
            in.element[e] = (struct sgx535_vertex_pds_element){4u * e, 4, 4u + 4u * e};
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &in, &p) == SGX535_VERTEX_UNSUPPORTED);
        CHECK(!memcmp(&p, &before, sizeof(p)));
    }
}

static void test_secondary(void)
{
    const uint32_t task[3] = {0x1a, 0, 0};
    const uint32_t code[] = {0x07030223, 0x07040345, 0xaf000000};
    struct sgx535_vertex_secondary p;
    /* tri, f8400300: 24 dwords as 2 lines of 12. */
    CHECK(sgx535_vertex_secondary_build(SGX_USE_SGX535, 24, task, &p) == SGX535_VERTEX_OK);
    CHECK(p.data_words == 12 && p.word_count == 15 && p.transfer_count == 1);
    CHECK(p.words[1] == 0x0160001b && p.words[2] == 0x1a && p.words[3] == 0 && p.words[8] == 0);
    CHECK(!memcmp(p.words + 12, code, sizeof(code)) && p.source_word[0] == 0);
    /* ff, f8400420: 96 dwords as 6 lines of 16. */
    CHECK(sgx535_vertex_secondary_build(SGX_USE_SGX535, 96, task, &p) == SGX535_VERTEX_OK);
    CHECK(p.words[1] == 0x01e0005f && !memcmp(p.words + 12, code, sizeof(code)));
    /* One line; and a prime count as 16 x 7 plus a line of 15. */
    CHECK(sgx535_vertex_secondary_build(SGX_USE_SGX535, 7, task, &p) == SGX535_VERTEX_OK &&
          p.words[1] == 6);
    CHECK(sgx535_vertex_secondary_build(SGX_USE_SGX535, 127, task, &p) == SGX535_VERTEX_OK);
    CHECK(p.transfer_count == 2 && p.words[1] == (15u << 21 | 6u << 4 | 15u));
    CHECK(p.words[3] == (112u << 8 | 14u) && p.source_offset[1] == 448 && p.source_word[1] == 2);
    CHECK(p.words[4] == 0x1a && p.words[12] == 0x07030223 && p.words[13] == 0x07070223);
    CHECK(p.words[14] == 0x07080345 && p.words[15] == 0xaf000000 && p.word_count == 16);
    for (uint32_t n = 1; n <= SGX535_VERTEX_CONSTANTS; n++) {
        uint32_t total = 0;
        CHECK(sgx535_vertex_secondary_build(SGX_USE_SGX535, n, task, &p) == SGX535_VERTEX_OK);
        for (uint32_t t = 0; t < p.transfer_count; t++) {
            uint32_t d = p.words[2u * t + 1u], columns = (d & 15u) + 1u;
            uint32_t lines = (d >> 4 & 15u) + 1u;
            CHECK((d >> 8 & 0x7ffu) == total && (lines == 1u || (d >> 21 & 15u) + 1u == columns));
            CHECK(p.source_offset[t] == total * 4u);
            total += lines * columns;
        }
        CHECK(total == n);
    }
    CHECK(sgx535_vertex_secondary_build(SGX_USE_SGX535, 0, task, &p) == SGX535_VERTEX_INVALID);
    CHECK(sgx535_vertex_secondary_build(SGX_USE_SGX535, SGX535_VERTEX_CONSTANTS + 1u, task, &p) ==
          SGX535_VERTEX_INVALID);
}

/* ---- an independent model of the emitted words ---- */

/* Stand-ins (no libm): distinct per operation, the same on both sides. */
static float absolute(float v)
{
    return v < 0.0f ? -v : v;
}
/* MIN and MAX return the operand that is no NaN, as the hardware's do. */
static float minimum(float a, float b)
{
    return b < a || a != a ? b : a;
}
static float maximum(float a, float b)
{
    return b > a || a != a ? b : a;
}
static float unary(unsigned f, float a)
{
    return f == 0 ? 1.0f / a : f == 1 ? a * 0.5f + 3.0f : f == 2 ? a - 1.0f : a * 2.0f;
}
static float floored(float a) /* floor's stand-in */
{
    return a * 0.75f - 2.0f;
}

/* A sampler's state word K as the model reads it: three consecutive SA words. */
#define TEXTURE_WORD(sampler, k) (UINT32_C(0x7e000000) | (uint32_t)(sampler) << 4 | (uint32_t)(k))
struct machine {
    float r[128], o[128], pa[128], sa[128];
    float reg[SGX535_VERTEX_REGISTERS]; /* the IR's registers, for evaluate() */
    const uint32_t *cb0;
    uint32_t cb0_va, cb0_words;
    /* The instance's local area (ldld, stld): LOCAL_WORDS dwords at LOCAL_VA, shared by
     * every instance, this one's number and USE pipe. A violation of the access contracts
     * stops the run with ERROR set when TOLERATE, else it aborts. */
    uint32_t *local, local_va, local_words, instance, pipe;
    bool tolerate;
    bool usse_sums; /* an fmad rounds as the USSE's (sgx535_sim_multiply_add), else as the host */
    const char *error;
    /* The MTE planes an fdpc updated, and the output dword each took its distance from. */
    unsigned planes;
    uint8_t plane_dword[8];
    /* The texel an smp returns for a sampler (named by its three SA words) at U, V and LOD, and
     * a cube map's (smp3d) at S, T, R and LOD. */
    uint32_t (*texel)(unsigned sampler, float u, float v, float lod);
    uint32_t (*texel_cube)(unsigned sampler, float s, float t, float r, float lod);
    unsigned samples; /* the smp instructions run */
};
static uint32_t bits_of(const float *f)
{
    uint32_t bits;
    memcpy(&bits, f, sizeof(bits));
    return bits;
}
static void put_bits(float *f, uint32_t bits)
{
    memcpy(f, &bits, sizeof(bits));
}

/* The F32 of a half: a NaN keeps its sign and payload. */
static uint32_t half_reference(uint32_t h)
{
    const uint32_t sign = (h & 0x8000u) << 16, exponent = h >> 10 & 31u, mantissa = h & 1023u;
    const float subnormal = (float)mantissa * 0x1p-24f;
    if (!exponent)
        return sign | bits_of(&subnormal);
    return sign | (exponent == 31u ? 255u : exponent + 112u) << 23 | mantissa << 13;
}
static float *bank(struct machine *m, unsigned b)
{
    return b == 0 ? m->r : b == 1 ? m->o : b == 2 ? m->pa : m->sa;
}
static float modify(float v, uint32_t high, unsigned negate_bit)
{
    if (high >> (negate_bit + 1u) & 1u)
        v = absolute(v);
    return high >> negate_bit & 1u ? -v : v;
}
/* TEST's result on V: STST 11:10 (1 sign set, 2 clear), ZTST 9:8 (1 zero,
 * 2 non-zero), combined by AND (bit 7) or OR; an absent test is AND's identity. */
static bool tested(uint32_t hi, float v)
{
    unsigned st = hi >> 10 & 3u, zt = hi >> 8 & 3u, and = hi >> 7 & 1u;
    bool sign = signbit(v), zero = v == 0.0f;
    bool s = st == 1u ? sign : st == 2u ? !sign : and, z = zt == 1u ? zero : zt == 2u ? !zero : and;
    CHECK(st != 3u && zt != 3u && (st || zt));
    return and ? s && z : s || z;
}
#define VIOLATION(m, text)                                                                         \
    do {                                                                                           \
        CHECK((m)->tolerate);                                                                      \
        (m)->error = text;                                                                         \
        return;                                                                                    \
    } while (0)
static void run(const struct sgx535_vertex_code *c, struct machine *m)
{
    bool p0 = false, loading[128] = {false};
    unsigned pending = 128, stores = 0; /* stores: 0 none, 1 not fenced, 2 idf issued */
    uint32_t load[4] = {0}, loaded[128] = {0}, in_flight = 0;
    int sampling = -1; /* the register of the sample in flight, else -1 */
    uint32_t texel = 0;
    m->error = NULL;
    for (uint32_t i = 0, steps = 0;; i++) {
        uint32_t lo = c->words[2u * i], hi = c->words[2u * i + 1u];
        unsigned dst = lo >> 21 & 127u, op = hi >> 27;
        float *d = hi & 1u ? m->o : m->r;
        float a = modify(bank(m, lo >> 30)[lo >> 7 & 127u], hi, 5);
        float b = modify(bank(m, lo >> 28 & 3u)[lo & 127u], hi, 3);
        CHECK(i < c->instruction_count && ++steps < 1000000u);
        if (lo == 0xa0200000u && hi == 0xfb275000u) { /* the emit, also opcode 31 */
            CHECK(i + 1u == c->instruction_count && pending == 128);
            if (in_flight)
                VIOLATION(m, "the program ends with a local load not waited for");
            if (stores)
                VIOLATION(m, "the program ends with a local store not fenced");
            if (sampling >= 0)
                VIOLATION(m, "the program ends with a sample not waited for");
            return;
        }
        if (hi == 0xf9200000u) { /* wdf drc0 makes the loads and the sample in flight visible */
            CHECK(!lo);
            if (sampling >= 0) {
                put_bits(m->r + sampling, texel);
                sampling = -1;
            }
            if (pending <= 124) {
                memcpy(m->r + pending, load, sizeof(load));
                pending = 128;
            }
            for (unsigned r = 0; in_flight && r < 128; r++)
                if (loading[r]) {
                    put_bits(m->r + r, loaded[r]);
                    loading[r] = false;
                    in_flight--;
                }
            if (stores == 2)
                stores = 0;
            continue;
        }
        if (hi == 0xf8200000u) { /* idf drc0, the ST path: the stores reach memory, then wdf */
            CHECK(!lo);
            if (in_flight)
                VIOLATION(m, "an idf with a local load not waited for");
            stores = stores == 1 ? 2 : stores;
            continue;
        }
        CHECK(pending == 128);                 /* this encoder waits immediately after a fetch4 */
        if (in_flight && op != 21 && op != 29) /* a load group: offsets and loads, then wdf */
            VIOLATION(m, "a local load is not waited for");
        if (op == 28) { /* smp2dreplace rD, rC, saN, rL|saL|paL, drc0: u, v at rC, rC + 1 (smp3d: s,
                         * t, r at rC to rC + 2) */
            const unsigned coord = lo >> 14 & 127u, state = lo >> 7 & 127u,
                           dim = (hi >> 10 & 3u) + 1u;
            uint32_t word = bits_of(m->sa + state);
            /* skipinv, bit 12, UV or UVS, REPLACE: no end, predicate, sync, extension or other
             * bank */
            CHECK(dim == 2u || dim == 3u);
            CHECK(hi == (UINT32_C(28) << 27 | 1u << 23 | 1u << 12 | (dim - 1u) << 10 | 2u << 8));
            CHECK((lo >> 30) == 3u && dst < SGX535_VERTEX_TEMPS && coord + dim <= 128u &&
                  state + 2u < 128u);
            if (sampling >= 0)
                VIOLATION(m, "a second sample in flight");
            /* Unverified: nothing measured lets a sample's result share a register with its coordinates */
            if (dst >= coord && dst < coord + dim)
                VIOLATION(m, "a sample's destination is one of its coordinate registers");
            /* Unverified: nothing measured lets a sample's result share its LOD's register */
            if (!(lo >> 28 & 3u) && (lo & 127u) == dst)
                VIOLATION(m, "a sample's destination is its LOD register");
            for (unsigned k = 0; k < 3; k++)
                CHECK(bits_of(m->sa + state + k) == TEXTURE_WORD((word >> 4) & 0x3fu, k));
            CHECK(dim == 2u ? m->texel != NULL : m->texel_cube != NULL);
            texel = dim == 2u ? m->texel((word >> 4) & 0x3fu, m->r[coord], m->r[coord + 1u],
                                         bank(m, lo >> 28 & 3u)[lo & 127u])
                              : m->texel_cube((word >> 4) & 0x3fu, m->r[coord], m->r[coord + 1u],
                                              m->r[coord + 2u], bank(m, lo >> 28 & 3u)[lo & 127u]);
            put_bits(m->r + dst, 0x7fc0deadu); /* not readable before the wdf */
            sampling = (int)dst;
            m->samples++;
            continue;
        }
        uint32_t memory_hi = hi | 1u << 23;
        if (memory_hi == 0x40811cccu) { /* pcku16f32 rD.bytemask0011, source, #0.0 */
            float index = bank(m, lo >> 30)[lo >> 7 & 127u];
            /* The valid fixture indices are integral before the pack. Use
             * all ones for invalid conversions to exercise the address mask,
             * without assuming their actual hardware result. */
            uint32_t low = index >= 0.0f && index <= 65535.0f ? (uint32_t)index : 65535u;
            CHECK((lo & 0x301fc07fu) == 0x20000000u);
            put_bits(m->r + dst, 0xdead0000u | low);
            continue;
        }
        if (memory_hi == 0x50a30000u) { /* and rD, g17, #1: the USE pipe number's bit */
            CHECK((lo >> 28) == 6u && (lo >> 7 & 127u) == 0x51u && (lo & 127u) == 1u);
            put_bits(m->r + dst, m->pipe & 1u);
            continue;
        }
        if (op == 10) { /* and rD, rS, saMask */
            CHECK((lo >> 30) == 0 && (lo >> 28 & 3u) == 3u && !(hi & 3u));
            put_bits(m->r + dst, bits_of(m->r + (lo >> 7 & 127u)) & bits_of(m->sa + (lo & 127u)));
            continue;
        }
        if (memory_hi == 0xa8820080u || memory_hi == 0xa8800080u) {
            /* imae.u rD, rS.low, #4.low or rT.low, saK, u32 */
            const bool four = memory_hi == 0xa8820080u;
            const uint32_t factor = four ? 4u : bits_of(m->r + (lo >> 7 & 127u)) & 65535u;
            CHECK((lo >> 28) == (four ? 11u : 3u) && (!four || (lo >> 7 & 127u) == 4u));
            put_bits(m->r + dst, bits_of(m->sa + (lo & 127u)) +
                                     factor * (bits_of(m->r + (lo >> 14 & 127u)) & 65535u));
            continue;
        }
        if ((op == 29 || op == 30) && memory_hi != 0xe8833000u) {
            /* ldld rD, [base,+rO], #0, drc0 (bpcache) or stld [base,+rO], rS, AMODE local: the
             * base a temporary or SA; the address is base + (rO >> 16) x instance + (rO & 0xffff) */
            const bool is_load = op == 29, sa = hi >> 18 & 1u;
            const uint32_t offset = bits_of(m->r + (lo >> 7 & 127u));
            const uint32_t base = bits_of((sa ? m->sa : m->r) + (lo >> 14 & 127u));
            const uint32_t address = base + (offset >> 16) * m->instance + (offset & 65535u);
            CHECK((hi & ~UINT32_C(0x40004)) == (is_load ? 0xe8a90400u : 0xf0a00400u) &&
                  (hi >> 18 & 1u) == (hi >> 2 & 1u));
            CHECK(is_load ? (lo & 0xf000007fu) == 0x20000000u : !(lo >> 21));
            if (is_load && stores)
                VIOLATION(m, "a load while a local store is not fenced");
            if ((address & 3u) || address < m->local_va ||
                (address - m->local_va) / 4u >= m->local_words)
                VIOLATION(m, "a local access outside the area");
            if (is_load && !loading[dst] && in_flight >= 4u)
                VIOLATION(m, "more than four local loads in flight"); /* group size unverified */
            if (is_load) {
                loaded[dst] = m->local[(address - m->local_va) / 4u];
                put_bits(m->r + dst, 0x7fc0deadu); /* not readable before the wdf */
                in_flight += !loading[dst];
                loading[dst] = true;
            } else {
                m->local[(address - m->local_va) / 4u] = bits_of(m->r + (lo & 127u));
                stores = 1;
            }
            continue;
        }
        if (memory_hi == 0xe8833000u) { /* ldad.fetch4 rD, [rS,+#0], drc0 */
            uint32_t base = bits_of(m->r + (lo >> 14 & 127u));
            uint32_t address = base + 4u; /* FETCH starts after the base dword */
            uint32_t offset = address - m->cb0_va;
            CHECK((lo & 0xf0003fffu) == 0xa0000000u && dst <= 124);
            CHECK(m->cb0 && m->cb0_words >= 4 && address > base && address >= m->cb0_va &&
                  !(offset & 3u) && offset / 4u <= m->cb0_words - 4u);
            memcpy(load, m->cb0 + offset / 4u, sizeof(load));
            pending = dst;
            continue;
        }
        if (sampling >= 0 && d == m->r && dst == (unsigned)sampling)
            VIOLATION(m, "a register written while its sample is in flight");
        if ((hi & ~0x0083f1f1u) == 0xfc200000u) { /* limm: independent raw field decode */
            CHECK(!(lo >> 28) && !(hi & 0x000c0002u));
            put_bits(d + dst, (lo & 0x1fffffu) | (hi >> 4 & 31u) << 21 | (hi >> 12 & 63u) << 26);
            continue;
        }
        if (op == 31) { /* br: relative, in instructions; EPRED none, p0 (1) or !p0 (5) */
            unsigned pred = hi >> 24 & 7u;
            if (sampling >= 0)
                VIOLATION(m, "a branch with a sample in flight");
            CHECK((hi & ~(7u << 24)) == (31u << 27 | 1u << 6) && !(lo >> 12) &&
                  (pred == 0u || pred == 1u || pred == 5u));
            if (pred == 0u || (pred == 1u && p0) || (pred == 5u && !p0))
                i = (uint32_t)((int32_t)i + ((int32_t)(lo << 20) >> 20)) - 1u;
            continue;
        }
        if (op == 9) { /* test: fsub into p0, no writeback (the c0 sink); src2 may be c48 or c52 */
            float right = bank(m, lo >> 28 & 3u)[lo & 127u];
            if (hi & (1u << 16)) {
                CHECK((lo >> 28 & 3u) == 1u && ((lo & 127u) == 48u || (lo & 127u) == 52u));
                right = (lo & 127u) == 52u ? 1.0f : 0.0f;
                hi &= ~(1u << 16);
            }
            CHECK((hi & ~(0xf80u | 1u << 23)) == (9u << 27 | 1u << 19 | 1u << 12 | 1u) &&
                  (lo >> 14 & 127u) == 14u && !dst);
            p0 = tested(hi, bank(m, lo >> 30)[lo >> 7 & 127u] - right);
            continue;
        }
        if (op == 2) { /* fdpc.repeat2 oD, rS, c52: the sources step by one per iteration (rS, rS+1;
                        * c52, c53 are both 1.0), and the sum is written once, to D + 1 */
            const unsigned plane = lo >> 15 & 7u, first = lo >> 7 & 127u;
            CHECK((hi | 1u << 23) == UINT32_C(0x10a11001) && (lo >> 14 & 1u) && !(lo >> 18 & 7u));
            CHECK((lo >> 28) == 1u && (lo & 127u) == 52u && first < 127u);
            CHECK(dst + 1u < 128u);
            m->o[dst + 1u] = m->r[first] * 1.0f + m->r[first + 1u] * 1.0f;
            CHECK(!(m->planes >> plane & 1u));
            m->planes |= 1u << plane;
            m->plane_dword[plane] = (uint8_t)(dst + 1u);
            continue;
        }
        /* a select's moves: mov or fmax(s, s) under p0 (EPRED 1) */
        unsigned pred = hi >> 24 & 7u;
        CHECK(pred <= 1u && (!pred || op == 5u || op == 3u));
        hi &= ~(7u << 24);
        if (pred && !p0)
            continue;
        CHECK(!(hi & 2u) && !(hi >> 19 & 1u));
        hi |= 1u << 23; /* skipinv, clear on a uniform instruction */
        const unsigned repeat = hi >> 12 & 15u;
        CHECK(!(hi >> 18 & 1u) && (!repeat || (op == 5u && !pred))); /* no end, a plain mov's */
        hi &= ~(15u << 12);
        if (op == 8) { /* unpckf32<format>[.scale]: the source dword's part from a byte */
            uint32_t bits, format = hi >> 9 & 7u, scale = lo >> 18 & 1u, lane = lo >> 16 & 3u;
            if (sampling >= 0 && (lo >> 30) == 0u && (lo >> 7 & 127u) == (unsigned)sampling)
                VIOLATION(m, "a texel read before its sample is waited for");
            memcpy(&bits, &bank(m, lo >> 30)[lo >> 7 & 127u], 4);
            CHECK((hi & ~0xe01u) == 0x40a101bcu && (lo & 0x3018007fu) == 0x20000000u);
            bits >>= 8u * lane;
            if (format <= 1u) {
                CHECK(!format || !scale);
                d[dst] = format ? (float)(int8_t)(bits & 255u)
                                : (float)(bits & 255u) / (scale ? 255.0f : 1.0f);
            } else if (format == 5u) {
                CHECK(!(lane & 1u) && !scale);
                put_bits(d + dst, half_reference(bits & 0xffffu));
            } else {
                CHECK((format == 3u || format == 4u) && !(lane & 1u) && (format != 4u || !scale));
                d[dst] = format == 4u ? (float)(int16_t)(bits & 0xffffu)
                                      : (float)(bits & 0xffffu) / (scale ? 65535.0f : 1.0f);
            }
        } else if (op == 5) { /* mov */
            float value = bank(m, lo >> 30)[lo >> 7 & 127u];
            if (hi & (1u << 17)) { /* S1BEXT: the special constant c48, 0.0 */
                CHECK(lo >> 30 == 1u && (lo >> 7 & 127u) == 48u);
                value = 0.0f;
                hi &= ~(1u << 17);
            }
            CHECK((hi & ~1u) == 0x28a10000u && (lo >> 28 & 3u) == 2u && !(lo >> 14 & 127u));
            d[dst] = value;
            CHECK(!repeat || ((lo >> 30) == 2u && dst + repeat < 128u && (lo >> 7 & 127u) == dst));
            for (unsigned k = 1; k <= repeat; k++) /* source and destination step by one */
                d[dst + k] = m->pa[dst + k];
        } else if (op == 0 && (hi >> 9 & 3u) == 3u) { /* ffrc: a - floor(b) */
            CHECK((hi & 0x07fff804u) == 0x00a00000u && !(lo >> 14 & 127u));
            d[dst] = a - floored(b);
        } else if (op == 0) { /* fmad: src0 a temporary or PA */
            if (hi & (1u << 17)) {
                CHECK(lo >> 30 == 1u && ((lo >> 7 & 127u) == 39u || (lo >> 7 & 127u) == 52u) &&
                      !(hi & 0x60u));
                a = (lo >> 7 & 127u) == 52u ? 1.0f : 0x1p-16f;
                hi &= ~(1u << 17);
            }
            if (hi & (1u << 16)) {
                CHECK((lo >> 28 & 3u) == 1u && (lo & 127u) == 48u && !(hi & 0x18u));
                b = 0.0f;
                hi &= ~(1u << 16);
            }
            float s0 = modify((hi & 4u ? m->pa : m->r)[lo >> 14 & 127u], hi, 7);
            volatile float product = s0 * a;
            CHECK((hi & 0x07fff600u) == 0x00a00000u);
            d[dst] = m->usse_sums ? sgx535_sim_multiply_add(s0, a, b) : product + b;
        } else if (op == 3) { /* fmin/fmax; a source may be c52 (1.0) with its modifiers */
            if (hi & (1u << 17)) {
                CHECK(lo >> 30 == 1u && (lo >> 7 & 127u) == 52u);
                a = modify(1.0f, hi, 5);
                hi &= ~(1u << 17);
            }
            if (hi & (1u << 16)) {
                CHECK((lo >> 28 & 3u) == 1u && (lo & 127u) == 52u);
                b = modify(1.0f, hi, 3);
                hi &= ~(1u << 16);
            }
            CHECK((hi & 0x07fffc04u) == 0x00a00000u && !(lo >> 14 & 127u));
            d[dst] = hi & 0x200u ? maximum(a, b) : minimum(a, b);
        } else if (op == 1) { /* frcp/frsq/flog/fexp */
            unsigned f = hi >> 9 & 3u;
            CHECK((hi & 0x07fff804u) == 0x00a00000u && !(lo & 0x301fc07fu));
            d[dst] = unary(f, a);
        } else
            CHECK(!"opcode");
    }
}
static const float *source_word(const struct sgx535_vertex_source *s, const float *value,
                                const struct machine *m)
{
    return (s->kind == SGX535_VERTEX_VALUE       ? value
            : s->kind == SGX535_VERTEX_ATTRIBUTE ? m->pa
            : s->kind == SGX535_VERTEX_REGISTER  ? m->reg
                                                 : m->sa) +
           s->index;
}
static float source(const struct sgx535_vertex_source *s, const float *value,
                    const struct machine *m)
{
    float v = *source_word(s, value, m);
    if (s->absolute)
        v = absolute(v);
    return s->negate ? -v : v;
}
static float fixed_reference(uint32_t bits)
{
    int64_t signed_value = (int64_t)bits - (bits >> 31 ? INT64_C(4294967296) : 0);
    return (float)((double)signed_value / 65536.0);
}

static float word_reference(uint32_t bits, bool sign, bool normalized)
{
    int64_t signed_value = (int64_t)bits - (bits >> 31 ? INT64_C(4294967296) : 0);
    float value = sign ? (float)signed_value : (float)bits;
    return normalized ? value / (sign ? 2147483647.0f : 4294967295.0f) : value;
}

/* A cutoff sample's LOD: -1.0 where 2 * LOD - 1.0 is zero or negative (a NaN by its sign), else
 * the LOD. */
static float cutoff_lod(float lod)
{
    volatile float twice = lod * 1.0f + lod, d;
    d = twice - 1.0f;
    return signbit(d) || d == 0.0f ? -1.0f : lod;
}
/* The IR's results. A plain MOV and the stores copy bits: a float's way through the x87 registers
 * sets the quiet bit of a signalling NaN, which an unpacked half may be. */
static void evaluate(const struct sgx535_vertex_instruction *in, uint32_t count, struct machine *m)
{
    static float value[SGX535_VERTEX_MAX_INSTRUCTIONS];
    bool p0 = false;
    for (uint32_t i = 0, steps = 0; i < count; i++) {
        float a = source(&in[i].source[0], value, m), b = source(&in[i].source[1], value, m);
        float c = source(&in[i].source[2], value, m);
        float fourth = source(&in[i].source[3], value, m), v;
        CHECK(++steps < 1000000u);
        switch (in[i].opcode) {
        case SGX535_VERTEX_TEST: {
            volatile float d = a - b;
            static const bool gt[] = {1, 1, 0, 0, 0, 1}, eq[] = {0, 1, 1, 0, 1, 0},
                              lt[] = {0, 0, 0, 1, 1, 1};
            p0 = d > 0.0f    ? gt[in[i].condition]
                 : d == 0.0f ? eq[in[i].condition]
                             : lt[in[i].condition];
            continue;
        }
        case SGX535_VERTEX_BR:
            if (in[i].condition == SGX535_VERTEX_ALWAYS ||
                (in[i].condition == SGX535_VERTEX_IF_P0) == p0)
                i = in[i].target - 1u;
            continue;
        case SGX535_VERTEX_MOV:
            v = a;
            if (!in[i].source[0].absolute && !in[i].source[0].negate)
                put_bits(&v, bits_of(source_word(&in[i].source[0], value, m)));
            break;
        case SGX535_VERTEX_MAD: {
            volatile float product = a * b;
            v = product + c;
            break;
        }
        case SGX535_VERTEX_MIN:
            v = minimum(a, b);
            break;
        case SGX535_VERTEX_MAX:
            v = maximum(a, b);
            break;
        case SGX535_VERTEX_FRC:
            v = a - floored(b);
            break;
        case SGX535_VERTEX_SELECT:
            v = a != 0.0f ? b : c;
            break;
        case SGX535_VERTEX_SAMPLE:
            put_bits(&v, m->texel((bits_of(m->sa + in[i].target) >> 4) & 0x3fu, a, b,
                                  in[i].condition ? cutoff_lod(c) : c));
            break;
        case SGX535_VERTEX_SAMPLE_CUBE:
            put_bits(&v, m->texel_cube((bits_of(m->sa + in[i].target) >> 4) & 0x3fu, a, b, c,
                                       in[i].condition ? cutoff_lod(fourth) : fourth));
            break;
        case SGX535_VERTEX_UNPACK_F16:
            CHECK(in[i].source[0].kind == SGX535_VERTEX_ATTRIBUTE);
            put_bits(&v, half_reference(bits_of(m->pa + in[i].source[0].index) >>
                                            (16u * in[i].condition) &
                                        0xffffu));
            break;
        case SGX535_VERTEX_CLIP:
            m->planes |= 1u << in[i].target;
            m->plane_dword[in[i].target] = (uint8_t)in[i].output;
            v = a;
            break;
        default:
            if (in[i].opcode >= SGX535_VERTEX_UNPACK) {
                uint32_t bits, kind = (in[i].opcode - SGX535_VERTEX_UNPACK) / 4u;
                memcpy(&bits,
                       in[i].source[0].kind == SGX535_VERTEX_VALUE ? &value[in[i].source[0].index]
                                                                   : &m->pa[in[i].source[0].index],
                       4);
                bits >>= 8u * ((in[i].opcode - SGX535_VERTEX_UNPACK) % 4u);
                v = kind == SGX535_VERTEX_U8_UNORM    ? (float)(bits & 255u) / 255.0f
                    : kind == SGX535_VERTEX_S8        ? (float)(int8_t)(bits & 255u)
                    : kind == SGX535_VERTEX_U16_UNORM ? (float)(bits & 0xffffu) / 65535.0f
                    : kind == SGX535_VERTEX_U8        ? (float)(bits & 255u)
                    : kind == SGX535_VERTEX_U16       ? (float)(bits & 0xffffu)
                    : kind == SGX535_VERTEX_S16_16    ? fixed_reference(bits)
                    : kind >= SGX535_VERTEX_U32
                        ? word_reference(
                              bits, kind == SGX535_VERTEX_S32 || kind == SGX535_VERTEX_S32_SNORM,
                              kind >= SGX535_VERTEX_U32_UNORM)
                        : (float)(int16_t)(bits & 0xffffu);
            } else
                v = unary(in[i].opcode - SGX535_VERTEX_RCP, a);
            break;
        }
        put_bits(in[i].output >= 0 ? &m->o[in[i].output]
                 : in[i].reg       ? &m->reg[in[i].reg - 1u]
                                   : &value[i],
                 bits_of(&v));
    }
}

static uint32_t rng_state = 0x535121u;
static uint32_t rnd(uint32_t n)
{
    rng_state = rng_state * 1103515245u + 12345u;
    return (rng_state >> 8) % n;
}
/* a program for both cores has the first 96 alone */
static uint32_t random_attributes = SGX535_VERTEX_ATTRIBUTES;
static struct sgx535_vertex_source random_source(uint32_t defined, const int *values,
                                                 bool modifiers)
{
    struct sgx535_vertex_source s = {0};
    uint32_t kind = rnd(defined ? 4 : 2);
    if (kind >= 2) {
        /* One of the last 32 values: at most 33 live, under the 48 temporaries. */
        uint32_t window = defined < 32u ? defined : 32u;
        s.kind = SGX535_VERTEX_VALUE;
        s.index = (uint16_t)values[defined - 1u - rnd(window)];
    } else {
        s.kind = kind ? SGX535_VERTEX_CONSTANT : SGX535_VERTEX_ATTRIBUTE;
        s.index = (uint16_t)rnd(kind ? SGX535_VERTEX_CONSTANTS : random_attributes);
    }
    if (modifiers) {
        s.negate = (uint8_t)rnd(2);
        s.absolute = (uint8_t)(rnd(4) == 0);
    }
    return s;
}

static uint32_t sim_texel(void *data, unsigned sampler, unsigned plane, const float coord[3],
                          unsigned dim);
/* The program for SGX545 against SGX535's words, both on the USSE model, on the inputs of M in the
 * first instance and shifted ones in the others. Instances that run in turn are four runs, each of
 * one instance's inputs. */
static void same_on_545(const struct sgx535_vertex_instruction *in, uint32_t count,
                        uint32_t outputs, const struct sgx535_vertex_code *c535,
                        const struct machine *m)
{
    static struct sgx535_sim sim[2];
    static uint32_t words[2u * SGX535_VERTEX_MAX_CODE];
    static struct sgx535_vertex_code c545;
    unsigned phases = 0;
    CHECK(sgx535_vertex_encode_within(SGX_USE_SGX545, in, count, outputs, SGX535_VERTEX_USUAL_TEMPS,
                                      SGX535_VERTEX_MAX_CODE, NULL, &c545) == SGX535_VERTEX_OK);
    CHECK(c545.core == SGX_USE_SGX545 && c535->core == SGX_USE_SGX535);
    CHECK(c545.per_instance == c535->per_instance);
    for (unsigned turn = 0; turn < (c535->per_instance ? 4u : 1u); turn++) {
        memset(sim, 0, sizeof(sim));
        for (unsigned r = 0; r < 128; r++) {
            sim[0].sa[r] = bits_of(&m->sa[r]);
            for (unsigned p = 0; p < 4; p++)
                sim[0].pixel[p].pa[r] =
                    sgx535_sim_bits(m->pa[r] + (float)(c535->per_instance ? turn : p));
        }
        sim[1] = sim[0];
        for (unsigned k = 0; k < 2; k++)
            sim[k].sample = sim_texel, sim[k].sample_data = &sim[k];
        memcpy(words, c535->words, 8u * c535->instruction_count);
        words[2u * c535->instruction_count - 2u] = SGX535_VERTEX_NOP_END_LOW; /* for the emit */
        words[2u * c535->instruction_count - 1u] = SGX535_VERTEX_NOP_END_HIGH;
        CHECK(sgx535_sim_run(&sim[0], words, c535->instruction_count));
        sgx535_sim_core = 545;
        if (!sgx535_sim_run_phases(&sim[1], c545.words, c545.instruction_count, c545.temps,
                                   &phases)) {
            fprintf(stderr, "SGX545: %s\n", sim[1].error);
            CHECK(false);
        }
        sgx535_sim_core = 535;
        CHECK(phases == 2 && sim[1].sent);
        for (unsigned p = 0; p < 4; p++)
            for (uint32_t o = 0; o < outputs; o++) {
                const uint32_t a = sim[0].pixel[p].o[o], b = sim[1].pixel[p].o[o];
                CHECK(a == b || (isnan(sgx535_sim_f32(a)) && isnan(sgx535_sim_f32(b))));
            }
    }
}

static void test_programs(void)
{
    static struct sgx535_vertex_instruction in[SGX535_VERTEX_MAX_INSTRUCTIONS];
    static struct sgx535_vertex_code code;
    static int values[SGX535_VERTEX_MAX_INSTRUCTIONS];
    for (unsigned trial = 0; trial < 4000; trial++) {
        uint32_t outputs = 1u + rnd(SGX535_VERTEX_OUTPUTS), count = 0, defined = 0, next = 0;
        uint32_t body = rnd(trial < 3000 ? 40 : 200);
        random_attributes = trial & 1u ? 96 : SGX535_VERTEX_ATTRIBUTES;
        struct machine m, model;
        bool written[SGX535_VERTEX_OUTPUTS] = {0};
        for (uint32_t i = 0; i < body + outputs; i++) {
            struct sgx535_vertex_instruction *x = &in[count];
            bool out = i >= body;
            memset(x, 0, sizeof(*x));
            x->opcode = (uint8_t)rnd(SGX535_VERTEX_FRC + 1u);
            for (unsigned k = 0; k < 3; k++)
                if (k < (x->opcode == SGX535_VERTEX_MAD                                     ? 3u
                         : x->opcode <= SGX535_VERTEX_MOV                                   ? 1u
                         : x->opcode <= SGX535_VERTEX_MAX || x->opcode == SGX535_VERTEX_FRC ? 2u
                                                                                            : 1u))
                    x->source[k] = random_source(defined, values, x->opcode != SGX535_VERTEX_MOV);
            if (out) {
                while (written[next])
                    next++;
                written[next] = true;
                x->output = (int8_t)next;
            } else {
                x->output = -1;
                values[defined++] = (int)count;
            }
            count++;
        }
        CHECK(sgx535_vertex_encode(in, count, outputs, &code) == SGX535_VERTEX_OK);
        CHECK(code.temps <= SGX535_VERTEX_USUAL_TEMPS);
        memset(&m, 0, sizeof(m));
        for (unsigned r = 0; r < 128; r++) {
            m.pa[r] = (float)((int)rnd(2001) - 1000) / 256.0f + 0.5f;
            m.sa[r] = (float)((int)rnd(2001) - 1000) / 64.0f + 0.25f;
            m.r[r] = m.o[r] = -12345.0f;
        }
        model = m;
        if (random_attributes == 96)
            same_on_545(in, count, outputs, &code, &m);
        evaluate(in, count, &model);
        run(&code, &m);
        for (uint32_t o = 0; o < outputs; o++)
            CHECK(!memcmp(&m.o[o], &model.o[o], 4) ||
                  (m.o[o] != m.o[o] && model.o[o] != model.o[o]));
    }
    random_attributes = SGX535_VERTEX_ATTRIBUTES;
}

/* SELECT reads only its chosen side: an unselected infinity (1/0) or NaN
 * (0 * 1/0) leaves the other side exact. Its destination may hold X (X dies
 * there and has the lowest temporary), Y, or neither (both stay live), and
 * either side may carry modifiers. The condition is pa2: +0, -0, 1, -3, NaN. */
static void test_select(void)
{
    const struct sgx535_vertex_source pa0 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 0},
                                      pa1 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 1},
                                      pa2 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 2},
                                      sa1 = {SGX535_VERTEX_CONSTANT, 0, 0, 1};
    static const float condition[] = {0.0f, -0.0f, 1.0f, -3.0f, NAN};
    for (unsigned form = 0; form < 4; form++) {
        /* v0 = 1/pa0 (pa0 = 0: infinity), v1 = v0 * pa1 (pa1 = 0: NaN), v2 = pa1 + sa1 */
        struct sgx535_vertex_instruction in[6] = {
            {.opcode = SGX535_VERTEX_RCP, .output = -1, .source = {pa0}},
            {.opcode = SGX535_VERTEX_MAD,
             .output = -1,
             .source = {{SGX535_VERTEX_VALUE, 0, 0, 0}, pa1, {SGX535_VERTEX_CONSTANT, 0, 0, 0}}},
            {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {pa1, sa1, sa1}},
            {.opcode = SGX535_VERTEX_SELECT, .output = -1},
            {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {{SGX535_VERTEX_VALUE, 0, 0, 3}}},
            {.opcode = SGX535_VERTEX_MAD,
             .output = 1,
             .source = {{SGX535_VERTEX_VALUE, 0, 0, 1}, sa1, {SGX535_VERTEX_VALUE, 0, 0, 2}}}};
        const struct sgx535_vertex_source x = {SGX535_VERTEX_VALUE, form == 3, form == 3,
                                               form == 1 ? 2 : 1},
                                          y = {SGX535_VERTEX_VALUE, form == 3, 0,
                                               form == 1 ? 1 : 2};
        struct sgx535_vertex_code code;
        uint32_t count = form == 2 ? 6u : 5u;
        in[3].source[0] = pa2, in[3].source[1] = x, in[3].source[2] = y;
        CHECK(sgx535_vertex_encode(in, count, count - 4u, &code) == SGX535_VERTEX_OK);
        for (unsigned c = 0; c < sizeof(condition) / sizeof(condition[0]); c++)
            for (unsigned special = 0; special < 2; special++) {
                struct machine m, model;
                memset(&m, 0, sizeof(m));
                m.pa[0] = special ? 0.0f : 0.5f;
                m.pa[1] = special ? 0.0f : -2.0f;
                m.pa[2] = condition[c];
                m.sa[0] = 0.25f, m.sa[1] = 3.0f;
                model = m;
                same_on_545(in, count, count - 4u, &code, &m);
                evaluate(in, count, &model);
                run(&code, &m);
                for (uint32_t o = 0; o < count - 4u; o++)
                    CHECK(!memcmp(&m.o[o], &model.o[o], 4) ||
                          (m.o[o] != m.o[o] && model.o[o] != model.o[o]));
                /* the chosen finite side (v2, 3.0) comes out exact */
                if (special && (form == 1) == (condition[c] != 0.0f))
                    CHECK(m.o[0] == (form == 3 ? -3.0f : 3.0f));
            }
    }
}

/* Branches and registers: SUM over ROUNDS = 1..N of U * ROUNDS * U (N an SA
 * constant), U = pa0 + 1 live into the loop and last read in it while the
 * body's later values take fresh temporaries; then an if/else on pa0 >= pa1
 * into a register. Each program runs on the model and is evaluated directly. */
static void test_branches(void)
{
    /* Mutable values and SSA share the same physical budget. The last TEMP
     * can carry a branch value, but an extra simultaneously live value cannot. */
    {
        struct sgx535_vertex_instruction edge[3] = {
            {.opcode = SGX535_VERTEX_MOV,
             .output = -1,
             .reg = SGX535_VERTEX_REGISTERS,
             .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 0}}},
            {.opcode = SGX535_VERTEX_MOV,
             .output = 0,
             .source = {{SGX535_VERTEX_REGISTER, 0, 0, SGX535_VERTEX_REGISTERS - 1u}}}};
        struct sgx535_vertex_code code;
        CHECK(sgx535_vertex_encode(edge, 2, 1, &code) == SGX535_VERTEX_OK &&
              code.temps == SGX535_VERTEX_REGISTERS);
        struct machine m = {0};
        m.pa[0] = .75f;
        run(&code, &m);
        CHECK(m.o[0] == .75f);
        const struct sgx535_vertex_code prior = code;
        edge[1] =
            (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                               .output = -1,
                                               .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 0},
                                                          {SGX535_VERTEX_ATTRIBUTE, 0, 0, 0},
                                                          {SGX535_VERTEX_ATTRIBUTE, 0, 0, 0}}};
        edge[2] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = 0, .source = {{SGX535_VERTEX_VALUE, 0, 0, 1}}};
        CHECK(sgx535_vertex_encode(edge, 3, 1, &code) == SGX535_VERTEX_RANGE &&
              !memcmp(&code, &prior, sizeof(code)));
    }
    enum { ZERO = 1, ONE = 2, N = 3, TOP = 4, ELSE = 13, END = 14 };
    const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0, ZERO},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, ONE},
                                      n = {SGX535_VERTEX_CONSTANT, 0, 0, N},
                                      pa0 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 0},
                                      pa1 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 1},
                                      sum = {SGX535_VERTEX_REGISTER, 0, 0, 0},
                                      rounds = {SGX535_VERTEX_REGISTER, 0, 0, 1},
                                      side = {SGX535_VERTEX_REGISTER, 0, 0, 2},
                                      u = {SGX535_VERTEX_VALUE, 0, 0, 0},
                                      v = {SGX535_VERTEX_VALUE, 0, 0, 1};
    const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {pa0, one, one}},  /* u */
        {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {pa0, pa1, zero}}, /* v */
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = 1, .uniform = 1},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = 2, .uniform = 1},
        /* TOP */
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .source = {rounds, one, one},
         .reg = 2,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {u, rounds, zero}}, /* 5: u's last */
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .source = {{SGX535_VERTEX_VALUE, 0, 0, 5}, u, zero}}, /* 6 */
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .source = {{SGX535_VERTEX_VALUE, 0, 0, 6}, one, sum},
         .reg = 1},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {rounds, n},
         .condition = SGX535_VERTEX_GE,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_BR,
         .output = -1,
         .condition = SGX535_VERTEX_UNLESS_P0,
         .target = TOP},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {pa0, pa1},
         .condition = SGX535_VERTEX_GE},
        {.opcode = SGX535_VERTEX_BR,
         .output = -1,
         .condition = SGX535_VERTEX_IF_P0,
         .target = ELSE},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {one}, .reg = 3},
        /* 12, then ELSE */
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = 3},
        /* END */
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {sum}},
        {.opcode = SGX535_VERTEX_MOV, .output = 1, .source = {rounds}},
        {.opcode = SGX535_VERTEX_MOV, .output = 2, .source = {side}},
        {.opcode = SGX535_VERTEX_MOV, .output = 3, .source = {v}}};
    struct sgx535_vertex_instruction program[sizeof(in) / sizeof(in[0]) + 1];
    struct sgx535_vertex_code code;
    struct machine m, model;
    uint32_t count = 0;
    /* the then side ends with a branch past the else side */
    for (uint32_t i = 0; i < sizeof(in) / sizeof(in[0]); i++) {
        program[count++] = in[i];
        if (i == 12)
            program[count++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_BR, .output = -1, .target = END + 1};
    }
    for (uint32_t i = 0; i < count; i++)
        if (program[i].opcode == SGX535_VERTEX_BR && program[i].target > TOP)
            program[i].target = (uint16_t)(program[i].target + 1u); /* past the inserted branch */
    CHECK(sgx535_vertex_encode(program, count, 4, &code) == SGX535_VERTEX_OK);
    /* the uniform instructions run without skipinv, the others with it */
    CHECK(!(code.words[2u * 2u + 1u] & 1u << 23) && (code.words[2u * 0u + 1u] & 1u << 23));
    for (uint32_t rounds_wanted = 1; rounds_wanted <= 5; rounds_wanted++)
        for (uint32_t trial = 0; trial < 20; trial++) {
            memset(&m, 0, sizeof(m));
            for (unsigned r = 0; r < 128; r++) {
                m.pa[r] = (float)((int)rnd(2001) - 1000) / 256.0f;
                m.r[r] = m.o[r] = -12345.0f;
            }
            m.sa[ZERO] = 0.0f;
            m.sa[ONE] = 1.0f;
            m.sa[N] = (float)rounds_wanted;
            model = m;
            same_on_545(program, count, 4, &code, &m);
            evaluate(program, count, &model);
            run(&code, &m);
            CHECK(model.o[1] == (float)rounds_wanted &&
                  model.o[2] == (m.pa[0] >= m.pa[1] ? 0.0f : 1.0f));
            for (uint32_t o = 0; o < 4; o++)
                CHECK(!memcmp(&m.o[o], &model.o[o], 4));
        }
    /* refusals: a branch past the end, a TEST or BR with an output or a
     * register, a value from a TEST, a register out of range */
    {
        struct sgx535_vertex_instruction bad[2] = {
            {.opcode = SGX535_VERTEX_BR, .output = -1, .target = 3},
            {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {one}}};
        CHECK(sgx535_vertex_encode(bad, 2, 1, &code) == SGX535_VERTEX_INVALID);
        for (unsigned k = 0; k < 2; k++) {
            bad[0] = k ? (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_BR,
                                                            .output = 1,
                                                            .target = 1}
                       : (struct sgx535_vertex_instruction){
                             .opcode = SGX535_VERTEX_TEST, .output = 1, .source = {pa0, pa1}};
            CHECK(sgx535_vertex_encode(bad, 2, 2, &code) == SGX535_VERTEX_INVALID);
            bad[0].output = -1;
            CHECK(sgx535_vertex_encode(bad, 2, 1, &code) == SGX535_VERTEX_OK);
            bad[0].reg = 1;
            CHECK(sgx535_vertex_encode(bad, 2, 1, &code) == SGX535_VERTEX_INVALID);
        }
        bad[0] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_TEST, .output = -1, .source = {pa0, pa1}, .reg = 1};
        bad[0].reg = 0;
        bad[1].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 0};
        CHECK(sgx535_vertex_encode(bad, 2, 1, &code) == SGX535_VERTEX_INVALID);
        bad[1].source[0] =
            (struct sgx535_vertex_source){SGX535_VERTEX_REGISTER, 0, 0, SGX535_VERTEX_REGISTERS};
        CHECK(sgx535_vertex_encode(bad, 2, 1, &code) == SGX535_VERTEX_RANGE);
        bad[1].source[0] = one;
        bad[1].reg = SGX535_VERTEX_REGISTERS + 1u;
        bad[1].output = -1;
        CHECK(sgx535_vertex_encode(bad, 2, 1, &code) == SGX535_VERTEX_INVALID);
    }
}

/* A value live into a loop is last read by the loop's backward branch,
 * which frees its temporary: the two values live after the loop take it
 * again (registers 0-1, u 2, then a and b in 2-3: four temporaries). */
static void test_loop_release(void)
{
    enum { ONE = 1, N = 2, TOP = 3 };
    const struct sgx535_vertex_source one = {SGX535_VERTEX_CONSTANT, 0, 0, ONE},
                                      zero = {SGX535_VERTEX_CONSTANT, 0, 0, 0},
                                      n = {SGX535_VERTEX_CONSTANT, 0, 0, N},
                                      pa0 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 0},
                                      pa1 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 1},
                                      rounds = {SGX535_VERTEX_REGISTER, 0, 0, 0},
                                      sum = {SGX535_VERTEX_REGISTER, 0, 0, 1};
    const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {pa0, one, one}}, /* u */
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = 1, .uniform = 1},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = 2, .uniform = 1},
        /* TOP */
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .source = {rounds, one, one},
         .reg = 1,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .source = {{SGX535_VERTEX_VALUE, 0, 0, 0}, one, sum},
         .reg = 2},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {rounds, n},
         .condition = SGX535_VERTEX_GE,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_BR,
         .output = -1,
         .condition = SGX535_VERTEX_UNLESS_P0,
         .target = TOP,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {pa1, one, sum}}, /* a */
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .source = {pa0, {SGX535_VERTEX_VALUE, 0, 0, 7}, one}}, /* b */
        {.opcode = SGX535_VERTEX_MAD,
         .output = 0,
         .source = {{SGX535_VERTEX_VALUE, 0, 0, 7}, {SGX535_VERTEX_VALUE, 0, 0, 8}, zero}}};
    struct sgx535_vertex_code code;
    struct machine m = {.pa = {0.75f, -2.0f}, .sa = {0.0f, 1.0f, 3.0f}}, model;
    CHECK(sgx535_vertex_encode(in, sizeof(in) / sizeof(in[0]), 1, &code) == SGX535_VERTEX_OK);
    CHECK(code.temps == 4u);
    model = m;
    evaluate(in, sizeof(in) / sizeof(in[0]), &model);
    run(&code, &m);
    CHECK(m.o[0] == model.o[0] && model.o[0] == (-2.0f + 5.25f) * (0.75f * 3.25f + 1.0f));
}

/* The loop cap's cost per round is the USE instructions inside loops, a
 * nested loop's once: MAD of two constants moves its first factor into a
 * temporary first, so the loops' seven IR instructions take eight.
 * Two outer rounds of three inner ones: 3 + 2. */
static void test_loop_instructions(void)
{
    enum { ONE = 1, THREE = 2, TWO = 3, OUTER = 2, INNER = 3 };
    const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0, 0},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, ONE},
                                      three = {SGX535_VERTEX_CONSTANT, 0, 0, THREE},
                                      two = {SGX535_VERTEX_CONSTANT, 0, 0, TWO},
                                      inner = {SGX535_VERTEX_REGISTER, 0, 0, 0},
                                      outer = {SGX535_VERTEX_REGISTER, 0, 0, 1};
    const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = 1, .uniform = 1},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = 2, .uniform = 1},
        /* OUTER */
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = 1, .uniform = 1},
        /* INNER: two USE instructions */
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .source = {one, one, inner},
         .reg = 1,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {inner, three},
         .condition = SGX535_VERTEX_GE,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_BR,
         .output = -1,
         .condition = SGX535_VERTEX_UNLESS_P0,
         .target = INNER,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .source = {outer, one, one},
         .reg = 2,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {outer, two},
         .condition = SGX535_VERTEX_GE,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_BR,
         .output = -1,
         .condition = SGX535_VERTEX_UNLESS_P0,
         .target = OUTER,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_MAD, .output = 0, .source = {inner, one, outer}}};
    struct sgx535_vertex_code code;
    struct machine m = {.sa = {0.0f, 1.0f, 3.0f, 2.0f}};
    CHECK(sgx535_vertex_encode(in, sizeof(in) / sizeof(in[0]), 1, &code) == SGX535_VERTEX_OK);
    CHECK(code.loop_instructions == 8u && code.instruction_count == 12u);
    CHECK(code.loop_weight == 8u && code.weight == 12u); /* nothing waits */
    run(&code, &m);
    CHECK(m.o[0] == 5.0f);
}

static void test_task_modes(void)
{
    uint32_t parallel[3], instance[3];
    for (uint32_t temps = 0; temps <= SGX535_VERTEX_TEMPS; ++temps) {
        sgx535_vertex_task(0x11a, temps, false, parallel);
        sgx535_vertex_task(0x11a, temps, true, instance);
        CHECK(parallel[0] == 0x0020011au && parallel[1] == (temps << 27) &&
              parallel[2] == (temps >> 5));
        CHECK(instance[0] == parallel[0] && instance[2] == parallel[2]);
        CHECK(instance[1] == (parallel[1] | 0x04000000u));
    }
    /* DOUTU1 holds a count's low five bits and DOUTU2 the others: 64 is in the second word alone */
    sgx535_vertex_task(0, SGX535_VERTEX_TEMPS, false, parallel);
    CHECK(parallel[1] == 0 && parallel[2] == 2u);
    sgx535_vertex_task(0, 9, true, instance);
    CHECK(instance[0] == 0x00200000u && instance[1] == 0x4c000000u && !instance[2]);
    struct sgx535_vertex_pds_layout layout = {.element_count = 2,
                                              .element = {{0, 4, 32}, {4, 4, 32}}};
    struct sgx535_vertex_pds ordinary_pds, instance_pds;
    sgx535_vertex_task(0, 14, false, layout.task);
    CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &layout, &ordinary_pds) == SGX535_VERTEX_OK);
    sgx535_vertex_task(0, 14, true, layout.task);
    CHECK(sgx535_vertex_pds_build(SGX_USE_SGX535, &layout, &instance_pds) == SGX535_VERTEX_OK);
    CHECK(ordinary_pds.word_count == instance_pds.word_count &&
          ordinary_pds.data_words == instance_pds.data_words);
    for (uint32_t i = 0; i < ordinary_pds.word_count; ++i)
        CHECK(instance_pds.words[i] == (ordinary_pds.words[i] | (i == 5u ? 0x04000000u : 0u)));
    const struct sgx535_vertex_source pa0 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 0},
                                      pa1 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 1},
                                      pa2 = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 2},
                                      zero = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, 2},
                                      reg = {SGX535_VERTEX_REGISTER, 0, 0, 0};
    struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {pa1}, .reg = 1},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {pa0, zero},
         .condition = SGX535_VERTEX_GT},
        {.opcode = SGX535_VERTEX_BR, .output = -1, .condition = SGX535_VERTEX_IF_P0, .target = 4},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {pa2}, .reg = 1},
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {reg}}};
    struct sgx535_vertex_code code, conservative;
    CHECK(sgx535_vertex_encode(in, 5, 1, &code) == SGX535_VERTEX_OK && code.per_instance);
    for (int x = -1; x <= 1; ++x) {
        struct machine m = {0};
        m.pa[0] = (float)x;
        m.pa[1] = 3;
        m.pa[2] = 7;
        same_on_545(in, 5, 1, &code, &m);
        run(&code, &m);
        CHECK(m.o[0] == (x > 0 ? 3 : 7));
    }
    /* A conditional's two machine successors coincide: no retained choice. */
    in[2].target = 3;
    CHECK(sgx535_vertex_encode(in, 5, 1, &code) == SGX535_VERTEX_OK && !code.per_instance);
    in[2].target = 4;
    in[2].condition = SGX535_VERTEX_ALWAYS;
    CHECK(sgx535_vertex_encode(in, 5, 1, &code) == SGX535_VERTEX_OK && !code.per_instance);
    in[1].source[0] = one;
    in[1].uniform = in[2].uniform = 1;
    in[2].condition = SGX535_VERTEX_IF_P0;
    CHECK(sgx535_vertex_encode(in, 5, 1, &code) == SGX535_VERTEX_OK && !code.per_instance);
    in[2].uniform = 0;
    CHECK(sgx535_vertex_encode(in, 5, 1, &conservative) == SGX535_VERTEX_OK &&
          conservative.per_instance);
    CHECK(code.instruction_count == conservative.instruction_count &&
          code.temps == conservative.temps &&
          !memcmp(code.words, conservative.words, code.instruction_count * 8u));
}

static void test_words(void)
{
    struct sgx535_vertex_code c;
    /* o0 = pa0 * sa1 + sa2: a direct fmad, then the emit (emitvtx.end.freep). */
    struct sgx535_vertex_instruction mad = {.opcode = SGX535_VERTEX_MAD,
                                            .output = 0,
                                            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 0},
                                                       {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                                       {SGX535_VERTEX_CONSTANT, 0, 0, 2}}};
    struct sgx535_vertex_instruction swap = mad, move[2] = {{0}};
    uint32_t task[3];
    CHECK(sgx535_vertex_encode(&mad, 1, 1, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 2 && c.temps == 0);
    CHECK(c.words[0] == (0u << 21 | 0u << 14 | 1u << 7 | 3u << 30 | 2u | 3u << 28));
    CHECK(c.words[1] == 0x00a00005u && c.words[2] == 0xa0200000u && c.words[3] == 0xfb275000u);
    /* An SA first factor swaps with a PA second one. */
    swap.source[0] = mad.source[1];
    swap.source[1] = mad.source[0];
    CHECK(sgx535_vertex_encode(&swap, 1, 1, &c) == SGX535_VERTEX_OK && c.words[1] == 0x00a00005u);
    /* Two SA factors: a mov into a temporary first. */
    swap.source[1] = mad.source[1];
    CHECK(sgx535_vertex_encode(&swap, 1, 1, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 3 && c.temps == 1 && c.words[1] == 0x28a10000u);
    CHECK(c.words[0] == (0x20000000u | 1u << 7 | 3u << 30));
    /* o0 = sa1 - floor(-|pa2|): ffrc, FARITH's op2 3 (as the fragment backend's). */
    move[0] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_FRC,
        .output = 0,
        .source = {{SGX535_VERTEX_CONSTANT, 0, 0, 1}, {SGX535_VERTEX_ATTRIBUTE, 1, 1, 2}}};
    CHECK(sgx535_vertex_encode(move, 1, 1, &c) == SGX535_VERTEX_OK && c.instruction_count == 2);
    CHECK(c.words[0] == (1u << 7 | 3u << 30 | 2u | 2u << 28) && c.words[1] == 0x00a00619u);
    /* o0 = the S16 in pa5's upper half: unpckf32s16 without SCALE, PCK format 4. */
    move[0] =
        (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S16, 2u),
                                           .output = 0,
                                           .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 5}}};
    CHECK(sgx535_vertex_encode(move, 1, 1, &c) == SGX535_VERTEX_OK);
    CHECK(c.words[0] == (2u << 16 | 5u << 7 | 2u << 30 | 2u << 28) && c.words[1] == 0x40a109bdu);
    move[0].opcode = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_U16_UNORM, 1u); /* an odd 16-bit lane */
    CHECK(sgx535_vertex_encode(move, 1, 1, &c) == SGX535_VERTEX_INVALID);
    move[0].opcode = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_U16, 3u);
    CHECK(sgx535_vertex_encode(move, 1, 1, &c) == SGX535_VERTEX_INVALID);
    /* mov o0, sa5: EMGD's mov o8, sa23 is the same instruction (decoded alike). */
    move[0] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MOV, .output = 0, .source = {{SGX535_VERTEX_CONSTANT, 0, 0, 5}}};
    CHECK(sgx535_vertex_encode(move, 1, 1, &c) == SGX535_VERTEX_OK);
    CHECK(c.words[0] == (0x20000000u | 5u << 7 | 3u << 30) && c.words[1] == 0x28a10001u);
    /* Refusals: an output twice, a missing output, a forward value, a value
     * read from an output instruction, MOV modifiers; OUT unchanged. */
    {
        struct sgx535_vertex_code before;
        memset(&c, 0x5a, sizeof(c));
        before = c;
        move[1] = move[0];
        CHECK(sgx535_vertex_encode(move, 2, 1, &c) == SGX535_VERTEX_INVALID);
        CHECK(sgx535_vertex_encode(move, 1, 2, &c) == SGX535_VERTEX_INVALID);
        move[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 1};
        move[0].output = -1;
        CHECK(sgx535_vertex_encode(move, 2, 1, &c) == SGX535_VERTEX_INVALID);
        move[0] = (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MOV,
                                                     .output = 0,
                                                     .source = {{SGX535_VERTEX_CONSTANT, 0, 0, 5}}};
        move[1].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 0};
        CHECK(sgx535_vertex_encode(move, 2, 2, &c) == SGX535_VERTEX_INVALID);
        move[0].source[0].negate = 1;
        CHECK(sgx535_vertex_encode(move, 1, 1, &c) == SGX535_VERTEX_INVALID);
        move[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 128};
        CHECK(sgx535_vertex_encode(move, 1, 1, &c) == SGX535_VERTEX_RANGE);
        CHECK(!memcmp(&c, &before, sizeof(c)));
    }
    /* As many live values as a limit's temporaries, the last of them read and written, then one
     * more, of which PRESSURE tells. */
    for (unsigned form = 0; form < 4u; form++) {
        static struct sgx535_vertex_instruction in[2u * SGX535_VERTEX_TEMPS + 4u];
        const uint32_t limit = form & 2u ? SGX535_VERTEX_TEMPS : SGX535_VERTEX_USUAL_TEMPS,
                       live = limit + (form & 1u);
        uint32_t n = 0, previous = 0;
        bool pressure = !(form & 1u);
        for (uint32_t i = 0; i < live; i++)
            in[n++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAX,
                .output = -1,
                .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)i},
                           {SGX535_VERTEX_CONSTANT, 0, 0, 1}}};
        for (uint32_t i = 1; i < live; i++, n++) {
            in[n] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAD,
                .output = -1,
                .source = {{SGX535_VERTEX_VALUE, 0, 0, (uint16_t)i},
                           {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                           {SGX535_VERTEX_VALUE, 0, 0, (uint16_t)previous}}};
            previous = n;
        }
        in[n++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV,
            .output = 0,
            .source = {{SGX535_VERTEX_VALUE, 0, 0, (uint16_t)previous}}};
        CHECK(sgx535_vertex_encode_within(SGX_USE_SGX535, in, n, 1, limit, SGX535_VERTEX_USUAL_CODE,
                                          &pressure, &c) ==
                  (live > limit ? SGX535_VERTEX_RANGE : SGX535_VERTEX_OK) &&
              pressure == (live > limit));
        CHECK(sgx535_vertex_encode(in, n, 1, &c) ==
              (live > SGX535_VERTEX_USUAL_TEMPS ? SGX535_VERTEX_RANGE : SGX535_VERTEX_OK));
        if (live == limit) {
            struct machine m = {.sa = {0.0f, 1.0f}}, model;
            CHECK(sgx535_vertex_encode_within(SGX_USE_SGX535, in, n, 1, limit,
                                              SGX535_VERTEX_USUAL_CODE, NULL,
                                              &c) == SGX535_VERTEX_OK &&
                  c.temps == limit);
            for (uint32_t i = 0; i < live; i++)
                m.pa[i] = (float)(i * i + 2u);
            model = m;
            evaluate(in, n, &model);
            run(&c, &m);
            CHECK(m.o[0] == model.o[0]);
        }
        /* An empty program. */
        CHECK(sgx535_vertex_encode(in + 1, 0, 1, &c) == SGX535_VERTEX_INVALID);
    }
    sgx535_vertex_task(0x11a, 37, false, task);
    CHECK(task[0] == 0x0020011a && task[1] == (37u << 27) && task[2] == 1);
}

/* The link step: element defaults, output placement, the colour clamp, dead
 * code. gl_Position = m * p (m in sa3..sa18); colour = c * k (sa19..22). */
/* COLOR0 (gl_varying_slot 1) as the backend's TC0, all four components. */
static const struct sgx535_vertex_tc color_tc = {1, 4, 0, 0, 0};
static enum sgx535_vertex_status link(const struct sgx535_vertex_nir_program *p,
                                      const uint8_t *layout, bool color,
                                      struct sgx535_vertex_code *c)
{
    return sgx535_vertex_nir_link(p, layout, &color_tc, color ? 1u : 0u, c);
}

/* A linked select, either side first: its sources die there, and its value
 * still never takes their register; an unselected 1/0 leaves the chosen side
 * exact. */
static void test_link_select(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code code;
    uint8_t layout[SGX535_VERTEX_INPUTS];
    memset(layout, 4, sizeof(layout));
    for (unsigned form = 0; form < 2; form++) {
        const bool swap = form & 1u;
        const struct sgx535_vertex_source infinite = {SGX535_VERTEX_VALUE, 0, 0, 0},
                                          finite = {SGX535_VERTEX_VALUE, 1, 0, 1};
        memset(&p, 0, sizeof(p));
        p.has_position = true;
        p.zero = 1;
        p.one = 2;
        p.constant_count = 4;
        p.instruction[p.count++] =
            (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_RCP,
                                               .output = -1,
                                               .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 0}}};
        p.instruction[p.count++] =
            (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                               .output = -1,
                                               .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 1},
                                                          {SGX535_VERTEX_CONSTANT, 0, 0, 3},
                                                          {SGX535_VERTEX_CONSTANT, 0, 0, 3}}};
        p.instruction[p.count++] =
            (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_SELECT,
                                               .output = -1,
                                               .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 2},
                                                          swap ? finite : infinite,
                                                          swap ? infinite : finite}};
        for (unsigned o = 0; o < 4; o++)
            p.position[o] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 2};
        CHECK(link(&p, layout, false, &code) == SGX535_VERTEX_OK);
        for (unsigned chosen = 0; chosen < 2; chosen++) {
            struct machine m = {.sa = {0.0f, 0.0f, 1.0f, 2.0f}};
            m.pa[1] = 0.5f;
            m.pa[2] = (float)chosen;
            run(&code, &m);
            for (unsigned o = 0; o < 4; o++)
                CHECK(chosen != swap ? m.o[o] > 3.0e38f : m.o[o] == -3.0f);
        }
    }
}

/* A program at the usual code cap: a BR to the end over IR that fills SGX535_VERTEX_USUAL_CODE
 * (MADs of two USE instructions, S16_16 unpacks of three) encodes, its forward displacement inside
 * the BR's signed 12 bits; one USE instruction more is refused. */
static void test_code_cap_branch(void)
{
    static struct sgx535_vertex_instruction in[SGX535_VERTEX_MAX_INSTRUCTIONS];
    static struct sgx535_vertex_code code, before;
    const struct sgx535_vertex_source c1 = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      c2 = {SGX535_VERTEX_CONSTANT, 0, 0, 2},
                                      pa = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 0};
    bool fitted = false, refused = false;
    for (unsigned unpacks = 0; unpacks < 8u && !refused; unpacks++) {
        uint32_t n = 0;
        in[n++] = (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_BR,
                                                     .output = -1,
                                                     .condition = SGX535_VERTEX_ALWAYS,
                                                     .target = SGX535_VERTEX_USUAL_INSTRUCTIONS};
        for (unsigned u = 0; u < unpacks; u++)
            in[n++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S16_16, 0u),
                .output = -1,
                .source = {pa},
                .reg = 2};
        while (n < SGX535_VERTEX_USUAL_INSTRUCTIONS - 1u)
            in[n++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAD, .output = -1, .source = {c1, c2, c1}, .reg = 1};
        in[n++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = 0, .source = {c1}};
        memset(&code, 0, sizeof(code));
        before = code;
        enum sgx535_vertex_status status = sgx535_vertex_encode(in, n, 1, &code);
        if (status == SGX535_VERTEX_OK) {
            const uint32_t displacement = code.words[0] & 0xfffu;
            CHECK(code.instruction_count <= SGX535_VERTEX_USUAL_CODE);
            CHECK(displacement && displacement < 0x800u); /* forward, at most 2047 */
            fitted |= code.instruction_count == SGX535_VERTEX_USUAL_CODE;
        } else {
            CHECK(status == SGX535_VERTEX_RANGE && fitted);
            CHECK(!memcmp(&code, &before, sizeof(code)));
            refused = true;
        }
    }
    CHECK(fitted && refused);
}

/* A program to the end of its page: single-word IR with one branch of DISTANCE instructions either
 * way. It encodes with SGX535_VERTEX_MAX_CODE, not a word past it nor with the usual cap, and only
 * while the branch reaches; what it computes is the last MOV's. */
static void test_page_of_code(void)
{
    static struct sgx535_vertex_instruction in[SGX535_VERTEX_MAX_INSTRUCTIONS];
    static struct sgx535_vertex_code code, before;
    const struct sgx535_vertex_source pa = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 0};
    const uint32_t full = SGX535_VERTEX_MAX_INSTRUCTIONS;
    static const struct {
        uint32_t at, to;
        bool reaches;
    } branch[] = {{0, 2047, true}, {0, 2048, false}, {3000, 952, true}, {3000, 951, false}};
    for (uint32_t i = 0; i < full; i++)
        in[i] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {pa}, .reg = 1};
    in[full - 1u].reg = 0;
    in[full - 1u].output = 0;
    CHECK(sgx535_vertex_encode_within(SGX_USE_SGX535, in, full, 1, SGX535_VERTEX_TEMPS,
                                      SGX535_VERTEX_MAX_CODE, NULL, &code) == SGX535_VERTEX_OK &&
          code.instruction_count == SGX535_VERTEX_MAX_CODE);
    struct machine m = {.pa = {2.5f}};
    run(&code, &m);
    CHECK(m.o[0] == 2.5f);
    before = code;
    CHECK(sgx535_vertex_encode(in, full, 1, &code) == SGX535_VERTEX_RANGE);
    in[1].opcode = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S16_16, 0u);
    CHECK(sgx535_vertex_encode_within(SGX_USE_SGX535, in, full, 1, SGX535_VERTEX_TEMPS,
                                      SGX535_VERTEX_MAX_CODE, NULL, &code) == SGX535_VERTEX_RANGE);
    CHECK(!memcmp(&code, &before, sizeof(code)));
    in[1].opcode = SGX535_VERTEX_MOV;
    for (unsigned b = 0; b < 4u; b++) {
        const struct sgx535_vertex_instruction kept = in[branch[b].at];
        in[branch[b].at] = (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_BR,
                                                              .output = -1,
                                                              .condition = SGX535_VERTEX_ALWAYS,
                                                              .target = (uint16_t)branch[b].to};
        CHECK(sgx535_vertex_encode_within(SGX_USE_SGX535, in, full, 1, SGX535_VERTEX_TEMPS,
                                          SGX535_VERTEX_MAX_CODE, NULL, &code) ==
              (branch[b].reaches ? SGX535_VERTEX_OK : SGX535_VERTEX_RANGE));
        in[branch[b].at] = kept;
    }
}

/* Output expansion can exceed the IR cap while same-block register reads
 * are redundant. Their retry must retain snapshots across writes and flow. */
static void test_link_register_copies(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code code, saved;
    const uint8_t layout[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                  4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, 2},
                                      step = {SGX535_VERTEX_CONSTANT, 0, 0, 3},
                                      reg = {SGX535_VERTEX_REGISTER, 0, 0, 0};
    for (unsigned mode = 0; mode < 5; mode++) {
        memset(&p, 0, sizeof(p));
        p.has_position = true;
        p.zero = 1;
        p.one = 2;
        p.constant_count = 4;
        if (mode == 2) {
            p.instruction[p.count++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_BR, .output = -1, .target = 2};
            p.instruction[p.count++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {one}, .reg = 1};
        }
        p.instruction[p.count++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {step}, .reg = 1};
        uint32_t first = p.count;
        /* as many reads as fit just under the usual IR cap: the outputs' expansion crosses it */
        unsigned pairs = (SGX535_VERTEX_USUAL_INSTRUCTIONS - 4u) / (mode == 3 ? 3u : 2u);
        for (unsigned i = 0; i < pairs; i++) {
            uint32_t read = p.count;
            p.instruction[p.count++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {reg}, .uniform = mode == 4};
            if (mode == 3)
                p.instruction[p.count++] = (struct sgx535_vertex_instruction){
                    .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {one}, .reg = 1};
            struct sgx535_vertex_source value = {SGX535_VERTEX_VALUE, 0, 0, (uint16_t)read};
            if (mode == 2)
                value.negate = 1;
            p.instruction[p.count++] =
                (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                                   .output = -1,
                                                   .source = {value, one, mode == 3 ? zero : step},
                                                   .reg = mode == 3 ? 2u : 1u};
        }
        for (unsigned o = 0; o < 4; o++)
            p.position[o] = reg;
        if (mode == 1)
            p.position[0] =
                (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)first};
        if (mode == 3) {
            p.instruction[p.count++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {reg}, .reg = 2};
            p.position[3].index = 1;
        }
        saved = code;
        /* modes 3 and 4 keep their snapshots, so only the step past the usual cap links them */
        for (unsigned s = 0; mode >= 3 && s < SGX535_VERTEX_STEP_LONG; s++) {
            CHECK(sgx535_vertex_nir_link_step(&p, layout, NULL, 0, 0, NULL,
                                              (enum sgx535_vertex_step)s,
                                              &code) == SGX535_VERTEX_RANGE);
            CHECK(!memcmp(&code, &saved, sizeof(code)));
        }
        CHECK(link(&p, layout, false, &code) == SGX535_VERTEX_OK && code.temps <= 11u);
        struct machine m = {.sa = {0.0f, 0.0f, 1.0f, 0.125f}};
        run(&code, &m);
        /* mode 2 negates the read: step - value alternates 0.125, 0; mode 3 writes 1.0 last */
        float wanted = mode == 2   ? (pairs % 2u ? 0.0f : 0.125f)
                       : mode == 3 ? 1.0f
                                   : (float)(pairs + 1u) * 0.125f;
        for (unsigned o = 0; o < 4; o++)
            CHECK(m.o[o] == (mode == 1 && !o ? 0.125f : wanted));
    }
}

/* A register that only an output outside the link reads: its writes go, with what they need, also
 * where a round reads what the round before wrote. A register a kept value comes from stays. */
static void test_link_unread_registers(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code whole, part;
    uint8_t layout[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, 2},
                                      rounds = {SGX535_VERTEX_CONSTANT, 0, 0, 3};
    const struct sgx535_vertex_tc tc[2] = {{32, 1, 0, 0, 0}, {33, 1, 0, 0, 0}};
    /* registers: SUM and KEPT add COUNT up, DOUBLED has the SUM of the round before */
    enum { COUNT, SUM, DOUBLED, KEPT };
#define REG(r) {SGX535_VERTEX_REGISTER, 0, 0, (r)}
#define VAL(v) {SGX535_VERTEX_VALUE, 0, 0, (v)}
#define ADD_TO(a, b, r)                                                                            \
    {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {a, one, b}, .reg = (r) + 1u}
#define READ(r)                                                                                    \
    {                                                                                              \
        .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {REG(r)}                              \
    }
    const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = COUNT + 1},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = SUM + 1},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {zero}, .reg = KEPT + 1},
        READ(COUNT), /* 3: the loop's top */
        READ(SUM),
        READ(KEPT),
        ADD_TO(VAL(3), one, COUNT),
        ADD_TO(VAL(4), VAL(3), SUM),
        ADD_TO(VAL(5), VAL(3), KEPT),
        ADD_TO(VAL(4), VAL(4), DOUBLED),
        READ(COUNT),
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {VAL(10), rounds},
         .condition = SGX535_VERTEX_LT},
        {.opcode = SGX535_VERTEX_BR, .output = -1, .condition = SGX535_VERTEX_IF_P0, .target = 3},
    };
#undef READ
#undef ADD_TO
#undef VAL
    memset(layout, 4, sizeof(layout));
    memset(&p, 0, sizeof(p));
    p.has_position = true;
    p.zero = 1, p.one = 2, p.constant_count = 4;
    p.count = sizeof(in) / sizeof(in[0]);
    memcpy(p.instruction, in, sizeof(in));
    for (unsigned c = 0; c < 4; c++)
        p.position[c] = c ? one : (struct sgx535_vertex_source)REG(COUNT);
    p.output_count = 2;
    p.output[0] =
        (struct sgx535_vertex_nir_output){.location = 32, .written = 1, .source = {REG(DOUBLED)}};
    p.output[1] =
        (struct sgx535_vertex_nir_output){.location = 33, .written = 1, .source = {REG(KEPT)}};
#undef REG
    CHECK(sgx535_vertex_nir_link_forms(&p, layout, tc, 2, 0, NULL, &whole) == SGX535_VERTEX_OK);
    CHECK(sgx535_vertex_nir_link_forms(&p, layout, tc + 1, 1, 0, NULL, &part) == SGX535_VERTEX_OK);
    struct machine m = {.sa = {0.0f, 0.0f, 1.0f, 5.0f}};
    run(&whole, &m);
    CHECK(m.o[0] == 5.0f && m.o[4] == 12.0f && m.o[5] == 10.0f);
    memset(m.o, 0, sizeof(m.o));
    run(&part, &m);
    CHECK(m.o[0] == 5.0f && m.o[4] == 10.0f);
    /* SUM's start, its read and its write, DOUBLED's write, and the output */
    CHECK(whole.instruction_count == part.instruction_count + 5u);
    /* two starts, two sums, the test, a branch, five outputs, the emit and one read of COUNT, whose
     * old value KEPT takes after the write; the other reads are in place */
    CHECK(part.instruction_count == 13u);
}

static void test_link_pressure(void)
{
    enum { TERMS = SGX535_VERTEX_TEMPS + 8u };
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_instruction reference[SGX535_VERTEX_MAX_INSTRUCTIONS];
    static struct sgx535_vertex_code c, saved;
    const uint8_t layout[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                  4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, 2},
                                      offset = {SGX535_VERTEX_CONSTANT, 0, 0, 3},
                                      first = {SGX535_VERTEX_VALUE, 0, 0, 0};
    struct sgx535_vertex_source sum = first;

    p.zero = zero.index;
    p.one = one.index;
    p.constant_count = 4;
    p.has_position = true;
    /* The original order materializes every term before any of the sum. */
    for (unsigned i = 0; i < TERMS; i++)
        p.instruction[p.count++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(i % 4u)}, offset, offset}};
    /* The original order already fits when two outputs share a single term. */
    p.count = 1;
    p.position[0] = p.position[1] = first;
    p.position[2] = zero;
    p.position[3] = one;
    reference[0] = p.instruction[0];
    for (unsigned i = 0; i < 4u; i++)
        reference[1u + i] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = (int8_t)i, .source = {p.position[i]}};
    CHECK(sgx535_vertex_encode(reference, 5, 4, &saved) == SGX535_VERTEX_OK);
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
    CHECK(!memcmp(&c, &saved, sizeof(c)));

    p.count = TERMS;
    for (unsigned i = 1; i < TERMS; i++) {
        p.instruction[p.count] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {{SGX535_VERTEX_VALUE, (uint8_t)(i & 1u), 0, (uint16_t)i}, one, sum}};
        sum.index = (uint16_t)p.count++;
    }
    p.position[0] = sum;
    memcpy(reference, p.instruction, p.count * sizeof(*reference));
    for (unsigned i = 0; i < 4u; i++)
        reference[p.count + i] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = (int8_t)i, .source = {p.position[i]}};
    CHECK(sgx535_vertex_encode(reference, p.count + 4u, 4, &c) == SGX535_VERTEX_RANGE);
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
    CHECK(c.temps <= 3u);
    for (unsigned i = 0; i < 8u; i++) {
        struct machine m = {.pa = {(float)i, 4.0f, -1.5f, 2.0f}, .sa = {0.0f, 0.0f, 1.0f, -0.5f}};
        struct machine model = m;
        evaluate(reference, p.count + 4u, &model);
        run(&c, &m);
        CHECK(!memcmp(m.o, model.o, sizeof(m.o)));
    }
    /* A later output keeps the first 12 terms live across the sum. */
    const uint32_t primary_count = p.count;
    sum = first;
    for (unsigned i = 1; i < 12u; i++) {
        p.instruction[p.count] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {{SGX535_VERTEX_VALUE, 0, 0, (uint16_t)i}, one, sum}};
        sum.index = (uint16_t)p.count++;
    }
    p.position[1] = sum;
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
    CHECK(c.temps > 11u && c.temps <= SGX535_VERTEX_USUAL_TEMPS);
    memcpy(reference, p.instruction, p.count * sizeof(*reference));
    for (unsigned i = 0; i < 4u; i++)
        reference[p.count + i] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = (int8_t)i, .source = {p.position[i]}};
    for (unsigned i = 0; i < 8u; i++) {
        struct machine m = {.pa = {(float)i, 4.0f, -1.5f, 2.0f}, .sa = {0.0f, 0.0f, 1.0f, -0.5f}};
        struct machine model = m;
        evaluate(reference, p.count + 4u, &model);
        run(&c, &m);
        CHECK(!memcmp(m.o, model.o, sizeof(m.o)));
    }

    /* More live terms than the usual temporaries: the last three steps alone have room, only
     * reordered. */
    p.count = primary_count;
    sum = first;
    for (unsigned i = 1; i < SGX535_VERTEX_USUAL_TEMPS + 4u; i++) {
        p.instruction[p.count] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {{SGX535_VERTEX_VALUE, 0, 0, (uint16_t)i}, one, sum}};
        sum.index = (uint16_t)p.count++;
    }
    p.position[1] = sum;
    for (unsigned s = 0; s < SGX535_VERTEX_STEPS; s++)
        CHECK(sgx535_vertex_nir_link_step(&p, layout, NULL, 0, 0, NULL, (enum sgx535_vertex_step)s,
                                          &c) ==
              (s >= SGX535_VERTEX_STEP_ALL_TEMPS ? SGX535_VERTEX_OK : SGX535_VERTEX_RANGE));
    CHECK(c.temps > SGX535_VERTEX_USUAL_TEMPS && c.temps <= SGX535_VERTEX_TEMPS);
    memcpy(reference, p.instruction, p.count * sizeof(*reference));
    for (unsigned i = 0; i < 4u; i++)
        reference[p.count + i] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = (int8_t)i, .source = {p.position[i]}};
    for (unsigned i = 0; i < 8u; i++) {
        struct machine m = {.pa = {(float)i, 4.0f, -1.5f, 2.0f}, .sa = {0.0f, 0.0f, 1.0f, -0.5f}};
        struct machine model = m;
        evaluate(reference, p.count + 4u, &model);
        run(&c, &m);
        CHECK(!memcmp(m.o, model.o, sizeof(m.o)));
    }

    saved = c;

    /* More than all of them stays a transactional refusal. */
    p.count = primary_count;
    sum = first;
    for (unsigned i = 1; i < TERMS - 1u; i++) {
        p.instruction[p.count] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {{SGX535_VERTEX_VALUE, 0, 0, (uint16_t)i}, one, sum}};
        sum.index = (uint16_t)p.count++;
    }
    p.position[0] =
        (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)(primary_count - 1u)};
    p.position[1] = sum;
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_RANGE);
    CHECK(!memcmp(&c, &saved, sizeof(c)));
}

/* A register's snapshot is a temporary of its own in the first order. The second reads the register
 * instead, as no output's order can be computed with registers: LIVE registers and few values more,
 * so that STEP is the first of the link's steps to have the temporaries. */
static void register_pressure(unsigned live, enum sgx535_vertex_step step)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_instruction reference[SGX535_VERTEX_MAX_INSTRUCTIONS];
    static struct sgx535_vertex_code c;
    const uint8_t layout[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                  4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, 2},
                                      offset = {SGX535_VERTEX_CONSTANT, 0, 0, 3};
    struct sgx535_vertex_source sum = {SGX535_VERTEX_VALUE, 0, 0, (uint16_t)live};
    p.zero = zero.index;
    p.one = one.index;
    p.constant_count = 4;
    p.has_position = true;
    p.count = 0;
    for (unsigned i = 0; i < live; i++)
        p.instruction[p.count++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .reg = (uint8_t)(i + 1u),
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(i % 4u)}, offset, offset}};
    for (unsigned i = 0; i < live; i++)
        p.instruction[p.count++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV,
            .output = -1,
            .source = {{SGX535_VERTEX_REGISTER, 0, 0, (uint16_t)i}}};
    for (unsigned i = 1; i < live; i++) {
        p.instruction[p.count] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {
                {SGX535_VERTEX_VALUE, (uint8_t)(i & 1u), 0, (uint16_t)(live + i)}, one, sum}};
        sum.index = (uint16_t)p.count++;
    }
    p.position[0] = sum;
    p.position[1] = p.position[2] = zero;
    p.position[3] = one;
    memcpy(reference, p.instruction, p.count * sizeof(*reference));
    for (unsigned i = 0; i < 4u; i++)
        reference[p.count + i] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = (int8_t)i, .source = {p.position[i]}};
    CHECK(sgx535_vertex_encode(reference, p.count + 4u, 4, &c) == SGX535_VERTEX_RANGE);
    /* no earlier step links it, so that a driver can try another program first */
    for (unsigned s = 0; s <= step; s++)
        CHECK(sgx535_vertex_nir_link_step(&p, layout, NULL, 0, 0, NULL, (enum sgx535_vertex_step)s,
                                          &c) ==
              (s == step ? SGX535_VERTEX_OK : SGX535_VERTEX_RANGE));
    memset(&c, 0, sizeof(c));
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
    CHECK(c.temps > live &&
          (step == SGX535_VERTEX_STEP_ALL_TEMPS
               ? c.temps > SGX535_VERTEX_USUAL_TEMPS && c.temps <= SGX535_VERTEX_TEMPS
               : c.temps <= SGX535_VERTEX_USUAL_TEMPS));
    for (unsigned i = 0; i < 8u; i++) {
        struct machine m = {.pa = {(float)i, 4.0f, -1.5f, 2.0f}, .sa = {0.0f, 0.0f, 1.0f, -0.5f}};
        struct machine model = m;
        evaluate(reference, p.count + 4u, &model);
        run(&c, &m);
        CHECK(!memcmp(m.o, model.o, sizeof(m.o)));
    }
}

static void test_link_register_pressure(void)
{
    register_pressure(40, SGX535_VERTEX_STEP_OWN_ORDER);
    register_pressure(SGX535_VERTEX_REGISTERS, SGX535_VERTEX_STEP_ALL_TEMPS);
}

/* P's output K at LOCATION, written and clamped as given; its sources kept. */
static struct sgx535_vertex_nir_output *output(struct sgx535_vertex_nir_program *p, uint32_t k,
                                               uint16_t location, uint8_t written, bool clamp)
{
    p->output[k].location = location;
    p->output[k].written = written;
    p->output[k].clamp = clamp;
    if (p->output_count <= k)
        p->output_count = k + 1u;
    return &p->output[k];
}

/* One of two threads linking at once: every result as a link alone gives it. */
struct linker {
    const struct sgx535_vertex_nir_program *p;
    const uint8_t *layout;
    bool color;
    struct sgx535_vertex_code want, got;
    unsigned wrong;
};
static void *linker_run(void *data)
{
    struct linker *l = data;
    for (unsigned i = 0; i < 400; i++)
        if (link(l->p, l->layout, l->color, &l->got) != SGX535_VERTEX_OK ||
            memcmp(&l->got, &l->want, sizeof(l->got)))
            l->wrong++;
    return NULL;
}
/* Gallium contexts draw on threads of their own: each link and encode works
 * in a workspace of its own, so two at once give their own words. */
static void threads(const struct sgx535_vertex_nir_program *p, const uint8_t *layout)
{
    static struct linker l[2];
    pthread_t t[2];
    for (unsigned k = 0; k < 2; k++) {
        l[k] = (struct linker){.p = p, .layout = layout, .color = k == 1};
        CHECK(link(p, layout, l[k].color, &l[k].want) == SGX535_VERTEX_OK);
    }
    CHECK(l[0].want.instruction_count != l[1].want.instruction_count);
    for (unsigned k = 0; k < 2; k++)
        CHECK(!pthread_create(&t[k], NULL, linker_run, &l[k]));
    for (unsigned k = 0; k < 2; k++)
        CHECK(!pthread_join(t[k], NULL));
    CHECK(!l[0].wrong && !l[1].wrong);
}

/* +1 times an SA factor plus a temporary or PA, either factor first and the factor negated or
 * not: no move into a temporary, and the bits of 1 x factor + addend for signed zeros,
 * infinities and normal values. */
static void test_link_one_factor(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    static const float values[] = {
        0.0f,     -0.0f,     1.0f,     -3.25f, 0x1p-126f, -0x1.fffffep127f,
        INFINITY, -INFINITY, 0x1p-20f, 7.5e5f};
    const struct sgx535_vertex_source one = {SGX535_VERTEX_CONSTANT, 0, 0, 2};
    struct machine m;
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 8;
    p.has_position = true;
    for (uint16_t r = 0; r < 4; r++) {
        const struct sgx535_vertex_source factor = {SGX535_VERTEX_CONSTANT, (uint8_t)(r >> 1), 0,
                                                    (uint16_t)(4u + r)},
                                          addend = {SGX535_VERTEX_ATTRIBUTE, 0, 0, r};
        p.instruction[r] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {r & 1u ? factor : one, r & 1u ? one : factor, addend}};
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, r};
    }
    p.count = 4;
    /* four MADs into o0..o3, the emit */
    CHECK(link(&p, full, false, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 1);
    memset(&m, 0, sizeof(m));
    m.sa[1] = 0.0f;
    m.sa[2] = 1.0f;
    for (unsigned a = 0; a < sizeof(values) / sizeof(values[0]); a++)
        for (unsigned f = 0; f < sizeof(values) / sizeof(values[0]); f++) {
            for (unsigned r = 0; r < 4; r++) {
                m.pa[r] = values[a];
                m.sa[4u + r] = values[f];
            }
            run(&c, &m);
            for (unsigned r = 0; r < 4; r++) {
                volatile float product = 1.0f * (r >> 1 ? -values[f] : values[f]);
                const float v = product + values[a];
                CHECK(isnan(v) ? isnan(m.o[r]) : bits_of(&m.o[r]) == bits_of(&v));
            }
        }
}

/* A position by a matrix, each product and sum an instruction, with one to four components: a
 * defaulted z or y costs nothing and w one MAD a row. The position is what the four components
 * written out give; an infinite matrix entry times a defaulted 0.0 counts for nothing, in every
 * program alike: one that also exports the products and sums has the same bits. */
static void test_link_defaults(void)
{
    static struct sgx535_vertex_nir_program p, more;
    static struct sgx535_vertex_code c, whole, other;
    static const unsigned mads[] = {8, 12, 16, 16};
    static const float values[] = {0.0f,       -0.0f, 1.0f,     -3.25f,    0x1.fffffep60f,
                                   -0x1p-126f, 7.5f,  INFINITY, -INFINITY, NAN};
    const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, 2};
    const struct sgx535_vertex_tc varying = {32, 4, 0, 0, 0};
    uint8_t layout[SGX535_VERTEX_INPUTS];
    uint32_t seed = 1;
    memset(&p, 0, sizeof(p));
    memset(layout, 4, sizeof(layout));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 19;
    p.has_position = true;
    for (uint16_t r = 0; r < 4; r++) {
        struct sgx535_vertex_source sum = {0};
        for (uint16_t k = 0; k < 4; k++) {
            const struct sgx535_vertex_source product = {SGX535_VERTEX_VALUE, 0, 0,
                                                         (uint16_t)p.count};
            p.instruction[p.count++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAD,
                .output = -1,
                .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, k},
                           {SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)(3u + 4u * k + r)},
                           zero}};
            if (k)
                p.instruction[p.count++] = (struct sgx535_vertex_instruction){
                    .opcode = SGX535_VERTEX_MAD, .output = -1, .source = {sum, one, product}};
            sum =
                (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)(p.count - 1u)};
        }
        p.position[r] = sum;
    }
    more = p;
    for (uint16_t k = 0; k < 4; k++) /* row 0's products by y and z and their sums */
        output(&more, 0, 32, 15, false)->source[k] =
            (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)(1u + k)};
    CHECK(link(&p, layout, false, &whole) == SGX535_VERTEX_OK);
    CHECK(whole.instruction_count == 16 + 1);
    for (uint8_t width = 1; width <= 4u; width++) {
        layout[0] = width;
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
        CHECK(c.instruction_count == mads[width - 1u] + 1u);
        CHECK(sgx535_vertex_nir_link(&more, layout, &varying, 1, &other) == SGX535_VERTEX_OK);
        for (unsigned round = 0; round < 4096u; round++) {
            struct machine m, n, reference;
            bool infinite = false;
            memset(&m, 0, sizeof(m));
            for (unsigned k = 0; k < 20u; k++) {
                seed = seed * 1103515245u + 12345u;
                *(k < 16u ? &m.sa[3u + k] : &m.pa[k - 16u]) =
                    values[(seed >> 16) % (round & 1u ? 10u : 7u)];
            }
            m.sa[1] = 0.0f;
            m.sa[2] = 1.0f;
            n = reference = m;
            for (unsigned k = width; k < 4u; k++) {
                reference.pa[k] = k == 3u ? 1.0f : 0.0f;
                for (unsigned r = 0; k < 3u && r < 4u; r++)
                    infinite |= !isfinite(m.sa[3u + 4u * k + r]);
            }
            run(&c, &m);
            run(&other, &n);
            run(&whole, &reference);
            for (unsigned r = 0; r < 4u; r++) {
                CHECK(isnan(m.o[r]) ? isnan(n.o[r]) : bits_of(&m.o[r]) == bits_of(&n.o[r]));
                CHECK(infinite ||
                      (isnan(m.o[r]) ? isnan(reference.o[r]) : m.o[r] == reference.o[r]));
            }
        }
    }
    /* 0.0 x sa3 plus a negated value or a register written since keeps its MAD: a reader may take
     * no modifier, and the register's old value is meant. */
    memset(&p, 0, sizeof(p));
    layout[0] = 2;
    p.zero = 1;
    p.one = 2;
    p.constant_count = 4;
    p.has_position = true;
    for (uint16_t k = 0; k < 2; k++) {
        p.instruction[2u * k] =
            (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MOV,
                                               .output = -1,
                                               .reg = 1,
                                               .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, k}}};
        p.instruction[2u * k + 1u] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 2},
                       {SGX535_VERTEX_CONSTANT, 0, 0, 3},
                       k ? (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 1, 0, 1}
                         : (struct sgx535_vertex_source){SGX535_VERTEX_REGISTER, 0, 0, 0}}};
    }
    p.count = 4;
    for (uint16_t r = 0; r < 4; r++)
        p.position[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)(1u + (r & 2u))};
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
    struct machine m = {.pa = {1.5f, 2.5f}, .sa = {[2] = 1.0f, [3] = 9.0f}};
    run(&c, &m);
    CHECK(m.o[0] == 1.5f && m.o[1] == 1.5f && m.o[2] == -2.5f && m.o[3] == -2.5f);
}

static void test_link(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    uint8_t short_position[SGX535_VERTEX_INPUTS];
    struct machine m, model;
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 23;
    for (uint32_t r = 0; r < 4; r++) {
        uint32_t base = p.count;
        for (uint32_t k = 0; k < 4; k++)
            p.instruction[p.count++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAD,
                .output = -1,
                .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)k},
                           {SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)(3u + 4u * k + r)},
                           k ? (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0,
                                                             (uint16_t)(base + k - 1u)}
                             : (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 1}}};
        p.position[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)(base + 3u)};
    }
    output(&p, 0, 1, 15, true);
    for (uint32_t r = 0; r < 4; r++) {
        p.instruction[p.count] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + r)},
                       {SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)(19u + r)},
                       {SGX535_VERTEX_CONSTANT, 0, 0, 1}}};
        p.output[0].source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)p.count++};
    }
    p.has_position = true;
    /* Without colour: 16 MADs (the last of each row writes o0..o3), the emit. */
    CHECK(link(&p, full, false, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 17);
    for (uint32_t pass = 0; pass < 3; pass++) {
        memset(&m, 0, sizeof(m));
        for (unsigned r = 0; r < 128; r++) {
            m.pa[r] = (float)(r % 7) - 2.5f;
            m.sa[r] = (float)(r % 5) * 0.75f - 1.0f;
        }
        m.sa[1] = 0.0f;
        m.sa[2] = 1.0f;
        memcpy(short_position, full, sizeof(full));
        if (pass == 1)
            short_position[0] = 3; /* p.w reads 1.0 */
        if (pass == 2)
            short_position[0] = 2; /* p.z reads 0.0, p.w 1.0 */
        CHECK(link(&p, short_position, true, &c) == SGX535_VERTEX_OK);
        /* A row's defaulted p.w stays one MAD (the addend times 1.0 plus the matrix entry), its
         * defaulted p.z none. */
        CHECK(c.instruction_count == 16 + 4 + 8 + 1 - 4 * (pass == 2));
        model = m;
        if (pass >= 1)
            model.pa[3] = 1.0f;
        if (pass == 2)
            model.pa[2] = 0.0f;
        run(&c, &m);
        for (uint32_t r = 0; r < 4; r++) {
            float v = 0.0f, k;
            for (uint32_t i = 0; i < 4; i++) {
                volatile float product = model.pa[i] * model.sa[3u + 4u * i + r];
                v = product + v;
            }
            CHECK(!memcmp(&m.o[r], &v, 4));
            {
                volatile float product = model.pa[4u + r] * model.sa[19u + r];
                k = product + 0.0f;
            }
            k = k < 0.0f ? 0.0f : k > 1.0f ? 1.0f : k;
            CHECK(!memcmp(&m.o[4u + r], &k, 4));
        }
    }
    threads(&p, full);
    /* A shared position value is moved; a negated one goes through MAX. */
    p.position[1] = p.position[0];
    p.position[2] = p.position[0];
    p.position[2].negate = 1;
    CHECK(link(&p, full, false, &c) == SGX535_VERTEX_OK);
    /* rows 1 and 2 are dead now: 8 MADs, two moves, a MAX, the emit */
    CHECK(c.instruction_count == 8 + 3 + 1);
    /* COLOR0 partly written: the rest GL's default, z 0.0 and w 1.0 (NIR drops
     * what the fragment program does not read); not written at all: all of
     * it the default, unclamped */
    p.output[0].written = 3;
    CHECK(link(&p, full, true, &c) == SGX535_VERTEX_OK);
    memset(&m, 0, sizeof(m));
    for (unsigned r = 0; r < 128; r++) {
        m.pa[r] = 0.25f;
        m.sa[r] = 2.0f;
    }
    m.sa[1] = 0.0f;
    m.sa[2] = 1.0f;
    run(&c, &m);
    CHECK(m.o[6] == 0.0f && m.o[7] == 1.0f);
    p.output[0].written = 15;
    p.output[0].location = 2;
    CHECK(link(&p, full, true, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 8 + 3 + 4 + 1); /* the position's, then four moves */
    memset(m.o, 0x55, sizeof(m.o));
    run(&c, &m);
    CHECK(m.o[4] == 0.0f && m.o[5] == 0.0f && m.o[6] == 0.0f && m.o[7] == 1.0f);
    /* fadd(-fmul(pa0, sa5), fmul(pa1, sa6)) as NIR gives it: the first product
     * fuses into the add (negated), the second stays (the add reads it as its
     * addend). */
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 7;
    p.instruction[0] =
        (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                           .output = -1,
                                           .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 0},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 5},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 1}}};
    p.instruction[1] =
        (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                           .output = -1,
                                           .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 1},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 6},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 1}}};
    p.instruction[2] =
        (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                           .output = -1,
                                           .source = {{SGX535_VERTEX_VALUE, 1, 0, 0},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 2},
                                                      {SGX535_VERTEX_VALUE, 0, 0, 1}}};
    p.count = 3;
    for (unsigned r = 0; r < 4; r++)
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 2};
    p.has_position = true;
    CHECK(link(&p, full, false, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 2 + 4 + 1);
    memset(&m, 0, sizeof(m));
    m.pa[0] = 1.5f;
    m.pa[1] = -2.25f;
    m.sa[1] = 0.0f;
    m.sa[2] = 1.0f;
    m.sa[5] = 3.0f;
    m.sa[6] = 0.5f;
    run(&c, &m);
    CHECK(m.o[0] == -1.5f * 3.0f + -2.25f * 0.5f && m.o[3] == m.o[0]);
    /* -fmul(pa0, sa5) read twice: the add fuses the other product instead. */
    p.position[3] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 0};
    CHECK(link(&p, full, false, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 2 + 4 + 1);
    run(&c, &m);
    CHECK(m.o[0] == -1.5f * 3.0f + -2.25f * 0.5f && m.o[3] == 1.5f * 3.0f);
    /* A packed UNORM8 colour (BGRA bytes in pa4): position = pa0..pa3 as
     * they are, colour = unpacked bytes x sa3, clamped. */
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 4;
    p.input_count = 2;
    p.input_components[0] = p.input_components[1] = 15;
    for (unsigned r = 0; r < 4; r++) {
        p.instruction[r] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + r)},
                       {SGX535_VERTEX_CONSTANT, 0, 0, 3},
                       {SGX535_VERTEX_CONSTANT, 0, 0, 1}}};
        output(&p, 0, 1, 15, true)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)r};
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)r};
    }
    p.count = 4;
    p.has_position = true;
    {
        uint8_t layout[SGX535_VERTEX_INPUTS];
        const uint32_t bytes = 0x80ff4010u; /* B 0x10, G 0x40, R 0xff, A 0x80 */
        memcpy(layout, full, sizeof(layout));
        layout[1] = 4 | SGX535_VERTEX_PACKED | SGX535_VERTEX_BGRA;
        CHECK(link(&p, layout, true, &c) == SGX535_VERTEX_OK);
        CHECK(c.instruction_count == 4 + 4 + 4 + 8 + 1); /* unpacks, MADs, moves, clamps */
        memset(&m, 0, sizeof(m));
        memcpy(&m.pa[4], &bytes, 4);
        m.sa[1] = 0.0f;
        m.sa[2] = 1.0f;
        m.sa[3] = 2.0f;
        m.pa[0] = 0.5f;
        run(&c, &m);
        /* (float): no x87 excess precision on i686 in the expected values. */
        CHECK(m.o[0] == 0.5f && m.o[4] == 1.0f && m.o[6] == 2.0f * (float)(16.0f / 255.0f));
        CHECK(m.o[5] == 2.0f * (float)(64.0f / 255.0f) && m.o[7] == 1.0f);
        layout[1] = SGX535_VERTEX_BGRA | 4;
        CHECK(link(&p, layout, true, &c) == SGX535_VERTEX_INVALID);
    }
    /* Two- and one-source instructions first, on constants: their unused
     * sources are zero, which names no value (a uniform's floor, then 1/x). */
    {
        static struct sgx535_vertex_nir_program q;
        const struct sgx535_vertex_tc two = {1, 2, 0, 0, 0};
        memset(&q, 0, sizeof(q));
        q.zero = 1;
        q.one = 2;
        q.constant_count = 6;
        q.has_position = true;
        for (uint16_t r = 0; r < 4; r++)
            q.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, r};
        q.instruction[0] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_FRC,
            .output = -1,
            .source = {{SGX535_VERTEX_CONSTANT, 0, 0, 1}, {SGX535_VERTEX_CONSTANT, 0, 0, 5}}};
        q.instruction[1] =
            (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_RCP,
                                               .output = -1,
                                               .source = {{SGX535_VERTEX_CONSTANT, 0, 0, 5}}};
        q.count = 2;
        output(&q, 0, 1, 3, false)->source[0] =
            (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 1, 0, 0};
        q.output[0].source[1] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 1};
        CHECK(sgx535_vertex_nir_link(&q, full, &two, 1, &c) == SGX535_VERTEX_OK);
        memset(&m, 0, sizeof(m));
        m.sa[5] = 2.5f;
        run(&c, &m);
        CHECK(m.o[4] == -(0.0f - floored(2.5f)) && m.o[5] == unary(0, 2.5f));
    }
    /* The position from packed 16- and 8-bit elements: UNORM16 x3 (the fourth
     * GL's 1), SNORM16 x4 and SNORM8 x2 as max(c / 32767 or 127, -1). */
    {
        uint8_t layout[SGX535_VERTEX_INPUTS];
        const uint32_t u16[2] = {0x0000ffffu, 0x00008000u}, s16[2] = {0x7fff8000u, 0xffff4000u};
        const uint32_t s8 = 0x00007f80u; /* -128, 127 */
        float k16, k8;
        p.snorm8 = 4;
        p.snorm16 = 5;
        memcpy(layout, full, sizeof(layout));
        memset(&m, 0, sizeof(m));
        m.sa[1] = 0.0f;
        m.sa[2] = 1.0f;
        m.sa[3] = 2.0f;
        m.sa[4] = k8 = 1.0f / 127.0f;
        m.sa[5] = k16 = 1.0f / 32767.0f;
        layout[0] = 3 | SGX535_VERTEX_PACKED | SGX535_VERTEX_SHORT;
        memcpy(m.pa, u16, sizeof(u16));
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
        model = m;
        run(&c, &m);
        CHECK(m.o[0] == 1.0f && m.o[1] == 0.0f && m.o[2] == (float)(32768.0f / 65535.0f) &&
              m.o[3] == 1.0f);
        m = model;
        layout[0] = 4 | SGX535_VERTEX_PACKED | SGX535_VERTEX_SHORT | SGX535_VERTEX_SIGNED;
        memcpy(m.pa, s16, sizeof(s16));
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
        run(&c, &m);
        CHECK(m.o[0] == -1.0f && m.o[1] == (float)(32767.0f * k16) && m.o[2] == 16384.0f * k16 &&
              m.o[3] == -k16);
        m = model;
        layout[0] = 2 | SGX535_VERTEX_PACKED | SGX535_VERTEX_SIGNED;
        memcpy(m.pa, &s8, sizeof(s8));
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
        run(&c, &m);
        CHECK(m.o[0] == -1.0f && m.o[1] == (float)(127.0f * k8) && m.o[2] == 0.0f &&
              m.o[3] == 1.0f);
        /* Refused: flags without PACKED, BGRA bytes with a sign, no constants. */
        layout[0] = 4 | SGX535_VERTEX_SIGNED;
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_INVALID);
        layout[0] = 4 | SGX535_VERTEX_PACKED | SGX535_VERTEX_BGRA | SGX535_VERTEX_SIGNED;
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_INVALID);
        layout[0] = 2 | SGX535_VERTEX_PACKED | SGX535_VERTEX_SIGNED;
        p.snorm8 = 0;
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_INVALID);
        p.snorm8 = 4;
    }
}

/* Texture coordinates in the fragment stage's order, of the sizes it reads:
 * COLOR0 clamped, the others as written; one of 1 to 4 components; ten of
 * four fill o43. */
/* A packed vec4 output linked as one 4-component TC and as an x,y TC plus a FROM_Z z,w TC gives
 * the same words; an output that writes only x,y gives the second TC z = 0, w = 1; FROM_Z needs
 * two components and no guest. */
static void test_link_from_z(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c4, c22;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_tc one[1] = {{32, 4, 0, 0, 0}},
                                  two[2] = {{32, 2, 0, 0, 0},
                                            {32 | SGX535_VERTEX_FROM_Z, 2, 0, 0, 0}},
                                  unwritten[2] = {{33, 2, 0, 0, 0},
                                                  {33 | SGX535_VERTEX_FROM_Z, 2, 0, 0, 0}},
                                  three[1] = {{32 | SGX535_VERTEX_FROM_Z, 3, 0, 0, 0}},
                                  guest[1] = {{32 | SGX535_VERTEX_FROM_Z, 2, 0, 40, 1}};
    struct machine m;
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 13;
    p.has_position = true;
    for (uint16_t r = 0; r < 4; r++) {
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, r};
        output(&p, 0, 32, 15, false)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + r)};
        output(&p, 1, 33, 3, false)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(8u + r)};
    }
    memset(&m, 0, sizeof(m));
    for (unsigned r = 0; r < 16; r++)
        m.pa[r] = (float)r * 0.75f - 3.0f;
    m.sa[1] = 0.0f;
    m.sa[2] = 1.0f;
    CHECK(sgx535_vertex_nir_link(&p, full, one, 1, &c4) == SGX535_VERTEX_OK);
    CHECK(sgx535_vertex_nir_link(&p, full, two, 2, &c22) == SGX535_VERTEX_OK);
    CHECK(c4.instruction_count == c22.instruction_count);
    CHECK(!memcmp(c4.words, c22.words, 8u * c4.instruction_count));
    run(&c22, &m);
    CHECK(m.o[4] == m.pa[4] && m.o[5] == m.pa[5] && m.o[6] == m.pa[6] && m.o[7] == m.pa[7]);
    memset(m.o, 0x55, sizeof(m.o));
    CHECK(sgx535_vertex_nir_link(&p, full, unwritten, 2, &c22) == SGX535_VERTEX_OK);
    run(&c22, &m);
    CHECK(m.o[4] == m.pa[8] && m.o[5] == m.pa[9] && m.o[6] == 0.0f && m.o[7] == 1.0f);
    CHECK(sgx535_vertex_nir_link(&p, full, three, 1, &c22) == SGX535_VERTEX_INVALID);
    CHECK(sgx535_vertex_nir_link(&p, full, guest, 1, &c22) == SGX535_VERTEX_INVALID);
}

/* the opcodes that only a program with branches or a local area holds */
static const uint8_t not_straight[] = {SGX535_VERTEX_TEST,       SGX535_VERTEX_BR,
                                       SGX535_VERTEX_LOCAL_AREA, SGX535_VERTEX_LOCAL_INDEX,
                                       SGX535_VERTEX_LOCAL_LOAD, SGX535_VERTEX_LOCAL_STORE};

/* sgx535_vertex_nir_position_matrix: Mesa's transform by columns (MUL, then MADs), one by rows with
 * sums added by a factor of 1.0, translation constants and a pass-through give the CB0 word or
 * literal of each term; a second input, a component read twice, a modifier, a product of inputs, a
 * branch or a local area is -1. */
static void test_position_matrix(void)
{
    static struct sgx535_vertex_nir_program p;
    struct sgx535_vertex_constant m[4][5];
    const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, 2};
    memset(&p, 0, sizeof(p));
    p.has_position = true;
    p.constant_count = 19;
    p.constant[0] = (struct sgx535_vertex_constant){SGX535_VERTEX_RESERVED, 0};
    p.constant[1] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 0};
    p.constant[2] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 0x3f800000u};
    for (uint16_t k = 0; k < 16; k++)
        p.constant[3 + k] = (struct sgx535_vertex_constant){SGX535_VERTEX_WORD, 40u + k};
    /* input 1: value 4 R + C holds row R's terms up to C, word 40 + 4 R + C each */
    p.count = 16;
    for (uint16_t k = 0; k < 16; k++) {
        const uint16_t r = k / 4u, c = k % 4u;
        p.instruction[k] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = -1,
            .source = {
                {SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + c)},
                {SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)(3u + k)},
                c ? (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)(k - 1u)}
                  : zero}};
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, k};
    }
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == 1);
    for (uint32_t r = 0; r < 4; r++)
        for (uint32_t c = 0; c < 5; c++)
            CHECK(c < 4 ? m[r][c].kind == SGX535_VERTEX_WORD && m[r][c].value == 40u + 4u * r + c
                        : m[r][c].kind == SGX535_VERTEX_LITERAL && !m[r][c].value);
    /* row 3 as (x + y) + (z + word), the sums through a factor of 1.0 on either side */
    p.instruction[14].source[2] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 18};
    p.instruction[15].source[0] = one;
    p.instruction[15].source[1] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 13};
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == 1 && m[3][0].value == 52u &&
          m[3][1].value == 53u && m[3][2].value == 54u && m[3][3].kind == SGX535_VERTEX_LITERAL &&
          !m[3][3].value && m[3][4].kind == SGX535_VERTEX_WORD && m[3][4].value == 55u);
    p.instruction[15].source[0] = p.instruction[15].source[1], p.instruction[15].source[1] = one;
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == 1 && m[3][1].value == 53u);
    const struct sgx535_vertex_nir_program whole = p;
    p.constant[18].value = 0; /* word 0, not a literal zero */
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == 1 && m[3][4].kind == SGX535_VERTEX_WORD &&
          !m[3][4].value);
    p = whole;
    p.instruction[14].source[0].index = 5; /* y twice */
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    p.instruction[14].source[0].index = 10; /* another input's z */
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    p = whole;
    p.instruction[14].source[0].negate = 1;
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    p = whole;
    p.instruction[14].source[1].absolute = 1;
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    p = whole;
    p.position[3].negate = 1;
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    p = whole;
    p.instruction[14].source[1] = p.instruction[14].source[0]; /* z squared */
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    p = whole;
    p.instruction[14].opcode = SGX535_VERTEX_MAX;
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    p = whole;
    p.instruction[0].reg = 1;
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    for (unsigned k = 0; k < sizeof(not_straight); k++) {
        p = whole;
        p.instruction[p.count++] =
            (struct sgx535_vertex_instruction){.opcode = not_straight[k], .output = -1};
        CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    }
    p = whole;
    p.constant[18].kind = SGX535_VERTEX_INTEGER;
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
    /* a pass-through: x and y of the input, z and w literals */
    p = whole;
    p.position[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 8};
    p.position[1] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 9};
    p.position[2] = zero, p.position[3] = one;
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == 2 && m[0][0].value == 0x3f800000u &&
          !m[0][1].value && m[1][1].value == 0x3f800000u && !m[2][4].value &&
          m[3][4].value == 0x3f800000u);
    p.has_position = false;
    CHECK(sgx535_vertex_nir_position_matrix(&p, m) == -1);
}

/* sgx535_vertex_nir_position_input: an input's x and y through MOV hops, z and w literals, is
 * that input with their bits; a negated, swizzled or computed x or y, a non-literal z or w, a
 * branch or a local area is -1. */
static void test_position_input(void)
{
    static struct sgx535_vertex_nir_program p;
    uint32_t zw[2] = {0, 0};
    memset(&p, 0, sizeof(p));
    p.constant_count = 3;
    p.constant[1] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 0x3f000000u};
    p.constant[2] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 0x3f800000u};
    p.constant[0] = (struct sgx535_vertex_constant){SGX535_VERTEX_RESERVED, 0};
    p.has_position = true;
    p.count = 1;
    p.instruction[0] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 9}}};
    p.position[0] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 0};
    p.position[1] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 9};
    p.position[2] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 1};
    p.position[3] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 2};
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == -1); /* y is x's component */
    p.instruction[0].source[0].index = 8;
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == 2 && zw[0] == 0x3f000000u &&
          zw[1] == 0x3f800000u);
    p.position[1].negate = 1;
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == -1);
    p.position[1].negate = 0;
    p.instruction[0].opcode = SGX535_VERTEX_MAD;
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == -1);
    p.instruction[0].opcode = SGX535_VERTEX_MOV;
    p.position[3] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 11};
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == -1);
    p.position[3] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 0};
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == -1);
    p.position[3] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 2};
    p.instruction[0].reg = 1;
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == -1);
    p.instruction[0].reg = 0;
    p.count = 2;
    for (unsigned k = 0; k < sizeof(not_straight); k++) {
        p.instruction[1] =
            (struct sgx535_vertex_instruction){.opcode = not_straight[k], .output = -1};
        CHECK(sgx535_vertex_nir_position_input(&p, zw) == -1);
    }
    p.instruction[1] =
        (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MOV, .output = -1};
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == 2);
    p.count = 1;
    /* a pass-through program: z and w the same input's components 2 and 3, or literals */
    bool w_input = false;
    uint32_t w = 0;
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == 2 && !w_input && w == 0x3f800000u);
    p.position[2] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 10};
    p.position[3] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 11};
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == -1 &&
          sgx535_vertex_nir_position_passed(&p, &w_input, &w) == 2 && w_input);
    p.position[3].index = 15; /* another input's w */
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == -1);
    p.position[3].index = 11;
    p.position[2].negate = 1;
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == -1);
    p.position[2].negate = 0;
    p.position[2] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 0};
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == -1); /* not a literal */
    p.position[2] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 1};
    /* its varyings: one affine in the inputs (a move, a negation, a MAD by constants) takes at a
     * tile's corners the values the quad interpolates there; a product of inputs, an absolute
     * value or a clamped colour does not */
    p.count = 3;
    p.instruction[1] =
        (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                           .output = -1,
                                           .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 4},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 2}}};
    p.instruction[2] =
        (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                           .output = -1,
                                           .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 4},
                                                      {SGX535_VERTEX_ATTRIBUTE, 0, 0, 5},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 0}}};
    p.output_count = 1;
    p.output[0] = (struct sgx535_vertex_nir_output){
        .location = 9, .written = 1, .source = {{SGX535_VERTEX_VALUE, 0, 0, 1}}};
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == 2);
    p.output[0].source[0].index = 2;
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == -1);
    p.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 1, 0, 4};
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == 2);
    p.output[0].source[0].absolute = 1;
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == -1);
    p.output[0].source[0].absolute = 0;
    p.output[0].clamp = 1;
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == -1); /* a negated input */
    p.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 1};
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == -1); /* a MAD of an input */
    /* Mesa's glDrawPixels/glBitmap/glCopyPixels program: COL0 a clamped copy of an input */
    p.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 4};
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == 2 &&
          sgx535_vertex_nir_clamped_inputs(&p) == 2u);
    p.output[0].clamp = 0;
    CHECK(!sgx535_vertex_nir_clamped_inputs(&p));
    p.output[0].clamp = 1;
    p.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 1};
    CHECK(sgx535_vertex_nir_position_passed(&p, &w_input, &w) == 2); /* a constant colour */
    p.count = 1;
    p.output_count = 0;
    p.has_position = false;
    CHECK(sgx535_vertex_nir_position_input(&p, zw) == -1 &&
          sgx535_vertex_nir_position_passed(&p, &w_input, &w) == -1);
}

/* A clamped colour already in [0, 1] keeps no MAX and MIN: an unmodified UNORM8 unpack read
 * only there writes the output itself, one also read elsewhere is moved, and the +0 and +1
 * constants are moved. Every byte value gives the bits the clamp of its unpack gives. A
 * modified unpack (-c) keeps its clamp. */
static float sample_unorm8(float byte);
static void test_link_unorm_color(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c;
    uint8_t layout[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc shared[2] = {{1, 4, 0, 0, 0}, {32, 1, 0, 0, 0}};
    struct machine m;
    memset(layout, 4, sizeof(layout));
    layout[1] = 4 | SGX535_VERTEX_PACKED | SGX535_VERTEX_BGRA;
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 3;
    p.input_count = 2;
    p.input_components[0] = p.input_components[1] = 15;
    p.has_position = true;
    for (uint16_t r = 0; r < 4; r++) {
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, r};
        output(&p, 0, 1, 15, true)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + r)};
    }
    /* four position moves, four unpacks into the colour, the emit */
    CHECK(link(&p, layout, true, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 4 + 1);
    memset(&m, 0, sizeof(m));
    m.sa[1] = 0.0f;
    m.sa[2] = 1.0f;
    for (uint32_t b = 0; b < 256u; b++) {
        const uint32_t bytes =
            b | ((b + 85u) & 255u) << 8 | ((b + 170u) & 255u) << 16 | ((b + 255u) & 255u) << 24;
        const unsigned lane[4] = {2, 1, 0, 3}; /* BGRA: R is byte 2 */
        memcpy(&m.pa[4], &bytes, 4);
        memset(m.o, 0x55, sizeof(m.o));
        run(&c, &m);
        for (unsigned k = 0; k < 4; k++) {
            const float x = sample_unorm8((float)(bytes >> 8u * lane[k] & 255u)),
                        clamped = fminf(fmaxf(x, 0.0f), 1.0f);
            CHECK(bits_of(&m.o[4u + k]) == bits_of(&clamped));
        }
    }
    /* COLOR0.x also a varying's: a move into each */
    output(&p, 1, 32, 1, false)->source[0] =
        (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 4};
    CHECK(sgx535_vertex_nir_link(&p, layout, shared, 2, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 4 + 2 + 1);
    p.output_count = 1;
    /* -c and the defaults: MAX and MIN for the negated x, moves of +0 (z) and +1 (w) */
    p.output[0].source[0].negate = 1;
    p.output[0].written = 3;
    CHECK(link(&p, layout, true, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 2 + 2 + 2 + 1);
    {
        const uint32_t bytes = 0x00ff4010u;
        memcpy(&m.pa[4], &bytes, 4);
        run(&c, &m);
        CHECK(m.o[4] == 0.0f && m.o[5] == sample_unorm8(64.0f) && m.o[6] == 0.0f && m.o[7] == 1.0f);
    }
}

static void test_link_varyings(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_tc both[2] = {{1, 4, 0, 0, 0}, {32, 2, 0, 0, 0}},
                                  swapped[2] = {{32, 2, 0, 0, 0}, {1, 4, 0, 0, 0}};
    struct sgx535_vertex_tc tc[SGX535_VERTEX_LINK_TCS + 1u];
    struct machine m;
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 13;
    p.has_position = true;
    for (uint16_t r = 0; r < 4; r++) {
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, r};
        output(&p, 0, 32, 3, false)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + r)};
    }
    for (uint16_t r = 0; r < 4; r++) {
        output(&p, 1, 1, 15, true)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(8u + r)};
        output(&p, 2, 4, 15, false)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(12u + r)};
    }
    memset(&m, 0, sizeof(m));
    for (unsigned r = 0; r < 16; r++)
        m.pa[r] = (float)r * 0.75f - 3.0f;
    m.pa[4] = -2.0f; /* VAR0 out of [0, 1], unclamped */
    m.pa[5] = 3.5f;
    m.pa[8] = 1.5f;
    m.pa[9] = -0.5f;
    m.pa[10] = 0.25f;
    m.sa[1] = 0.0f;
    m.sa[2] = 1.0f;
    /* four position moves, COLOR0's MAX and MIN per component, two moves */
    CHECK(sgx535_vertex_nir_link(&p, full, both, 2, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 8 + 2 + 1);
    run(&c, &m);
    CHECK(m.o[0] == m.pa[0] && m.o[3] == m.pa[3]);
    CHECK(m.o[4] == 1.0f && m.o[5] == 0.0f && m.o[6] == 0.25f && m.o[7] == 1.0f);
    CHECK(m.o[8] == -2.0f && m.o[9] == 3.5f);
    memset(m.o, 0, sizeof(m.o));
    CHECK(sgx535_vertex_nir_link(&p, full, swapped, 2, &c) == SGX535_VERTEX_OK);
    run(&c, &m);
    CHECK(m.o[4] == m.pa[4] && m.o[5] == m.pa[5] && m.o[6] == 1.0f && m.o[9] == 1.0f);
    /* COLOR0 unclamped (GL's clamp_vertex_color off): as written, no MAX/MIN. */
    {
        const struct sgx535_vertex_tc unclamped[2] = {{1, 4, 1, 0, 0}, {32, 2, 0, 0, 0}};
        memset(m.o, 0, sizeof(m.o));
        CHECK(sgx535_vertex_nir_link(&p, full, unclamped, 2, &c) == SGX535_VERTEX_OK);
        CHECK(c.instruction_count == 4 + 4 + 2 + 1);
        run(&c, &m);
        CHECK(m.o[4] == 1.5f && m.o[5] == -0.5f && m.o[6] == 0.25f && m.o[8] == -2.0f);
    }
    /* Points: gl_PointSize, which the program leaves, after COLOR0 as 1.0;
     * a point size of other than one component is refused. */
    {
        const struct sgx535_vertex_tc psize[2] = {{1, 4, 0, 0, 0},
                                                  {SGX535_VERTEX_POINT_SIZE, 1, 0, 0, 0}},
                                      wide[2] = {{1, 4, 0, 0, 0},
                                                 {SGX535_VERTEX_POINT_SIZE, 2, 0, 0, 0}};
        memset(m.o, 0, sizeof(m.o));
        CHECK(sgx535_vertex_nir_link(&p, full, psize, 2, &c) == SGX535_VERTEX_OK);
        run(&c, &m);
        CHECK(m.o[4] == 1.0f && m.o[7] == 1.0f && m.o[8] == 1.0f);
        CHECK(sgx535_vertex_nir_link(&p, full, wide, 2, &c) == SGX535_VERTEX_INVALID);
    }
    /* ten coordinates of two and the point size after them */
    {
        struct sgx535_vertex_tc points[SGX535_VERTEX_LINK_TCS];
        for (unsigned t = 0; t < SGX535_VERTEX_TCS; t++)
            points[t] = (struct sgx535_vertex_tc){32, 2, 0, 0, 0};
        points[SGX535_VERTEX_TCS] = (struct sgx535_vertex_tc){SGX535_VERTEX_POINT_SIZE, 1, 0, 0, 0};
        memset(m.o, 0, sizeof(m.o));
        CHECK(sgx535_vertex_nir_link(&p, full, points, SGX535_VERTEX_LINK_TCS, &c) ==
              SGX535_VERTEX_OK);
        run(&c, &m);
        for (unsigned t = 0; t < SGX535_VERTEX_TCS; t++)
            CHECK(m.o[4u + 2u * t] == m.pa[4] && m.o[5u + 2u * t] == m.pa[5]);
        CHECK(m.o[4u + 2u * SGX535_VERTEX_TCS] == 1.0f);
    }
    /* a component not written (location 32 writes x and y): GL's 0.0 */
    tc[0] = (struct sgx535_vertex_tc){32, 3, 0, 0, 0};
    memset(m.o, 0x55, sizeof(m.o));
    CHECK(sgx535_vertex_nir_link(&p, full, tc, 1, &c) == SGX535_VERTEX_OK);
    run(&c, &m);
    CHECK(m.o[4] == m.pa[4] && m.o[5] == m.pa[5] && m.o[6] == 0.0f);
    /* a location the program does not write at all gives GL's default in every
     * component, 0, 0, 0, 1 and not clamped, wherever the fragment stage puts
     * it: BFC0 (13) behind COLOR0 (the fragment program a lowered two-sided
     * colour reads when the vertex program sets one face), and a generic
     * varying (33) behind one it writes */
    {
        const struct sgx535_vertex_tc faces[2] = {{1, 4, 0, 0, 0}, {13, 4, 0, 0, 0}},
                                      generic[3] = {
                                          {33, 3, 0, 0, 0}, {32, 2, 0, 0, 0}, {33, 4, 0, 0, 0}};
        memset(m.o, 0x55, sizeof(m.o));
        CHECK(sgx535_vertex_nir_link(&p, full, faces, 2, &c) == SGX535_VERTEX_OK);
        CHECK(c.instruction_count == 4 + 8 + 4 + 1);
        run(&c, &m);
        CHECK(m.o[4] == 1.0f && m.o[5] == 0.0f && m.o[6] == 0.25f && m.o[7] == 1.0f);
        CHECK(m.o[8] == 0.0f && m.o[9] == 0.0f && m.o[10] == 0.0f && m.o[11] == 1.0f);
        memset(m.o, 0x55, sizeof(m.o));
        CHECK(sgx535_vertex_nir_link(&p, full, generic, 3, &c) == SGX535_VERTEX_OK);
        CHECK(c.instruction_count == 4 + 3 + 2 + 4 + 1);
        run(&c, &m);
        CHECK(m.o[4] == 0.0f && m.o[5] == 0.0f && m.o[6] == 0.0f);
        CHECK(m.o[7] == m.pa[4] && m.o[8] == m.pa[5]);
        CHECK(m.o[9] == 0.0f && m.o[10] == 0.0f && m.o[11] == 0.0f && m.o[12] == 1.0f);
    }
    /* gl_PointCoord (25), which no vertex program writes: the two dwords of the coordinate the
     * hardware fills for a sprite (HW-PNT-001) are zeros, and what the program writes follows */
    {
        const struct sgx535_vertex_tc sprite[2] = {{25, 2, 0, 0, 0}, {32, 2, 0, 0, 0}};
        memset(m.o, 0x55, sizeof(m.o));
        CHECK(sgx535_vertex_nir_link(&p, full, sprite, 2, &c) == SGX535_VERTEX_OK);
        CHECK(c.instruction_count == 4 + 2 + 2 + 1);
        run(&c, &m);
        CHECK(m.o[4] == 0.0f && m.o[5] == 0.0f && m.o[6] == m.pa[4] && m.o[7] == m.pa[5]);
    }
    /* sizes and counts out of range: refused */
    tc[0] = (struct sgx535_vertex_tc){4, 0, 0, 0, 0};
    CHECK(sgx535_vertex_nir_link(&p, full, tc, 1, &c) == SGX535_VERTEX_INVALID);
    tc[0] = (struct sgx535_vertex_tc){4, 5, 0, 0, 0};
    CHECK(sgx535_vertex_nir_link(&p, full, tc, 1, &c) == SGX535_VERTEX_INVALID);
    CHECK(sgx535_vertex_nir_link(&p, full, NULL, 1, &c) == SGX535_VERTEX_INVALID);
    for (unsigned t = 0; t <= SGX535_VERTEX_LINK_TCS; t++)
        tc[t] = (struct sgx535_vertex_tc){4, 4, 0, 0, 0};
    CHECK(sgx535_vertex_nir_link(&p, full, tc, SGX535_VERTEX_LINK_TCS + 1u, &c) ==
          SGX535_VERTEX_INVALID);
    /* ten outputs of four constants: o4 to o43 */
    p.output_count = 0;
    for (uint32_t k = 0; k < SGX535_VERTEX_TCS; k++) {
        struct sgx535_vertex_nir_output *o = output(&p, k, (uint16_t)(32u + k), 15, false);
        for (unsigned r = 0; r < 4; r++)
            o->source[r] =
                (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)(3u + k)};
        tc[SGX535_VERTEX_TCS - 1u - k] = (struct sgx535_vertex_tc){(uint16_t)(32u + k), 4, 0, 0, 0};
        m.sa[3u + k] = (float)k + 0.5f;
    }
    CHECK(sgx535_vertex_nir_link(&p, full, tc, SGX535_VERTEX_TCS, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 40 + 1 && SGX535_VERTEX_OUTPUTS == 4 + 40 + 1 + 6);
    memset(m.o, 0, sizeof(m.o));
    run(&c, &m);
    for (uint32_t k = 0; k < SGX535_VERTEX_TCS; k++)
        CHECK(m.o[4u + 4u * k] == m.sa[3u + SGX535_VERTEX_TCS - 1u - k] &&
              m.o[7u + 4u * k] == m.o[4u + 4u * k]);
    /* a guest (fog, one component) in the first slot's r, the slot's own s, t and q kept; a
     * guest outside r and q, or past the slot, is refused */
    {
        struct sgx535_vertex_nir_output *fog = output(&p, SGX535_VERTEX_TCS, 50, 1, false);
        fog->source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 2};
        m.sa[2] = -7.25f;
        tc[0].guest = 50, tc[0].guest_component = 2;
        CHECK(sgx535_vertex_nir_link(&p, full, tc, SGX535_VERTEX_TCS, &c) == SGX535_VERTEX_OK);
        memset(m.o, 0, sizeof(m.o));
        run(&c, &m);
        const float own = m.sa[3u + SGX535_VERTEX_TCS - 1u];
        CHECK(m.o[4] == own && m.o[5] == own && m.o[6] == -7.25f && m.o[7] == own);
        tc[0].guest_component = 1;
        CHECK(sgx535_vertex_nir_link(&p, full, tc, SGX535_VERTEX_TCS, &c) == SGX535_VERTEX_INVALID);
        tc[0].components = 2, tc[0].guest_component = 2;
        CHECK(sgx535_vertex_nir_link(&p, full, tc, SGX535_VERTEX_TCS, &c) == SGX535_VERTEX_INVALID);
    }
}

/* A point size the program computes, as create_vs leaves it: its value held to 1..16 by a MAX
 * and a MIN (SA 1.0 and SA 16.0). A draw of points links it as the first dword after the
 * position, run on the model of the words; a draw of anything else links none of the
 * instructions that make it. */
static void test_link_point_size(void)
{
    static const float in[] = {0.001f, 0.5f, 1.0f, 3.0f, 14.5f, 16.0f, 20.0f, 40.0f, -2.0f};
    static const float held[] = {1.0f, 1.0f, 1.0f, 3.0f, 14.5f, 16.0f, 16.0f, 16.0f, 1.0f};
    static struct sgx535_vertex_nir_program p, plain;
    static struct sgx535_vertex_code c, other, bare;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_tc size = {SGX535_VERTEX_POINT_SIZE, 1, 0, 0, 0};
    struct machine m;
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 4;
    p.has_position = true;
    for (uint16_t r = 0; r < 4; r++)
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, r};
    plain = p;
    p.instruction[0] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MAX,
        .output = -1,
        .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 4}, {SGX535_VERTEX_CONSTANT, 0, 0, 2}}};
    p.instruction[1] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MIN,
        .output = -1,
        .source = {{SGX535_VERTEX_VALUE, 0, 0, 0}, {SGX535_VERTEX_CONSTANT, 0, 0, 3}}};
    p.count = 2;
    output(&p, 0, SGX535_VERTEX_POINT_SIZE, 1, false)->source[0] =
        (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 1};
    memset(&m, 0, sizeof(m));
    m.sa[2] = 1.0f;
    m.sa[3] = 16.0f;
    CHECK(sgx535_vertex_nir_link(&p, full, &size, 1, &c) == SGX535_VERTEX_OK);
    for (unsigned k = 0; k < sizeof(in) / sizeof(in[0]); k++) {
        m.pa[4] = in[k];
        run(&c, &m);
        CHECK(m.o[4] == held[k]);
    }
    /* no size linked: the position's four moves and the emit, as a program without the output */
    CHECK(sgx535_vertex_nir_link(&p, full, NULL, 0, &other) == SGX535_VERTEX_OK);
    CHECK(sgx535_vertex_nir_link(&plain, full, NULL, 0, &bare) == SGX535_VERTEX_OK);
    CHECK(other.instruction_count == bare.instruction_count &&
          c.instruction_count > bare.instruction_count);
    /* a program that writes none gives 1.0 in the same place */
    CHECK(sgx535_vertex_nir_link(&plain, full, &size, 1, &other) == SGX535_VERTEX_OK);
    m.o[4] = 0.0f;
    run(&other, &m);
    CHECK(m.o[4] == 1.0f);
    /* UNWRITTEN: the store is not linked, whatever it computes; the words are those of the
     * program that writes none, and the instructions that made the size go */
    {
        const struct sgx535_vertex_tc ignored = {SGX535_VERTEX_POINT_SIZE | SGX535_VERTEX_UNWRITTEN,
                                                 1, 0, 0, 0};
        CHECK(sgx535_vertex_nir_link(&p, full, &ignored, 1, &bare) == SGX535_VERTEX_OK);
        CHECK(bare.instruction_count == other.instruction_count &&
              !memcmp(bare.words, other.words, 8u * other.instruction_count));
        m.pa[4] = 7.0f;
        m.o[4] = 0.0f;
        run(&bare, &m);
        CHECK(m.o[4] == 1.0f);
    }
    /* LARGER: one more, a store's, the default and a size the program passes unchanged */
    {
        struct sgx535_vertex_tc larger = {SGX535_VERTEX_POINT_SIZE | SGX535_VERTEX_LARGER, 1, 0, 0,
                                          0};
        CHECK(sgx535_vertex_nir_link(&p, full, &larger, 1, &c) == SGX535_VERTEX_OK);
        for (unsigned k = 0; k < sizeof(in) / sizeof(in[0]); k++) {
            m.pa[4] = in[k];
            run(&c, &m);
            CHECK(m.o[4] == held[k] + 1.0f);
        }
        CHECK(sgx535_vertex_nir_link(&plain, full, &larger, 1, &c) == SGX535_VERTEX_OK);
        run(&c, &m);
        CHECK(m.o[4] == 2.0f);
        m.pa[4] = 7.0f;
        p.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 4};
        CHECK(sgx535_vertex_nir_link(&p, full, &larger, 1, &c) == SGX535_VERTEX_OK);
        run(&c, &m);
        CHECK(m.o[4] == 8.0f);
        larger.location |= SGX535_VERTEX_UNWRITTEN;
        CHECK(sgx535_vertex_nir_link(&p, full, &larger, 1, &c) == SGX535_VERTEX_OK);
        run(&c, &m);
        CHECK(m.o[4] == 2.0f);
    }
}

static void test_indexed_load(void)
{
    const struct sgx535_vertex_source a = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 2},
                                      b = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 3},
                                      mask = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      first = {SGX535_VERTEX_VALUE, 0, 0, 0},
                                      second = {SGX535_VERTEX_VALUE, 0, 0, 1};
    struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_LOAD4, .output = -1, .source = {a, mask}},
        {.opcode = SGX535_VERTEX_LOAD4, .output = -1, .source = {b, mask}},
        {.opcode = SGX535_VERTEX_LOAD_LANE, .output = 0, .source = {first}},
        {.opcode = SGX535_VERTEX_LOAD_LANE, .output = 1, .source = {second}, .condition = 1},
        {.opcode = SGX535_VERTEX_LOAD_LANE, .output = 2, .source = {first}, .condition = 3},
        {.opcode = SGX535_VERTEX_LOAD_LANE, .output = 3, .source = {second}, .condition = 2},
    };
    const uint32_t cb0[] = {0x3e800000u, 0x3f800000u, 0x40000000u, 0x40400000u,
                            0x40800000u, 0x40a00000u, 0x40c00000u, 0x40e00000u,
                            0x41000000u, 0,           0,           0};
    struct sgx535_vertex_code c;
    struct machine m = {.cb0 = cb0, .cb0_va = 0x12345004u, .cb0_words = 12};
    CHECK(sgx535_vertex_encode(in, 6, 4, &c) == SGX535_VERTEX_OK);
    CHECK(c.temps == 9 && c.instruction_count == 15);
    put_bits(m.sa, m.cb0_va);
    put_bits(m.sa + 1, 7);
    for (unsigned k = 0; k < 16; k++) {
        unsigned x = k & 7u, y = (7u - k) & 7u;
        m.pa[2] = k < 8 ? (float)x : (float)(x + 65528u);
        m.pa[3] = (float)y;
        run(&c, &m);
        CHECK(bits_of(m.o) == cb0[x + 1u] && bits_of(m.o + 1) == cb0[y + 2u] &&
              bits_of(m.o + 2) == cb0[x + 4u] && bits_of(m.o + 3) == cb0[y + 3u]);
    }
    m.pa[2] = NAN;
    m.pa[3] = -1.0f;
    run(&c, &m);
    CHECK(bits_of(m.o) == cb0[8] && bits_of(m.o + 1) == 0 && bits_of(m.o + 2) == 0 &&
          bits_of(m.o + 3) == 0);
    in[2].opcode = SGX535_VERTEX_MOV;
    CHECK(sgx535_vertex_encode(in, 6, 4, &c) == SGX535_VERTEX_INVALID);
}

/* Fetched integers become floats as the upload converts an SA register's, rounded to nearest: each
 * is the last reader of its lane, whose temporary the conversion must not take. */
static void test_indexed_integers(void)
{
    const struct sgx535_vertex_source index = {SGX535_VERTEX_ATTRIBUTE, 0, 0, 2},
                                      mask = {SGX535_VERTEX_CONSTANT, 0, 0, 1};
    const uint8_t integer = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S32, 0u);
    struct sgx535_vertex_instruction in[11] = {
        {.opcode = SGX535_VERTEX_LOAD4, .output = -1, .source = {index, mask}}};
    const int32_t cb0[] = {0,         -5, 70000, -70000, 16777217, INT32_MAX,
                           INT32_MIN, -1, 1,     65535,  0,        0};
    struct sgx535_vertex_code c;
    struct machine m = {.cb0 = (const uint32_t *)cb0, .cb0_va = 0x12345004u, .cb0_words = 12};
    for (unsigned k = 0; k < 4u; k++) {
        in[1u + k] = (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_LOAD_LANE,
                                                        .output = -1,
                                                        .source = {{SGX535_VERTEX_VALUE, 0, 0, 0}},
                                                        .condition = (uint8_t)k};
        in[5u + k] = (struct sgx535_vertex_instruction){
            .opcode = integer,
            .output = (int8_t)(k & 1u ? (int)k : -1),
            .source = {{SGX535_VERTEX_VALUE, 0, 0, (uint16_t)(1u + k)}}};
    }
    in[9] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MOV, .output = 0, .source = {{SGX535_VERTEX_VALUE, 0, 0, 5}}};
    in[10] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MOV, .output = 2, .source = {{SGX535_VERTEX_VALUE, 0, 0, 7}}};
    CHECK(sgx535_vertex_encode(in, 11, 4, &c) == SGX535_VERTEX_OK);
    put_bits(m.sa, m.cb0_va);
    put_bits(m.sa + 1, 7);
    for (unsigned k = 0; k < 8u; k++) {
        m.pa[2] = (float)k;
        run(&c, &m);
        for (unsigned l = 0; l < 4u; l++)
            CHECK(m.o[l] == (float)cb0[1u + k + l]); /* a leading dword */
    }
    in[5].source[0].index = 0; /* the four dwords themselves */
    CHECK(sgx535_vertex_encode(in, 11, 4, &c) == SGX535_VERTEX_INVALID);
}

/* A CB0 dword past the SA registers is read from the draw's copy (memory words
 * first) as an indexed one is: INDEX puts the vec4's dword index in a
 * temporary (a limm of a 16-bit integer as F32), LOAD4 fetches it under the
 * draw's mask and a lane picks the dword. The dwords are the first past SA,
 * 599 and the last of a 64 KiB buffer; in the second pass the last one's
 * index is past the mask, and wraps inside the copy. */
static void test_constants_overflow_memory(void)
{
    enum { MEMORY = 20, WORDS = 32768, DWORDS = 4 };
    static uint32_t cb0[1 + WORDS + 3]; /* the pad word, the copy, the slack after its mask */
    static const uint32_t word[DWORDS] = {130, 599, 16383, 5};
    const struct sgx535_vertex_source mask = {SGX535_VERTEX_CONSTANT, 0, 0, 1};
    struct sgx535_vertex_instruction in[3 * DWORDS + 1];
    struct sgx535_vertex_code c;
    struct machine m = {.cb0 = cb0, .cb0_va = 0x12345004u, .cb0_words = 1 + WORDS + 3};
    for (uint32_t i = 0; i < WORDS + 3; i++)
        cb0[1 + i] = 0x3f800000u + i;
    put_bits(m.sa, m.cb0_va);
    put_bits(m.sa + 1, WORDS - 1);
    for (unsigned pass = 0; pass < 2; pass++) {
        uint32_t index[DWORDS];
        for (unsigned k = 0; k < DWORDS; k++) {
            const struct sgx535_vertex_source at = {SGX535_VERTEX_VALUE, 0, 0, (uint16_t)(3u * k)},
                                              quad = {SGX535_VERTEX_VALUE, 0, 0,
                                                      (uint16_t)(3u * k + 1u)};
            index[k] = pass && k == 2u ? 40000u : MEMORY + (word[k] & ~3u);
            in[3u * k] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_INDEX, .output = -1, .target = (uint16_t)index[k]};
            in[3u * k + 1u] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_LOAD4, .output = -1, .source = {at, mask}};
            in[3u * k + 2u] =
                (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_LOAD_LANE,
                                                   .output = (int8_t)k,
                                                   .source = {quad},
                                                   .condition = (uint8_t)(word[k] & 3u)};
        }
        CHECK(sgx535_vertex_encode(in, 3 * DWORDS, DWORDS, &c) == SGX535_VERTEX_OK);
        /* each dword: a limm, the fetch's five words and the lane's move */
        CHECK(c.instruction_count == DWORDS * 7u + 1u);
        for (unsigned k = 0; k < DWORDS; k++)
            CHECK((c.words[2u * (7u * k) + 1u] & ~0x0083f1f1u) == 0xfc200000u);
        run(&c, &m);
        for (unsigned k = 0; k < DWORDS; k++)
            CHECK(bits_of(m.o + k) == cb0[1u + (index[k] & (WORDS - 1u)) + (word[k] & 3u)]);
        CHECK(pass || bits_of(m.o + 2) == 0x3f800000u + MEMORY + 16383u);
    }
    /* INDEX defines a value and reads nothing: a source, a register or an output on it is
     * refused. The cases are one more INDEX nothing reads, so that no other rule (a value
     * read by LOAD4 must define one, an output is written once) is what refuses them. */
    in[3 * DWORDS] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_INDEX, .output = -1, .target = 7};
    CHECK(sgx535_vertex_encode(in, 3 * DWORDS + 1u, DWORDS, &c) == SGX535_VERTEX_OK);
    in[3 * DWORDS].source[0] = mask;
    CHECK(sgx535_vertex_encode(in, 3 * DWORDS + 1u, DWORDS, &c) == SGX535_VERTEX_INVALID);
    in[3 * DWORDS].source[0] = (struct sgx535_vertex_source){0};
    in[3 * DWORDS].reg = 1;
    CHECK(sgx535_vertex_encode(in, 3 * DWORDS + 1u, DWORDS, &c) == SGX535_VERTEX_INVALID);
    in[3 * DWORDS].reg = 0;
    in[3 * DWORDS].output = DWORDS;
    CHECK(sgx535_vertex_encode(in, 3 * DWORDS + 1u, DWORDS + 1u, &c) == SGX535_VERTEX_INVALID);
}

/* ---- Local memory: LOCAL_AREA, LOCAL_INDEX, LOCAL_LOAD and LOCAL_STORE ----
 *
 * One scratch area holds a block of the program's stride for each instance of both USE
 * pipes: the model puts instance I of pipe P in block 64 P + I. The SA registers: 1 the
 * area's address, 2 the index mask, 3 to 6 the byte offsets of an access's components 0 to
 * 3 (the stride in their high half), 7 two, 8 one, 9 four, 10 zero, 11 to 14 the offsets of
 * the next vec4's components (16 bytes on). */
enum {
    LOCAL_VA = 0x30000000u,
    LOCAL_BLOCKS = 128,
    LOCAL_ROUND_STRIDE = 32,
    LOCAL_LOOP_STRIDE = 16
};
#define LSA(n) {SGX535_VERTEX_CONSTANT, 0, 0, n}
#define LPA(n) {SGX535_VERTEX_ATTRIBUTE, 0, 0, n}
#define LV(n) {SGX535_VERTEX_VALUE, 0, 0, n}
#define LR(n) {SGX535_VERTEX_REGISTER, 0, 0, n}
static uint32_t local_memory[LOCAL_BLOCKS * LOCAL_ROUND_STRIDE / 4];
static struct machine local_machine(uint32_t stride, uint32_t mask)
{
    struct machine m = {.local = local_memory,
                        .local_va = LOCAL_VA,
                        .local_words = sizeof(local_memory) / sizeof(*local_memory)};
    put_bits(m.sa + 1, LOCAL_VA);
    put_bits(m.sa + 2, mask);
    for (unsigned c = 0; c < 4; c++)
        put_bits(m.sa + 3 + c, stride << 16 | 4u * c);
    for (unsigned c = 0; c < 4; c++)
        put_bits(m.sa + 11 + c, stride << 16 | (16u + 4u * c));
    m.sa[7] = 2.0f;
    m.sa[8] = 1.0f;
    m.sa[9] = 4.0f;
    return m;
}
/* A vec4 stored at the index in pa4 (the data of pa0 to pa2 and pa3 doubled by a MAD) and
 * loaded back, reversed to the outputs. */
static const struct sgx535_vertex_instruction round_trip[] = {
    {.opcode = SGX535_VERTEX_LOCAL_AREA,
     .output = -1,
     .source = {LSA(1)},
     .target = LOCAL_ROUND_STRIDE},
    {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LSA(2)}},
    {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(3), LPA(0)}},
    {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(4), LPA(1)}},
    {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(5), LPA(2)}},
    {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {LPA(3), LSA(7), LSA(10)}},
    {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(6), LV(5)}},
    {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LSA(3)}},
    {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LSA(4)}},
    {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LSA(5)}},
    {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LSA(6)}},
    {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LV(10)}},
    {.opcode = SGX535_VERTEX_MOV, .output = 1, .source = {LV(9)}},
    {.opcode = SGX535_VERTEX_MOV, .output = 2, .source = {LV(8)}},
    {.opcode = SGX535_VERTEX_MOV, .output = 3, .source = {LV(7)}},
};
#define ROUND_TRIP_COUNT (sizeof(round_trip) / sizeof(*round_trip))
/* round_trip's words and their text. */
static const struct {
    uint32_t low, high;
} round_trip_words[] = {
    {0x00200800, 0xfca00000}, /* mov.skipinv r1, #0x00000800 */
    {0x60402881, 0x50a30000}, /* and.skipinv r2, g17, #0x00000001 */
    {0x30004101, 0xa8800080}, /* imae.skipinv.u r0, r1.low, r2.low, sa1, u32 */
    {0xa0200200, 0x40811ccc}, /* pcku16f32.skipinv r1.bytemask0011, pa4.0, #0.0, nearest */
    {0x30200082, 0x50a00000}, /* and.skipinv r1, r1, sa2 */
    {0xa0600000, 0x28a10000}, /* mov.skipinv r3, pa0 */
    {0xb0404203, 0xa8820080}, /* imae.skipinv.u r2, r1.low, #4.low, sa3, u32 */
    {0x00000103, 0xf0a00400}, /* stld.skipinv [r0,+r2], r3 */
    {0xa0600080, 0x28a10000}, /* mov.skipinv r3, pa1 */
    {0xb0404204, 0xa8820080}, /* imae.skipinv.u r2, r1.low, #4.low, sa4, u32 */
    {0x00000103, 0xf0a00400}, /* stld.skipinv [r0,+r2], r3 */
    {0xa0600100, 0x28a10000}, /* mov.skipinv r3, pa2 */
    {0xb0404205, 0xa8820080}, /* imae.skipinv.u r2, r1.low, #4.low, sa5, u32 */
    {0x00000103, 0xf0a00400}, /* stld.skipinv [r0,+r2], r3 */
    {0xf040c38a, 0x00a00004}, /* fmad.skipinv r2, pa3, sa7, sa10 */
    {0xb0604206, 0xa8820080}, /* imae.skipinv.u r3, r1.low, #4.low, sa6, u32 */
    {0x00000182, 0xf0a00400}, /* stld.skipinv [r0,+r3], r2 */
    {0x00000000, 0xf8200000}, /* idf drc0, bif */
    {0x00000000, 0xf9200000}, /* wdf drc0 */
    {0xb0404203, 0xa8820080}, /* imae.skipinv.u r2, r1.low, #4.low, sa3, u32 */
    {0x20600100, 0xe8a90400}, /* ldld.skipinv.bpcache r3, [r0,+r2], drc0 */
    {0xb0404204, 0xa8820080}, /* imae.skipinv.u r2, r1.low, #4.low, sa4, u32 */
    {0x20800100, 0xe8a90400}, /* ldld.skipinv.bpcache r4, [r0,+r2], drc0 */
    {0xb0404205, 0xa8820080}, /* imae.skipinv.u r2, r1.low, #4.low, sa5, u32 */
    {0x20a00100, 0xe8a90400}, /* ldld.skipinv.bpcache r5, [r0,+r2], drc0 */
    {0xb0404206, 0xa8820080}, /* imae.skipinv.u r2, r1.low, #4.low, sa6, u32 */
    {0x20200100, 0xe8a90400}, /* ldld.skipinv.bpcache r1, [r0,+r2], drc0 */
    {0x00000000, 0xf9200000}, /* wdf drc0 */
    {0x20000080, 0x28a10001}, /* mov.skipinv o0, r1 */
    {0x20200280, 0x28a10001}, /* mov.skipinv o1, r5 */
    {0x20400200, 0x28a10001}, /* mov.skipinv o2, r4 */
    {0x20600180, 0x28a10001}, /* mov.skipinv o3, r3 */
    {0x00000000, 0xf8200000}, /* idf drc0, bif */
    {0x00000000, 0xf9200000}, /* wdf drc0 */
    {0xa0200000, 0xfb275000}, /* emitvtx.end.freep #0 (incp), #0 */
};
#define ROUND_TRIP_WORDS (sizeof(round_trip_words) / sizeof(*round_trip_words))

static void test_local_round_trip(void)
{
    static const unsigned instance[] = {0, 1, 32, 63};
    static uint32_t expect[sizeof(local_memory) / sizeof(*local_memory)];
    struct sgx535_vertex_code c;
    struct machine m = local_machine(LOCAL_ROUND_STRIDE, 7);
    unsigned runs = 0;
    CHECK(sgx535_vertex_encode(round_trip, ROUND_TRIP_COUNT, 4, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == ROUND_TRIP_WORDS && c.temps == 6 && !c.loop_instructions);
    /* four stld, four ldld, two idf and three wdf wait */
    CHECK(c.weight == ROUND_TRIP_WORDS + 2u * 13u && !c.loop_weight);
    for (unsigned k = 0; k < ROUND_TRIP_WORDS; k++)
        CHECK(c.words[2u * k] == round_trip_words[k].low &&
              c.words[2u * k + 1u] == round_trip_words[k].high);
    for (unsigned k = 0; k < sizeof(expect) / sizeof(*expect); k++)
        local_memory[k] = expect[k] = 0xa5a50000u + k;
    for (unsigned pipe = 0; pipe < 2; pipe++)
        for (unsigned n = 0; n < sizeof(instance) / sizeof(*instance); n++) {
            const float pa[5] = {1.5f + (float)runs, -2.25f * (float)(runs + 1u),
                                 3.0f + (float)runs, 0.125f * (float)(runs + 1u),
                                 n % 3u == 2u ? 12.0f : 4.0f * (float)(n % 3u)};
            const uint32_t at =
                (64u * pipe + instance[n]) * (LOCAL_ROUND_STRIDE / 4u) + ((uint32_t)pa[4] & 7u);
            const float stored[4] = {pa[0], pa[1], pa[2], 2.0f * pa[3]};
            memcpy(m.pa, pa, sizeof(pa));
            m.pipe = pipe;
            m.instance = instance[n];
            run(&c, &m);
            CHECK(!m.error);
            for (unsigned k = 0; k < 4; k++) {
                CHECK(bits_of(m.o + k) == bits_of(stored + 3 - k));
                expect[at + k] = bits_of(stored + k);
            }
            runs++;
        }
    CHECK(runs == 8 && !memcmp(local_memory, expect, sizeof(expect)));
}

/* C without COUNT instructions from AT. */
static struct sgx535_vertex_code without(const struct sgx535_vertex_code *c, unsigned at,
                                         unsigned count)
{
    struct sgx535_vertex_code r = *c;
    CHECK(at + count < c->instruction_count);
    memmove(r.words + 2u * at, r.words + 2u * (at + count),
            sizeof(*r.words) * 2u * (c->instruction_count - at - count));
    r.instruction_count -= count;
    return r;
}
/* The Nth instruction whose second word is HIGH. */
static unsigned nth_high(const struct sgx535_vertex_code *c, uint32_t high, unsigned n)
{
    for (unsigned i = 0; i < c->instruction_count; i++)
        if (c->words[2u * i + 1u] == high && !c->words[2u * i] && !n--)
            return i;
    CHECK(!"instruction");
    return 0;
}
/* The fences are what makes the stores visible to the loads and the end of the task: code
 * without one is stopped by the model, and the errors name the rule. */
static void test_local_fences(void)
{
    enum { IDF = 0, WDF = 1 };
    static const uint32_t high[] = {0xf8200000u, 0xf9200000u};
    static const struct sgx535_vertex_instruction store_only[] = {
        {.opcode = SGX535_VERTEX_LOCAL_AREA,
         .output = -1,
         .source = {LSA(1)},
         .target = LOCAL_LOOP_STRIDE},
        {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LSA(2)}},
        {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(3), LPA(0)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LPA(0)}},
    };
    static const struct sgx535_vertex_instruction tail_load[] = {
        {.opcode = SGX535_VERTEX_LOCAL_AREA,
         .output = -1,
         .source = {LSA(1)},
         .target = LOCAL_LOOP_STRIDE},
        {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LSA(2)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LPA(0)}},
        {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LSA(3)}},
    };
    struct sgx535_vertex_code c, bad;
    struct machine m = local_machine(LOCAL_ROUND_STRIDE, 7);
    m.tolerate = true;
    m.pa[0] = 1.0f;
    m.pa[3] = 3.0f;
    /* round_trip: the stores, idf and wdf, the loads, a wdf after the group */
    CHECK(sgx535_vertex_encode(round_trip, ROUND_TRIP_COUNT, 4, &c) == SGX535_VERTEX_OK);
    run(&c, &m);
    CHECK(!m.error && m.o[0] == 6.0f);
    bad = without(&c, nth_high(&c, high[IDF], 0), 1);
    run(&bad, &m);
    CHECK(m.error && strstr(m.error, "load while a local store is not fenced"));
    bad = without(&c, nth_high(&c, high[WDF], 0), 1); /* idf alone does not complete */
    run(&bad, &m);
    CHECK(m.error && strstr(m.error, "load while a local store is not fenced"));
    bad = without(&c, nth_high(&c, high[WDF], 1), 1); /* the group's wait */
    run(&bad, &m);
    CHECK(m.error && strstr(m.error, "load is not waited for"));
    /* a load last of all: its group ends with the wait, with no store to fence */
    CHECK(sgx535_vertex_encode(tail_load, 4, 1, &c) == SGX535_VERTEX_OK);
    m = local_machine(LOCAL_LOOP_STRIDE, 3);
    m.tolerate = true;
    run(&c, &m);
    CHECK(!m.error && nth_high(&c, high[WDF], 0) + 2u == c.instruction_count);
    /* the exit fence: after the last store, before the end of the task */
    CHECK(sgx535_vertex_encode(store_only, 4, 1, &c) == SGX535_VERTEX_OK);
    m = local_machine(LOCAL_LOOP_STRIDE, 3);
    m.tolerate = true;
    run(&c, &m);
    CHECK(!m.error);
    CHECK(nth_high(&c, high[WDF], 0) == nth_high(&c, high[IDF], 0) + 1u &&
          nth_high(&c, high[WDF], 0) + 2u == c.instruction_count);
    bad = without(&c, nth_high(&c, high[IDF], 0), 2);
    run(&bad, &m);
    CHECK(m.error && strstr(m.error, "ends with a local store not fenced"));
    bad = without(&c, nth_high(&c, high[IDF], 0), 1);
    run(&bad, &m);
    CHECK(m.error && strstr(m.error, "ends with a local store not fenced"));
    bad = without(&c, nth_high(&c, high[WDF], 0), 1);
    run(&bad, &m);
    CHECK(m.error && strstr(m.error, "ends with a local store not fenced"));
}

/* The model refuses an access outside the scratch memory: the last block's last dword is the
 * memory's last, and one dword less takes it out. */
static void test_local_area_bounds(void)
{
    struct sgx535_vertex_code c;
    struct machine m = local_machine(LOCAL_ROUND_STRIDE, 7);
    m.tolerate = true;
    CHECK(sgx535_vertex_encode(round_trip, ROUND_TRIP_COUNT, 4, &c) == SGX535_VERTEX_OK);
    m.pipe = 1;
    m.instance = 63; /* the last block */
    m.pa[4] = 4.0f;
    run(&c, &m);
    CHECK(!m.error);
    m.local_words -= 1; /* component 3 of the vec4 at index 4 is the block's dword 7 */
    run(&c, &m);
    CHECK(m.error && strstr(m.error, "outside the area"));
}

/* A loop whose load follows the store of the iteration before it: the back edge carries the
 * store, so the target is fenced although nothing before the loop stores. Each instance
 * sums and doubles its own four dwords. */
static const struct sgx535_vertex_instruction local_loop[] = {
    {.opcode = SGX535_VERTEX_LOCAL_AREA,
     .output = -1,
     .source = {LSA(1)},
     .target = LOCAL_LOOP_STRIDE},
    {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {LSA(10)}, .reg = 1, .uniform = 1},
    {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {LSA(10)}, .reg = 2, .uniform = 1},
    /* TOP */
    {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LR(0), LSA(2)}},
    {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(3), LSA(3)}},
    {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {LV(4), LSA(8), LR(1)}, .reg = 2},
    {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {LV(4), LSA(7), LSA(10)}},
    {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(3), LSA(3), LV(6)}},
    {.opcode = SGX535_VERTEX_MAD,
     .output = -1,
     .source = {LR(0), LSA(8), LSA(8)},
     .reg = 1,
     .uniform = 1},
    {.opcode = SGX535_VERTEX_TEST,
     .output = -1,
     .source = {LR(0), LSA(9)},
     .condition = SGX535_VERTEX_GE,
     .uniform = 1},
    {.opcode = SGX535_VERTEX_BR,
     .output = -1,
     .condition = SGX535_VERTEX_UNLESS_P0,
     .target = 3,
     .uniform = 1},
    {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LR(1)}},
};
static void test_local_loop(void)
{
    static const unsigned instance[][2] = {{0, 0}, {1, 5}, {0, 63}, {1, 0}};
    static uint32_t expect[sizeof(local_memory) / sizeof(*local_memory)];
    struct sgx535_vertex_code c;
    struct machine m = local_machine(LOCAL_LOOP_STRIDE, 3);
    CHECK(sgx535_vertex_encode(local_loop, sizeof(local_loop) / sizeof(*local_loop), 1, &c) ==
          SGX535_VERTEX_OK);
    /* the index (2), the load with the fence at the target and its wait (5), two multiply-adds,
     * the store (2), the counter, the test and the branch */
    CHECK(c.loop_instructions == 14u);
    /* five of them wait: idf, wdf, ldld, wdf and stld */
    CHECK(c.loop_weight == 14u + 2u * 5u);
    for (unsigned k = 0; k < sizeof(expect) / sizeof(*expect); k++)
        local_memory[k] = expect[k] = 0xa5a50000u + k;
    for (unsigned n = 0; n < sizeof(instance) / sizeof(*instance); n++) {
        const unsigned block = 64u * instance[n][0] + instance[n][1];
        float sum = 0.0f;
        for (unsigned k = 0; k < LOCAL_LOOP_STRIDE / 4u; k++) {
            const float v = (float)(100u * block + k + 1u), doubled = 2.0f * v;
            memcpy(&local_memory[block * (LOCAL_LOOP_STRIDE / 4u) + k], &v, sizeof(v));
            memcpy(&expect[block * (LOCAL_LOOP_STRIDE / 4u) + k], &doubled, sizeof(doubled));
            sum += v;
        }
        m.pipe = instance[n][0];
        m.instance = instance[n][1];
        run(&c, &m);
        CHECK(m.o[0] == sum);
    }
    CHECK(!memcmp(local_memory, expect, sizeof(expect)));
}

/* A load whose successor is the target of a branch ends its group there: the fence at the
 * target must not find a load in flight. The first load sees the store before it, the
 * target's load a store a back edge could carry. */
static void test_local_target_group(void)
{
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_LOCAL_AREA,
         .output = -1,
         .source = {LSA(1)},
         .target = LOCAL_LOOP_STRIDE},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {LSA(10)}, .reg = 1, .uniform = 1},
        {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LSA(10), LSA(2)}},
        {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(2), LSA(3), LPA(0)}},
        {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(2), LSA(3)}},
        /* TOP */
        {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(2), LSA(4)}},
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .source = {LR(0), LSA(8), LSA(8)},
         .reg = 1,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {LR(0), LSA(7)},
         .condition = SGX535_VERTEX_GE,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_BR,
         .output = -1,
         .condition = SGX535_VERTEX_UNLESS_P0,
         .target = 5,
         .uniform = 1},
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LV(4)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 1, .source = {LV(5)}},
    };
    struct sgx535_vertex_code c;
    struct machine m = local_machine(LOCAL_LOOP_STRIDE, 3);
    CHECK(sgx535_vertex_encode(in, sizeof(in) / sizeof(*in), 2, &c) == SGX535_VERTEX_OK);
    for (unsigned k = 0; k < sizeof(local_memory) / sizeof(*local_memory); k++)
        local_memory[k] = 0xa5a50000u + k;
    m.pa[0] = 6.5f;
    m.pipe = 1;
    m.instance = 2;
    run(&c, &m);
    CHECK(m.o[0] == 6.5f && bits_of(m.o + 1) == 0xa5a50000u + (64u + 2u) * 4u + 1u);
}

/* A wdf waits for at most four loads (the encoder's choice, docs/re/register.md HW-SHADER-H002;
 * more in flight is untested): the model stops a fifth load issued before the wait, so the eight
 * constant-address loads of out = a[0] + a[1] take two waits, four take one, five two. The
 * model completes a load only at its wdf, so a missing wait reads a poisoned register. */
static void test_local_load_groups(void)
{
#define LOAD(sa)                                                                                   \
    {                                                                                              \
        .opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LSA(sa)}               \
    }
#define SUM(c)                                                                                     \
    {                                                                                              \
        .opcode = SGX535_VERTEX_MAD, .output = c, .source = {LV(2 + c), LSA(8), LV(6 + c)}         \
    }
#define HEAD                                                                                       \
    {.opcode = SGX535_VERTEX_LOCAL_AREA, .output = -1, .source = {LSA(1)}, .target = 32},          \
    {                                                                                              \
        .opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LSA(2)}              \
    }
    static const struct sgx535_vertex_instruction sum8[] = {
        HEAD,     LOAD(3),  LOAD(4), LOAD(5), LOAD(6), LOAD(11), LOAD(12),
        LOAD(13), LOAD(14), SUM(0),  SUM(1),  SUM(2),  SUM(3)};
    static const struct sgx535_vertex_instruction load5[] = {
        HEAD,
        LOAD(3),
        LOAD(4),
        LOAD(5),
        LOAD(6),
        LOAD(11),
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LV(2)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 1, .source = {LV(3)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 2, .source = {LV(4)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 3, .source = {LV(5)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 4, .source = {LV(6)}}};
    static const struct sgx535_vertex_instruction load4[] = {
        HEAD,
        LOAD(3),
        LOAD(4),
        LOAD(5),
        LOAD(6),
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LV(2)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 1, .source = {LV(3)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 2, .source = {LV(4)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 3, .source = {LV(5)}}};
    /* nine: groups of four, four and one (the third alone gets the wait of its end) */
    static const struct sgx535_vertex_instruction load9[] = {
        HEAD,
        LOAD(3),
        LOAD(4),
        LOAD(5),
        LOAD(6),
        LOAD(11),
        LOAD(12),
        LOAD(13),
        LOAD(14),
        LOAD(3),
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LV(2)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 1, .source = {LV(3)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 2, .source = {LV(4)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 3, .source = {LV(5)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 4, .source = {LV(6)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 5, .source = {LV(7)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 6, .source = {LV(8)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 7, .source = {LV(9)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 8, .source = {LV(10)}}};
    static const struct {
        const struct sgx535_vertex_instruction *in;
        unsigned count, outputs, waits;
        unsigned at[9]; /* the dword of the instance's area each output holds (none: the sums) */
    } program[] = {{sum8, sizeof(sum8) / sizeof(*sum8), 4, 2, {0}},
                   {load5, sizeof(load5) / sizeof(*load5), 5, 2, {0, 1, 2, 3, 4}},
                   {load4, sizeof(load4) / sizeof(*load4), 4, 1, {0, 1, 2, 3}},
                   {load9, sizeof(load9) / sizeof(*load9), 9, 3, {0, 1, 2, 3, 4, 5, 6, 7, 0}}};
    static const unsigned where[][2] = {{0, 0}, {1, 5}, {0, 63}};
    struct machine m = local_machine(32, 0);
#undef LOAD
#undef SUM
#undef HEAD
    for (unsigned p = 0; p < sizeof(program) / sizeof(*program); p++) {
        struct sgx535_vertex_code c;
        unsigned waits = 0;
        CHECK(sgx535_vertex_encode(program[p].in, program[p].count, program[p].outputs, &c) ==
              SGX535_VERTEX_OK);
        for (unsigned i = 0; i < c.instruction_count; i++)
            waits += c.words[2u * i + 1u] == 0xf9200000u;
        CHECK(waits == program[p].waits);
        for (unsigned n = 0; n < sizeof(where) / sizeof(*where); n++) {
            const unsigned block = 64u * where[n][0] + where[n][1];
            for (unsigned k = 0; k < sizeof(local_memory) / sizeof(*local_memory); k++) {
                const float v = 0.25f * (float)(k + 1u);
                memcpy(&local_memory[k], &v, sizeof(v));
            }
            m.pipe = where[n][0];
            m.instance = where[n][1];
            run(&c, &m);
            CHECK(!m.error);
            for (unsigned k = 0; k < program[p].outputs; k++) {
                const float a = 0.25f * (float)(block * 8u + k + 1u),
                            b = 0.25f * (float)(block * 8u + 4u + k + 1u),
                            held = 0.25f * (float)(block * 8u + program[p].at[k] + 1u);
                CHECK(m.o[k] == (p == 0 ? a + b : held));
            }
        }
    }
}

/* Programs the encoder refuses. A stride past the limit is out of range (the pipe prologue
 * scales it by 64 into half an integer multiply); the rest break the IR's rules, one edit each
 * to the working round trip. */
static void test_local_refusals(void)
{
    struct sgx535_vertex_instruction in[ROUND_TRIP_COUNT + 1];
    struct sgx535_vertex_code c;
    const struct {
        unsigned at;
        struct sgx535_vertex_instruction x;
    } edit[] = {
        {0, {.opcode = SGX535_VERTEX_LOCAL_AREA, .output = -1, .source = {LPA(1)}, .target = 32}},
        {0, {.opcode = SGX535_VERTEX_LOCAL_AREA, .output = -1, .source = {LSA(0)}, .target = 32}},
        {0, {.opcode = SGX535_VERTEX_LOCAL_AREA, .output = -1, .source = {LSA(1)}, .target = 0}},
        {0, {.opcode = SGX535_VERTEX_LOCAL_AREA, .output = -1, .source = {LSA(1)}, .target = 18}},
        {0,
         {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {LSA(10)}, .reg = 1}}, /* no area */
        {1, {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LSA(0)}}},
        {1, {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LPA(1)}}},
        {1,
         {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LSA(2)}, .reg = 1}},
        {1,
         {.opcode = SGX535_VERTEX_LOCAL_INDEX,
          .output = -1,
          .source = {LPA(4), LSA(2)},
          .target = 1}},
        {1,
         {.opcode = SGX535_VERTEX_LOCAL_INDEX,
          .output = -1,
          .source = {{SGX535_VERTEX_ATTRIBUTE, 1, 0, 4}, LSA(2)}}},
        {2, {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(3), LV(1)}}},
        {2,
         {.opcode = SGX535_VERTEX_LOCAL_STORE,
          .output = -1,
          .source = {LV(1), LSA(3), {SGX535_VERTEX_ATTRIBUTE, 1, 0, 0}}}},
        {2, {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LPA(3), LPA(0)}}},
        {2,
         {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LPA(4), LSA(3), LPA(0)}}},
        {2,
         {.opcode = SGX535_VERTEX_LOCAL_STORE,
          .output = -1,
          .source = {LV(1), LSA(3), LPA(0)},
          .reg = 1}},
        {2,
         {.opcode = SGX535_VERTEX_LOCAL_STORE,
          .output = -1,
          .source = {LV(1), LSA(3), LPA(0)},
          .condition = 1}},
        {7, {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(5), LSA(3)}}},
        {7, {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LPA(4), LSA(3)}}},
        {7, {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LPA(3)}}},
        {7,
         {.opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LSA(3)}, .reg = 2}},
        {7,
         {.opcode = SGX535_VERTEX_LOCAL_LOAD,
          .output = -1,
          .source = {LV(1), LSA(3)},
          .target = 3}},
        {7,
         {.opcode = SGX535_VERTEX_LOCAL_LOAD,
          .output = -1,
          .source = {{SGX535_VERTEX_VALUE, 0, 1, 1}, LSA(3)}}},
        {11, {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LV(1)}}}, /* the index as data */
        {11, {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LV(0)}}}, /* the area as data */
        {5, {.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {LPA(3), LV(1), LSA(10)}}},
        {5,
         {.opcode = SGX535_VERTEX_LOCAL_STORE + 1,
          .output = -1,
          .source = {LPA(3), LSA(7), LSA(10)}}},
    };
    memcpy(in, round_trip, sizeof(round_trip));
    for (unsigned k = 0; k < sizeof(edit) / sizeof(*edit); k++) {
        memcpy(in, round_trip, sizeof(round_trip));
        in[edit[k].at] = edit[k].x;
        CHECK(sgx535_vertex_encode(in, ROUND_TRIP_COUNT, 4, &c) == SGX535_VERTEX_INVALID);
    }
    /* a local op writes no output (a load would land in the wrong bank): output 4 is free */
    for (unsigned at = 0; at < ROUND_TRIP_COUNT; at++) {
        if (round_trip[at].opcode == SGX535_VERTEX_MOV ||
            round_trip[at].opcode == SGX535_VERTEX_MAD)
            continue;
        memcpy(in, round_trip, sizeof(round_trip));
        in[at].output = 4;
        CHECK(sgx535_vertex_encode(in, ROUND_TRIP_COUNT, 5, &c) == SGX535_VERTEX_INVALID);
    }
    /* a second area, anywhere */
    memcpy(in, round_trip, sizeof(round_trip));
    in[ROUND_TRIP_COUNT] = round_trip[0];
    CHECK(sgx535_vertex_encode(in, ROUND_TRIP_COUNT + 1u, 4, &c) == SGX535_VERTEX_INVALID);
    /* the stride: 1020 is the largest, 1024 and the next multiple of four are out of range */
    for (unsigned stride = 1016; stride <= 1028; stride += 4) {
        memcpy(in, round_trip, sizeof(round_trip));
        in[0].target = (uint16_t)stride;
        CHECK(sgx535_vertex_encode(in, ROUND_TRIP_COUNT, 4, &c) ==
              (stride <= SGX535_VERTEX_LOCAL_MAX_STRIDE ? SGX535_VERTEX_OK : SGX535_VERTEX_RANGE));
    }
    memcpy(in, round_trip, sizeof(round_trip));
    in[0].target = 1021; /* past the limit and not a multiple: the range first */
    CHECK(sgx535_vertex_encode(in, ROUND_TRIP_COUNT, 4, &c) == SGX535_VERTEX_RANGE);
}

/* A branch to the end lands on the exit fence, so the store before it is made visible
 * whichever way the task goes: stored once on the early exit, three times when not. */
static void test_local_early_exit(void)
{
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_LOCAL_AREA,
         .output = -1,
         .source = {LSA(1)},
         .target = LOCAL_LOOP_STRIDE},
        {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LSA(2)}},
        {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(3), LPA(0)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LPA(0)}},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {LPA(1), LSA(10)},
         .condition = SGX535_VERTEX_GE},
        {.opcode = SGX535_VERTEX_BR, .output = -1, .condition = SGX535_VERTEX_IF_P0, .target = 8},
        {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(4), LPA(2)}},
        {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(5), LPA(3)}},
    };
    struct sgx535_vertex_code c;
    struct machine m = local_machine(LOCAL_LOOP_STRIDE, 3);
    CHECK(sgx535_vertex_encode(in, sizeof(in) / sizeof(*in), 1, &c) == SGX535_VERTEX_OK);
    for (unsigned early = 0; early < 2; early++) {
        const uint32_t block = 64u + 7u, at = block * (LOCAL_LOOP_STRIDE / 4u);
        const float data[4] = {1.5f, early ? 1.0f : -1.0f, 2.5f, 3.5f};
        for (unsigned k = 0; k < sizeof(local_memory) / sizeof(*local_memory); k++)
            local_memory[k] = 0xa5a50000u + k;
        memcpy(m.pa, data, sizeof(data));
        m.pa[4] = 0.0f;
        m.pipe = 1;
        m.instance = 7;
        run(&c, &m);
        CHECK(m.o[0] == 1.5f && bits_of(&data[0]) == local_memory[at]);
        CHECK(early ? local_memory[at + 1] == 0xa5a50000u + at + 1u &&
                          local_memory[at + 2] == 0xa5a50000u + at + 2u
                    : bits_of(&data[2]) == local_memory[at + 1] &&
                          bits_of(&data[3]) == local_memory[at + 2]);
    }
}

/* The temporaries: the registers come first, then the area's base, which stays; an access
 * takes the index, its offset and, for data not in a temporary, a copy. With the registers up
 * to 44 of 48 that is the whole of them; one more is out of range. */
static void test_local_temps(void)
{
    struct sgx535_vertex_code c;
    for (unsigned registers = 43; registers <= 45; registers++) {
        const struct sgx535_vertex_instruction in[] = {
            {.opcode = SGX535_VERTEX_MOV,
             .output = -1,
             .source = {LSA(10)},
             .reg = (uint8_t)registers},
            {.opcode = SGX535_VERTEX_LOCAL_AREA,
             .output = -1,
             .source = {LSA(1)},
             .target = LOCAL_LOOP_STRIDE},
            {.opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LSA(2)}},
            {.opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(2), LSA(3), LPA(0)}},
            {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {LPA(0)}},
        };
        CHECK(sgx535_vertex_encode(in, 5, 1, &c) ==
              (registers <= 44 ? SGX535_VERTEX_OK : SGX535_VERTEX_RANGE));
        CHECK(registers > 44 || c.temps == registers + 4u);
    }
}

/* UNIFORM strips .skipinv from a data instruction; a local access keeps it (the lanes of a
 * task share one set of memory instructions, and a store is not computed alike by all). */
static void test_local_uniform(void)
{
    struct sgx535_vertex_instruction in[ROUND_TRIP_COUNT];
    struct sgx535_vertex_code plain, uniform;
    CHECK(sgx535_vertex_encode(round_trip, ROUND_TRIP_COUNT, 4, &plain) == SGX535_VERTEX_OK);
    memcpy(in, round_trip, sizeof(round_trip));
    for (unsigned k = 1; k < ROUND_TRIP_COUNT; k++)
        in[k].uniform = in[k].opcode == SGX535_VERTEX_LOCAL_INDEX ||
                        in[k].opcode == SGX535_VERTEX_LOCAL_LOAD ||
                        in[k].opcode == SGX535_VERTEX_LOCAL_STORE;
    CHECK(sgx535_vertex_encode(in, ROUND_TRIP_COUNT, 4, &uniform) == SGX535_VERTEX_OK);
    CHECK(!memcmp(&plain, &uniform, sgx535_vertex_code_bytes(&plain)));
    in[5].uniform = 1; /* the MAD loses it: the one word that differs */
    CHECK(sgx535_vertex_encode(in, ROUND_TRIP_COUNT, 4, &uniform) == SGX535_VERTEX_OK);
    CHECK(uniform.words[29] == (plain.words[29] & ~UINT32_C(0x00800000)));
    uniform.words[29] = plain.words[29];
    CHECK(!memcmp(&plain, &uniform, sgx535_vertex_code_bytes(&plain)));
}

/* Through the link: a store nothing reads stays (its effect is the program's), a load
 * nothing reads goes with its fence, and the unpacks the link prepends do not move the area's
 * declaration out of place. */
static void test_local_link(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c;
    struct machine m = local_machine(LOCAL_LOOP_STRIDE, 3);
    uint8_t layout[SGX535_VERTEX_INPUTS];
    unsigned loads = 0, stores = 0;
    memset(layout, 4, sizeof(layout));
    p.has_position = true;
    p.zero = 10;
    p.one = 8;
    p.constant_count = 11;
    p.input_count = 2;
    p.input_components[0] = p.input_components[1] = 0xf;
    p.instruction[p.count++] =
        (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_LOCAL_AREA,
                                           .output = -1,
                                           .source = {LSA(1)},
                                           .target = LOCAL_LOOP_STRIDE};
    p.instruction[p.count++] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_LOCAL_INDEX, .output = -1, .source = {LPA(4), LSA(2)}};
    p.instruction[p.count++] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(3), LPA(0)}};
    p.instruction[p.count++] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_LOCAL_STORE, .output = -1, .source = {LV(1), LSA(4), LPA(1)}};
    p.instruction[p.count++] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LSA(4)}};
    p.instruction[p.count++] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_LOCAL_LOAD, .output = -1, .source = {LV(1), LSA(5)}}; /* unread */
    p.position[0] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 4};
    p.position[1] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 2};
    p.position[2] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 10};
    p.position[3] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, 8};
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
    for (unsigned i = 0; i < c.instruction_count; i++) {
        const uint32_t high = c.words[2u * i + 1u] & ~UINT32_C(0x00040004);
        loads += high == 0xe8a90400u;
        stores += high == 0xf0a00400u;
    }
    CHECK(loads == 1 && stores == 2);
    for (unsigned k = 0; k < sizeof(local_memory) / sizeof(*local_memory); k++)
        local_memory[k] = 0xa5a50000u + k;
    m.pa[0] = 1.25f;
    m.pa[1] = -4.5f;
    m.pa[2] = 7.0f;
    m.pa[4] = 0.0f;
    m.pipe = 1;
    m.instance = 3;
    run(&c, &m);
    CHECK(m.o[0] == -4.5f && m.o[1] == 7.0f && m.o[2] == 0.0f && m.o[3] == 1.0f);
    CHECK(bits_of(&m.pa[0]) == local_memory[(64u + 3u) * (LOCAL_LOOP_STRIDE / 4u)] &&
          bits_of(&m.pa[1]) == local_memory[(64u + 3u) * (LOCAL_LOOP_STRIDE / 4u) + 1u] &&
          local_memory[(64u + 3u) * (LOCAL_LOOP_STRIDE / 4u) + 2u] ==
              0xa5a50000u + (64u + 3u) * (LOCAL_LOOP_STRIDE / 4u) + 2u);
    /* the accesses dead, the declaration costs nothing: four moves and the emit */
    p.count = 1;
    for (unsigned o = 0; o < 4; o++)
        p.position[o] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)o};
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK && c.instruction_count == 5u);
}

static void test_link_scaled(void)
{
    static struct sgx535_vertex_nir_program p = {.has_position = true,
                                                 .input_count = 1,
                                                 .input_components = {15},
                                                 .constant_count = 3,
                                                 .zero = 1,
                                                 .one = 2};
    static struct sgx535_vertex_code c;
    uint8_t layout[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                            4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    static const struct {
        unsigned flags, kind, format;
        uint32_t packed[2];
        float expected[4];
    } cases[] = {
        {0, SGX535_VERTEX_U8, 0, {0x01ff7f80u, 0}, {128, 127, 255, 1}},
        {SGX535_VERTEX_SIGNED, SGX535_VERTEX_S8, 1, {0x01ff7f80u, 0}, {-128, 127, -1, 1}},
        {SGX535_VERTEX_SHORT,
         SGX535_VERTEX_U16,
         3,
         {0xffff8000u, 0x0101c000u},
         {32768, 65535, 49152, 257}},
        {SGX535_VERTEX_SHORT | SGX535_VERTEX_SIGNED,
         SGX535_VERTEX_S16,
         4,
         {0x7fff8000u, 0x0101c000u},
         {-32768, 32767, -16384, 257}},
    };
    for (uint16_t i = 0; i < 4u; i++)
        p.position[i] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, i};
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        bool wide = cases[k].flags & SGX535_VERTEX_SHORT;
        for (unsigned lanes = 1; lanes <= 4u; lanes++) {
            struct machine m = {.sa = {0.0f, 0.0f, 1.0f}};
            memcpy(m.pa, cases[k].packed, sizeof(cases[k].packed));
            layout[0] =
                (uint8_t)(lanes | SGX535_VERTEX_PACKED | SGX535_VERTEX_RAW | cases[k].flags);
            CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
            CHECK(c.instruction_count == 5 && c.temps == 0);
            struct machine model = m;
            struct sgx535_vertex_instruction reference[4];
            for (unsigned i = 0; i < 4u; i++) {
                reference[i] = (struct sgx535_vertex_instruction){
                    .opcode = SGX535_VERTEX_MOV,
                    .output = (int8_t)i,
                    .source = {{SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)(i == 3u ? 2u : 1u)}}};
                if (i < lanes) {
                    reference[i].opcode =
                        SGX535_VERTEX_UNPACK_OP(cases[k].kind, wide ? (i % 2u) * 2u : i);
                    reference[i].source[0] = (struct sgx535_vertex_source){
                        SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(wide ? i / 2u : 0u)};
                    CHECK((c.words[2u * i] & (1u << 18)) == 0u); /* SCALE */
                    CHECK((c.words[2u * i + 1u] >> 9 & 7u) == cases[k].format);
                }
            }
            evaluate(reference, 4, &model);
            run(&c, &m);
            for (unsigned i = 0; i < 4u; i++) {
                CHECK(m.o[i] == (i < lanes ? cases[k].expected[i] : i == 3u ? 1.0f : 0.0f));
                CHECK(m.o[i] == model.o[i]);
            }
        }
    }
    layout[0] = 4u | SGX535_VERTEX_PACKED | SGX535_VERTEX_BGRA | SGX535_VERTEX_SIGNED;
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_INVALID);
    layout[0] = 4u | SGX535_VERTEX_RAW;
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_INVALID);
}

/* Halves through the link's words, at the first, the second and the last input: one unpack for each
 * component that the program reads, no temporary, no SA word of its own. A program of all four
 * components gets every half, one of some of them every 257th dword pair. */
static void test_link_half(void)
{
    static const uint32_t inputs[] = {0, 1, SGX535_VERTEX_INPUTS - 1u}, masks[] = {15, 5, 10, 8};
    static struct sgx535_vertex_code c;
    uint8_t layout[SGX535_VERTEX_INPUTS];
    memset(layout, 4, sizeof(layout));
    for (unsigned k = 0; k < 3u * 4u * 4u; k++) {
        const uint32_t input = inputs[k / 16u], mask = masks[k / 4u % 4u], lanes = k % 4u + 1u;
        static struct sgx535_vertex_nir_program p;
        struct sgx535_vertex_instruction reference[4];
        p = (struct sgx535_vertex_nir_program){.has_position = true,
                                               .input_count = input + 1u,
                                               .constant_count = 3,
                                               .zero = 1,
                                               .one = 2};
        p.input_components[input] = (uint8_t)mask;
        layout[input] = (uint8_t)(SGX535_VERTEX_HALF | lanes);
        for (unsigned i = 0; i < 4u; i++) {
            const bool reads = mask >> i & 1u;
            p.position[i] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0,
                                                          (uint16_t)(i == 3u ? 2u : 1u)};
            reference[i] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MOV, .output = (int8_t)i, .source = {p.position[i]}};
            if (reads)
                p.position[i] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0,
                                                              (uint16_t)(4u * input + i)};
            if (reads && i < lanes) {
                reference[i].opcode = SGX535_VERTEX_UNPACK_F16;
                reference[i].condition = i % 2u;
                reference[i].source[0] = (struct sgx535_vertex_source){
                    SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u * input + i / 2u)};
            }
        }
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
        CHECK(c.instruction_count == 5u && c.temps == 0);
        for (uint32_t h = 0; h < 65536u; h += mask == 15u ? 4u : 4u * 257u) {
            struct machine m = {.sa = {0.0f, 0.0f, 1.0f}};
            put_bits(m.pa + 4u * input, h | (h + 1u) << 16);
            put_bits(m.pa + 4u * input + 1u, (h + 2u) | (h + 3u) << 16);
            struct machine model = m;
            evaluate(reference, 4, &model);
            run(&c, &m);
            CHECK(!memcmp(m.o, model.o, 4u * sizeof(m.o[0])));
            for (unsigned i = 0; i < lanes; i++)
                CHECK(!(mask >> i & 1u) || bits_of(m.o + i) == half_reference(h + i));
        }
        layout[input] = 5u | SGX535_VERTEX_HALF;
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_INVALID);
        layout[input] = 4;
    }
}

/* COUNT elements of LAYOUT, four components each, summed for the position and again for the colour,
 * with a BRANCH ahead whose target reads an element. All components are live between the two sums:
 * one temporary each, more than there are from sixteen elements on. The result has the bits of the
 * same program with F32 elements of the same values. Returns the first of the link's steps. */
static unsigned unpack_pressure(unsigned count, unsigned layout, bool branch)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c, plain, kept;
    uint8_t packed[SGX535_VERTEX_INPUTS], floats[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0, 1},
                                      one = {SGX535_VERTEX_CONSTANT, 0, 0, 2};
    const float k16 = 1.0f / 32767.0f;
    memset(packed, (int)(layout | 4u), sizeof(packed));
    memset(floats, 4, sizeof(floats));
    p = (struct sgx535_vertex_nir_program){.has_position = true,
                                           .input_count = count,
                                           .constant_count = 6,
                                           .zero = 1,
                                           .one = 2,
                                           .snorm8 = 4,
                                           .snorm16 = 5,
                                           .output_count = 1};
    for (unsigned i = 0; i < count; i++)
        p.input_components[i] = 15;
    if (branch) { /* register 0: component 4, or 1 where component 5 is not negative */
        p.instruction[p.count++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = -1, .reg = 1, .source = {one}};
        p.instruction[p.count++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_TEST,
            .output = -1,
            .condition = SGX535_VERTEX_GE,
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 5}, zero}};
        p.instruction[p.count++] =
            (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_BR,
                                               .output = -1,
                                               .condition = SGX535_VERTEX_IF_P0,
                                               .target = 4};
        p.instruction[p.count++] =
            (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MOV,
                                               .output = -1,
                                               .reg = 1,
                                               .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 4}}};
    }
    for (unsigned o = 0; o < 8u; o++) {
        struct sgx535_vertex_source sum =
            branch ? (struct sgx535_vertex_source){SGX535_VERTEX_REGISTER, 0, 0, 0} : zero;
        for (unsigned i = 0; i < count; i++) {
            const struct sgx535_vertex_source v = {SGX535_VERTEX_ATTRIBUTE, 0, 0,
                                                   (uint16_t)(4u * i + o % 4u)};
            p.instruction[p.count] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAD, .output = -1, .source = {v, o < 4u ? one : v, sum}};
            sum = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)p.count++};
        }
        if (o < 4u)
            p.position[o] = sum;
        else
            p.output[0].source[o - 4u] = sum;
    }
    p.output[0].location = color_tc.location;
    p.output[0].written = 15;
    CHECK(link(&p, floats, true, &plain) == SGX535_VERTEX_OK);
    CHECK(link(&p, packed, true, &c) == SGX535_VERTEX_OK && c.temps <= SGX535_VERTEX_TEMPS);
    for (unsigned n = 0; n < 32u; n++) {
        struct machine m = {.sa = {0.0f, 0.0f, 1.0f, 0.5f, 1.0f / 127.0f, k16}}, model = m;
        for (unsigned i = 0; i < 4u * count; i += 2u) {
            uint32_t half[2];
            for (unsigned k = 0; k < 2u; k++) {
                const uint32_t h = half[k] = ((i + k + n) * 2741u & 0x83ffu) | (8u + (i + k) % 9u)
                                                                                   << 10;
                if (layout == SGX535_VERTEX_HALF)
                    put_bits(model.pa + i + k, half_reference(h));
                else
                    model.pa[i + k] = maximum((float)(int16_t)h * k16, -1.0f);
            }
            put_bits(m.pa + 4u * (i / 4u) + i % 4u / 2u, half[0] | half[1] << 16);
        }
        run(&plain, &model);
        run(&c, &m);
        CHECK(!memcmp(m.o, model.o, 8u * sizeof(m.o[0])));
    }
    unsigned step = 0;
    while (step < SGX535_VERTEX_STEPS &&
           sgx535_vertex_nir_link_step(&p, packed, &color_tc, 1, 0, NULL,
                                       (enum sgx535_vertex_step)step, &kept) == SGX535_VERTEX_RANGE)
        step++;
    return step;
}
static void test_link_unpack_again(void)
{
    static const unsigned layouts[] = {
        SGX535_VERTEX_HALF, SGX535_VERTEX_PACKED | SGX535_VERTEX_SHORT | SGX535_VERTEX_SIGNED};
    for (unsigned k = 0; k < 2u; k++) {
        CHECK(unpack_pressure(15, layouts[k], false) == SGX535_VERTEX_STEP_ALL_TEMPS);
        CHECK(unpack_pressure(16, layouts[k], false) == SGX535_VERTEX_STEP_UNPACK);
        CHECK(unpack_pressure(16, layouts[k], true) == SGX535_VERTEX_STEP_UNPACK);
    }
}

/* STEP_UNPACK's words against those of STEP_LONG, which unpacks each component once: every
 * output of random programs over random layouts, bit for bit. Sources repeat a value read before in
 * the instruction, all with modifiers of their own; outputs read elements directly; the programs
 * leave components and whole values unread. In the last ten, most past the usual code, each
 * instruction reads the value before it. */
static void test_link_unpack_random(void)
{
    static const uint8_t layouts[] = {
        0,
        SGX535_VERTEX_HALF,
        SGX535_VERTEX_FIXED,
        SGX535_VERTEX_WORD32,
        SGX535_VERTEX_PACKED,
        SGX535_VERTEX_PACKED | SGX535_VERTEX_BGRA,
        SGX535_VERTEX_PACKED | SGX535_VERTEX_SIGNED,
        SGX535_VERTEX_PACKED | SGX535_VERTEX_SHORT,
        SGX535_VERTEX_PACKED | SGX535_VERTEX_SHORT | SGX535_VERTEX_SIGNED,
        SGX535_VERTEX_PACKED | SGX535_VERTEX_SHORT | SGX535_VERTEX_SIGNED | SGX535_VERTEX_RAW};
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code once, anew;
    static int values[SGX535_VERTEX_MAX_INSTRUCTIONS];
    const uint32_t saved = rng_state;
    unsigned compared = 0, past = 0;
    rng_state = 0x2545f491u;
    for (unsigned trial = 0; trial < 1000; trial++) {
        const bool large = trial >= 990;
        const uint32_t body = large ? 2300u : 1u + rnd(40);
        uint8_t packed[SGX535_VERTEX_INPUTS];
        uint32_t defined = 0;
        memset(packed, 4, sizeof(packed));
        p = (struct sgx535_vertex_nir_program){.has_position = true,
                                               .input_count = 1u + rnd(6),
                                               .constant_count = 6,
                                               .zero = 1,
                                               .one = 2,
                                               .snorm8 = 4,
                                               .snorm16 = 5};
        for (unsigned i = 0; i < p.input_count; i++) {
            packed[i] = (uint8_t)(layouts[rnd(sizeof(layouts))] | (1u + rnd(4)));
            p.input_components[i] = 15;
        }
        for (uint32_t i = 0; i < body + 8u; i++) {
            struct sgx535_vertex_instruction *x = &p.instruction[p.count];
            struct sgx535_vertex_source *s = x->source;
            unsigned read = 1;
            if (i >= body)
                s = i < body + 4u ? &p.position[i - body] : &p.output[0].source[i - body - 4u];
            else {
                x->opcode =
                    (uint8_t)(large ? SGX535_VERTEX_MAD + rnd(3) : rnd(SGX535_VERTEX_FRC + 1u));
                x->output = -1;
                read = x->opcode == SGX535_VERTEX_MAD                                     ? 3u
                       : x->opcode == SGX535_VERTEX_MOV                                   ? 1u
                       : x->opcode <= SGX535_VERTEX_MAX || x->opcode == SGX535_VERTEX_FRC ? 2u
                                                                                          : 1u;
            }
            for (unsigned k = 0; k < read; k++) {
                s[k] = random_source(defined < 8u ? defined : 8u,
                                     values + (defined < 8u ? 0u : defined - 8u),
                                     i >= body || x->opcode != SGX535_VERTEX_MOV);
                if (s[k].kind == SGX535_VERTEX_CONSTANT)
                    s[k].index = (uint16_t)(large ? 3u + rnd(3) : rnd(6)); /* no factor of 0 */
                else if (s[k].kind == SGX535_VERTEX_ATTRIBUTE)
                    s[k].index = (uint16_t)rnd(4u * p.input_count);
                if (k && rnd(3) == 0) {
                    const struct sgx535_vertex_source *before = &s[rnd(k)];
                    s[k].kind = before->kind;
                    s[k].index = before->index;
                }
            }
            if (large && defined && i < body) {
                s[0].kind = SGX535_VERTEX_VALUE;
                s[0].index = (uint16_t)values[defined - 1u];
            }
            if (i < body)
                values[defined++] = (int)p.count++;
        }
        p.output_count = 1;
        p.output[0].location = color_tc.location;
        p.output[0].written = 15;
        CHECK(sgx535_vertex_nir_link_step(&p, packed, &color_tc, 1, 0, NULL,
                                          SGX535_VERTEX_STEP_LONG, &once) == SGX535_VERTEX_OK);
        CHECK(sgx535_vertex_nir_link_step(&p, packed, &color_tc, 1, 0, NULL,
                                          SGX535_VERTEX_STEP_UNPACK, &anew) == SGX535_VERTEX_OK);
        past += once.instruction_count > SGX535_VERTEX_USUAL_CODE;
        for (unsigned n = 0; n < 4u; n++) {
            struct machine m = {.sa = {0.0f, 0.0f, 1.0f, 0.5f, 1.0f / 127.0f, 1.0f / 32767.0f}};
            for (unsigned r = 0; r < 4u * p.input_count; r++)
                if (packed[r / 4u] & SGX535_VERTEX_PACKED)
                    put_bits(m.pa + r, rnd(1u << 16) << 16 | rnd(1u << 16));
                else
                    m.pa[r] = (float)((int)rnd(2001) - 1000) / 256.0f;
            struct machine model = m;
            run(&once, &model);
            run(&anew, &m);
            for (unsigned o = 0; o < 8u; o++) {
                CHECK(!memcmp(&m.o[o], &model.o[o], sizeof(m.o[0])) ||
                      (m.o[o] != m.o[o] && model.o[o] != model.o[o]));
                compared += m.o[o] == m.o[o];
            }
        }
    }
    CHECK(compared > 16000u && past >= 5u); /* half are numbers, and half of the last are long */
    rng_state = saved;
}

static void test_link_fixed(void)
{
    static struct sgx535_vertex_nir_program p = {
        .has_position = true,
        .input_count = 2,
        .input_components = {0, 15},
        .constant_count = SGX535_VERTEX_CONSTANTS,
        .zero = 1,
        .one = 2,
    };
    static struct sgx535_vertex_code c;
    static const uint32_t packed[][4] = {
        {0x80000000u, 0x7fffffffu, 0xffffffffu, 0x00000001u},
        {0x00008000u, 0xffff8000u, 0x00000000u, 0x80000001u},
        {0x01000001u, 0x01000003u, 0xfeffffffu, 0xfefffffdu},
    };
    uint8_t layout[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                            4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    for (uint16_t i = 0; i < 4u; i++)
        p.position[i] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + i)};
    for (unsigned lanes = 1; lanes <= 4u; lanes++) {
        struct sgx535_vertex_instruction reference[4];
        layout[1] = (uint8_t)(SGX535_VERTEX_FIXED | lanes);
        CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
        CHECK(c.instruction_count == 2u * lanes + 5u && c.temps == 2u);
        for (unsigned i = 0; i < 4u; i++) {
            reference[i] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MOV,
                .output = (int8_t)i,
                .source = {{SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)(i == 3u ? 2u : 1u)}}};
            if (i < lanes) {
                reference[i].opcode = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S16_16, 0u);
                reference[i].source[0] = p.position[i];
                const uint32_t *w = c.words + 6u * i;
                CHECK((w[0] >> 16 & 7u) == 2u && (w[1] >> 9 & 7u) == 4u);
                CHECK((w[2] >> 16 & 7u) == 0u && (w[3] >> 9 & 7u) == 3u);
                CHECK((w[0] >> 7 & 127u) == 4u + i && (w[2] >> 7 & 127u) == 4u + i);
                CHECK(w[4] >> 30 == 1u && (w[4] >> 7 & 127u) == 39u && w[5] & (1u << 17));
            }
        }
        for (unsigned k = 0; k < sizeof(packed) / sizeof(packed[0]); k++) {
            struct machine m = {.sa = {0.0f, 0.0f, 1.0f}};
            memcpy(m.pa + 4, packed[k], sizeof(packed[k]));
            struct machine model = m;
            evaluate(reference, 4, &model);
            run(&c, &m);
            CHECK(!memcmp(m.o, model.o, 4u * sizeof(m.o[0])));
        }
    }

    /* A consumed fixed value uses the same scratch path as a regular value. */
    p.instruction[0] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MAD,
        .output = -1,
        .source = {p.position[0], {SGX535_VERTEX_CONSTANT, 0, 0, 2}, p.position[1]}};
    p.position[0] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 0};
    p.count = 1;
    layout[1] = 2u | SGX535_VERTEX_FIXED;
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
    struct machine m = {.sa = {0.0f, 0.0f, 1.0f}};
    put_bits(m.pa + 4, 0x00018000u);
    put_bits(m.pa + 5, 0xfffc0000u);
    run(&c, &m);
    CHECK(m.o[0] == -2.5f && m.o[1] == -4.0f && m.o[2] == 0.0f && m.o[3] == 1.0f);

    const struct sgx535_vertex_instruction invalid = {
        .opcode = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S16_16, 1u),
        .output = 0,
        .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 4}}};
    CHECK(sgx535_vertex_encode(&invalid, 1, 1, &c) == SGX535_VERTEX_INVALID);
}

static void test_link_word32(void)
{
    static struct sgx535_vertex_nir_program p = {.has_position = true,
                                                 .input_count = 2,
                                                 .input_components = {0, 15},
                                                 .constant_count = SGX535_VERTEX_CONSTANTS,
                                                 .zero = 1,
                                                 .one = 2};
    static struct sgx535_vertex_code c, before;
    uint8_t layout[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                            4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    static const uint32_t boundary[] = {0,           1,           0x7fffffffu, 0x80000000u,
                                        0xffffffffu, 0x00ffffffu, 0x01000001u, 0x01000003u,
                                        0xfeffffffu, 0xfefffffdu, 0x80000001u};
    for (uint16_t i = 0; i < 4; i++)
        p.position[i] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + i)};
    for (unsigned sign = 0; sign < 2; sign++)
        for (unsigned normalized = 0; normalized < 2; normalized++)
            for (unsigned lanes = 1; lanes <= 4; lanes++) {
                layout[1] =
                    (uint8_t)(lanes | SGX535_VERTEX_WORD32 | (sign ? SGX535_VERTEX_SIGNED : 0u) |
                              (normalized ? SGX535_VERTEX_WORD32_NORMALIZED : 0u));
                struct sgx535_vertex_nir_program saved = p;
                CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
                CHECK(!memcmp(&p, &saved,
                              sizeof(p))); /* no new SA labels, even with all slots used */
                CHECK(c.temps == 3u &&
                      c.instruction_count == lanes * (normalized ? 6u : 4u) + 4u - lanes + 1u);
                for (unsigned sample = 0; sample < 128; sample++) {
                    struct machine m = {.sa = {0.0f, 0.0f, 1.0f}};
                    for (unsigned i = 0; i < 4; i++)
                        put_bits(
                            m.pa + 4u + i,
                            sample < sizeof(boundary) / sizeof(boundary[0])
                                ? boundary[(sample + i) % (sizeof(boundary) / sizeof(boundary[0]))]
                                : rnd(UINT32_MAX));
                    float expected[4];
                    for (unsigned i = 0; i < 4; i++)
                        expected[i] = i < lanes ? word_reference(bits_of(m.pa + 4u + i), sign != 0,
                                                                 normalized != 0)
                                      : i == 3u ? 1.0f
                                                : 0.0f;
                    run(&c, &m);
                    CHECK(!memcmp(m.o, expected, sizeof(expected)));
                }
            }
    /* Reused scalar inputs keep the converted value live across later LIMM scratch uses. */
    p.instruction[0] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MAD,
        .output = -1,
        .source = {p.position[0], {SGX535_VERTEX_CONSTANT, 0, 0, 2}, p.position[1]}};
    p.position[0] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 0};
    p.count = 1;
    layout[1] = 2u | SGX535_VERTEX_WORD32 | SGX535_VERTEX_SIGNED;
    CHECK(link(&p, layout, false, &c) == SGX535_VERTEX_OK);
    struct machine m = {.sa = {0.0f, 0.0f, 1.0f}};
    put_bits(m.pa + 4, 0x01000001u);
    put_bits(m.pa + 5, 0xff000001u);
    run(&c, &m);
    CHECK(m.o[0] == -16777215.0f + 16777216.0f && m.o[1] == -16777215.0f && m.o[2] == 0.0f &&
          m.o[3] == 1.0f);
    /* Invalid lanes and over-budget expansions are transactional refusals. */
    memset(&c, 0xa5, sizeof(c));
    before = c;
    for (unsigned kind = SGX535_VERTEX_U32; kind <= SGX535_VERTEX_S32_SNORM; kind++)
        for (unsigned lane = 1; lane < 4; lane++) {
            struct sgx535_vertex_instruction invalid = {
                .opcode = SGX535_VERTEX_UNPACK_OP(kind, lane),
                .output = 0,
                .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 4}}};
            CHECK(sgx535_vertex_encode(&invalid, 1, 1, &c) == SGX535_VERTEX_INVALID);
            CHECK(!memcmp(&c, &before, sizeof(c)));
        }
    static struct sgx535_vertex_instruction many[SGX535_VERTEX_MAX_INSTRUCTIONS];
    for (unsigned i = 0; i < SGX535_VERTEX_MAX_INSTRUCTIONS; i++)
        many[i] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S32_SNORM, 0),
            .output = i ? -1 : 0,
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 4}}};
    CHECK(sgx535_vertex_encode(many, SGX535_VERTEX_MAX_INSTRUCTIONS, 1, &c) == SGX535_VERTEX_RANGE);
    CHECK(!memcmp(&c, &before, sizeof(c)));
}

/* ---- user clip planes (SGX535_VERTEX_CLIP) ---- */

/* The output dwords a run wrote: the highest plus one (the others keep the 0x55 fill). */
static uint32_t written_dwords(const struct machine *m)
{
    float fill;
    memset(&fill, 0x55, sizeof(fill));
    for (uint32_t i = 128; i--;)
        if (memcmp(&m->o[i], &fill, sizeof(fill)))
            return i + 1u;
    return 0;
}

/* The words of two CLIPs: plane 0 of o4 from sa5 and plane 1 of o5 from a negated pa4
 * (fmax of it with itself first). The sum of the two iterations lands one register past the
 * named destination: o3 and o4 name the dwords o4 and o5. */
static void test_clip_encode(void)
{
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 0}}},
        {.opcode = SGX535_VERTEX_MOV, .output = 1, .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 1}}},
        {.opcode = SGX535_VERTEX_MOV, .output = 2, .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 2}}},
        {.opcode = SGX535_VERTEX_MOV, .output = 3, .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 3}}},
        {.opcode = SGX535_VERTEX_CLIP,
         .output = 4,
         .source = {{SGX535_VERTEX_CONSTANT, 0, 0, 5}},
         .target = 0},
        {.opcode = SGX535_VERTEX_CLIP,
         .output = 5,
         .source = {{SGX535_VERTEX_ATTRIBUTE, 1, 0, 4}},
         .target = 1}};
    static struct sgx535_vertex_code c;
    struct machine m;
    CHECK(sgx535_vertex_encode(in, 6, 6, &c) == SGX535_VERTEX_OK);
    /* four moves, then per CLIP: the distance to r0, 0.0 to r1, fdpc.repeat2; the emit */
    CHECK(c.instruction_count == 4 + 3 + 3 + 1 && c.temps == 2);
    CHECK(c.words[8] == 0xe0000280u && c.words[9] == 0x28a10000u);   /* mov r0, sa5 */
    CHECK(c.words[10] == 0x60201800u && c.words[11] == 0x28a30000u); /* mov r1, c48 */
    CHECK(c.words[12] == 0x10604034u &&
          c.words[13] == 0x10a11001u); /* fdpc.repeat2 o3, cp0, r0, c52 */
    CHECK(c.words[14] == 0xa0000204u && c.words[15] == 0x18a00228u); /* fmax r0, pa4.neg, pa4.neg */
    CHECK(c.words[16] == 0x60201800u && c.words[17] == 0x28a30000u);
    CHECK(c.words[18] == 0x1080c034u &&
          c.words[19] == 0x10a11001u); /* fdpc.repeat2 o4, cp1, r0, c52 */
    memset(&m, 0, sizeof(m));
    m.sa[5] = 2.5f;
    m.pa[4] = 3.0f;
    run(&c, &m);
    CHECK(m.o[4] == 2.5f && m.o[5] == -3.0f && m.planes == 3u);
    CHECK(m.plane_dword[0] == 4 && m.plane_dword[1] == 5);
    /* refused: a plane past 7, and a clip dword that is not past the position */
    {
        struct sgx535_vertex_instruction bad[6];
        memcpy(bad, in, sizeof(bad));
        bad[5].target = 8;
        CHECK(sgx535_vertex_encode(bad, 6, 6, &c) == SGX535_VERTEX_INVALID);
        bad[5].target = 1;
        bad[5].output = 0;
        CHECK(sgx535_vertex_encode(bad, 6, 6, &c) == SGX535_VERTEX_INVALID);
    }
}

static void test_link_clip(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c, saved;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    /* a two-component varying and gl_PointSize: the clip dwords follow at o7 */
    const struct sgx535_vertex_tc tc[2] = {{32, 2, 0, 0, 0},
                                           {SGX535_VERTEX_POINT_SIZE, 1, 0, 0, 0}};
    struct sgx535_vertex_tc many[SGX535_VERTEX_LINK_TCS];
    struct sgx535_vertex_nir_output *dist;
    struct machine m;
    volatile float product;
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 13;
    p.has_position = true;
    for (uint16_t r = 0; r < 4; r++) {
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, r};
        output(&p, 0, 32, 3, false)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + r)};
    }
    /* CLIP_DIST0: planes 0-2 are attributes, plane 3 pa11 * sa3 + sa4; CLIP_DIST1: plane 4 is
     * pa12 and plane 5 a negated pa13; planes 6 and 7 are not written */
    p.instruction[p.count++] =
        (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                           .output = -1,
                                           .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, 11},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 3},
                                                      {SGX535_VERTEX_CONSTANT, 0, 0, 4}}};
    dist = output(&p, 1, SGX535_VERTEX_CLIP_DIST0, 15, false);
    for (uint16_t r = 0; r < 3; r++)
        dist->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(8u + r)};
    dist->source[3] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, 0};
    dist = output(&p, 2, SGX535_VERTEX_CLIP_DIST0 + 1u, 3, false);
    dist->source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 12};
    dist->source[1] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 1, 0, 13};
    memset(&m, 0, sizeof(m));
    for (unsigned r = 0; r < 16; r++)
        m.pa[r] = (float)r * 0.75f - 3.0f;
    m.sa[1] = 0.0f;
    m.sa[2] = 1.0f;
    m.sa[3] = 2.5f;
    m.sa[4] = -1.0f;
    /* one plane: the position, the varying, the point size 1.0, then its dword */
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0x01, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 2 + 1 + 3 + 1);
    memset(m.o, 0x55, sizeof(m.o));
    run(&c, &m);
    CHECK(m.o[0] == m.pa[0] && m.o[4] == m.pa[4] && m.o[6] == 1.0f && m.o[7] == m.pa[8]);
    CHECK(m.planes == 1u && m.plane_dword[0] == 7);
    /* planes 2 and 3: packed 0 and 1, in GL order; plane 3 (the MAD) goes through a temporary */
    m.planes = 0;
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0x0c, &c) == SGX535_VERTEX_OK);
    memset(m.o, 0x55, sizeof(m.o));
    run(&c, &m);
    product = m.pa[11] * m.sa[3];
    CHECK(m.o[7] == m.pa[10] && m.o[8] == product + m.sa[4]);
    CHECK(m.planes == 3u && m.plane_dword[0] == 7 && m.plane_dword[1] == 8);
    /* planes 0 and 2, not adjacent: packed 0 and 1, so plane 2's distance is the second clip
     * dword (o8), not the third; planes 1 and 4, in CLIP_DIST0 and CLIP_DIST1, the same */
    m.planes = 0;
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0x05, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 2 + 1 + 2 * 3 + 1);
    memset(m.o, 0x55, sizeof(m.o));
    run(&c, &m);
    CHECK(m.o[7] == m.pa[8] && m.o[8] == m.pa[10] && written_dwords(&m) == 9u);
    CHECK(m.planes == 3u && m.plane_dword[0] == 7 && m.plane_dword[1] == 8);
    m.planes = 0;
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0x12, &c) == SGX535_VERTEX_OK);
    memset(m.o, 0x55, sizeof(m.o));
    run(&c, &m);
    CHECK(m.o[7] == m.pa[9] && m.o[8] == m.pa[12]);
    CHECK(m.planes == 3u && m.plane_dword[0] == 7 && m.plane_dword[1] == 8);
    /* planes 0-5 with a modifier on the last: six dwords o7 to o12, packed 0 to 5 */
    m.planes = 0;
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0x3f, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 2 + 1 + 6 * 3 + 1);
    memset(m.o, 0x55, sizeof(m.o));
    run(&c, &m);
    CHECK(m.o[7] == m.pa[8] && m.o[8] == m.pa[9] && m.o[9] == m.pa[10]);
    CHECK(m.o[10] == product + m.sa[4] && m.o[11] == m.pa[12] && m.o[12] == -m.pa[13]);
    CHECK(m.planes == 0x3fu);
    for (unsigned n = 0; n < 6; n++)
        CHECK(m.plane_dword[n] == 7u + n);
    /* the same program, no planes, is the one the draw would have without them */
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0, &c) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == 4 + 2 + 1 + 1);
    /* a plane whose distance is not written (6, 7), or not an output at all: invalid, OUT intact */
    memset(&saved, 0x5a, sizeof(saved));
    c = saved;
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0x40, &c) == SGX535_VERTEX_INVALID);
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0x81, &c) == SGX535_VERTEX_INVALID);
    CHECK(!memcmp(&c, &saved, sizeof(c)));
    p.output_count = 1;
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0x01, &c) == SGX535_VERTEX_INVALID);
    p.output_count = 3;
    /* dwords: nine four-component varyings and four planes fill o43 */
    for (unsigned t = 0; t < 9; t++)
        many[t] = (struct sgx535_vertex_tc){(uint16_t)(33u + t), 4, 0, 0, 0};
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 9, 0x0f, &c) == SGX535_VERTEX_OK);
    memset(m.o, 0x55, sizeof(m.o));
    m.planes = 0;
    run(&c, &m);
    CHECK(m.o[40] == m.pa[8] && m.o[43] == product + m.sa[4] && m.plane_dword[3] == 43);
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 9, 0x00, &c) == SGX535_VERTEX_OK);
    /* all GL reaches: ten four-component varyings (a fragment program of ten slots whose
     * three-component ones are carried as four), the point size and six planes, o0 to o50. An
     * eleventh varying of four has no room beside them */
    many[9] = (struct sgx535_vertex_tc){42, 4, 0, 0, 0};
    many[10] = (struct sgx535_vertex_tc){SGX535_VERTEX_POINT_SIZE, 1, 0, 0, 0};
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 11, 0x3f, &c) == SGX535_VERTEX_OK);
    memset(m.o, 0x55, sizeof(m.o));
    m.planes = 0;
    run(&c, &m);
    CHECK(written_dwords(&m) == 51u && m.o[43] == 1.0f && m.o[44] == 1.0f);
    CHECK(m.o[45] == m.pa[8] && m.o[50] == -m.pa[13] && m.planes == 0x3fu);
    for (unsigned n = 0; n < 6; n++)
        CHECK(m.plane_dword[n] == 45u + n);
    many[10] = (struct sgx535_vertex_tc){43, 4, 0, 0, 0};
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 11, 0x07, &c) == SGX535_VERTEX_OK);
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 11, 0x0f, &c) == SGX535_VERTEX_UNSUPPORTED);
}

/* The vertex's size: for the layouts a draw links (a solid one with POSITION alone, a colour of
 * four components, a varying of two with the point size) and 1, 2 and 6 planes, the program
 * writes exactly 4 + varyings + point size + K dwords, so the draw's VTXSIZE, which counts
 * them the same way (test_frame_gpu.c's clip selects use these cases), covers the highest dword
 * written and no more; the planes' flags are the packed 0..K-1, each set by one dot product
 * whose result lands at dword (size - K + n), carrying plane n's distance. */
static void test_clip_vertex_size(void)
{
    static const struct {
        struct sgx535_vertex_tc tc[2];
        uint32_t tc_count, base;
    } layouts[] = {
        {{{0, 0, 0, 0, 0}, {0, 0, 0, 0, 0}}, 0, 4},
        {{{1, 4, 0, 0, 0}, {0, 0, 0, 0, 0}}, 1, 8},
        {{{32, 2, 0, 0, 0}, {SGX535_VERTEX_POINT_SIZE, 1, 0, 0, 0}}, 2, 7},
    };
    static const uint8_t masks[] = {0x04, 0x05, 0x3f};
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c;
    struct sgx535_vertex_nir_output *dist;
    memset(&p, 0, sizeof(p));
    p.zero = 1;
    p.one = 2;
    p.constant_count = 13;
    p.has_position = true;
    for (uint16_t r = 0; r < 4; r++) {
        p.position[r] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, r};
        output(&p, 0, 1, 15, true)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + r)};
    }
    for (uint16_t r = 0; r < 2; r++)
        output(&p, 1, 32, 3, false)->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u + r)};
    /* plane n's distance is attribute 8 + n: CLIP_DIST0 components 0-3, CLIP_DIST1 0-1 */
    dist = output(&p, 2, SGX535_VERTEX_CLIP_DIST0, 15, false);
    for (uint16_t r = 0; r < 4; r++)
        dist->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(8u + r)};
    dist = output(&p, 3, SGX535_VERTEX_CLIP_DIST0 + 1u, 3, false);
    for (uint16_t r = 0; r < 2; r++)
        dist->source[r] =
            (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(12u + r)};
    for (unsigned l = 0; l < sizeof(layouts) / sizeof(layouts[0]); l++)
        for (unsigned k = 0; k < sizeof(masks) / sizeof(masks[0]); k++) {
            const unsigned planes = (unsigned)__builtin_popcount(masks[k]);
            struct machine m;
            unsigned n = 0;
            memset(&m, 0, sizeof(m));
            for (unsigned r = 0; r < 16; r++)
                m.pa[r] = (float)r * 0.75f - 3.0f;
            memset(m.o, 0x55, sizeof(m.o));
            CHECK(sgx535_vertex_nir_link_clip(&p, full, layouts[l].tc, layouts[l].tc_count,
                                              masks[k], &c) == SGX535_VERTEX_OK);
            run(&c, &m);
            const uint32_t size = layouts[l].base + planes;
            CHECK(written_dwords(&m) == size);
            CHECK(m.planes == (1u << planes) - 1u);
            for (unsigned plane = 0; plane < 8; plane++)
                if (masks[k] >> plane & 1u) {
                    CHECK(m.plane_dword[n] == size - planes + n);
                    CHECK(m.o[size - planes + n] == m.pa[8 + plane]);
                    n++;
                }
            CHECK(n == planes);
        }
}

/* A mask of 0 changes nothing: the words of a corpus of random programs, each linked with
 * three texture-coordinate layouts, hash to a pinned value (sgx535_vertex_nir_link; the call
 * with a mask of 0 gives the same words). A change of the link's output on the corpus re-pins the hash in its own commit. */
static uint64_t corpus_hash(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c, d;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    static const uint16_t locations[] = {1, 4, 5, 12, 32, 33, 34};
    const uint32_t saved = rng_state;
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    rng_state = 0x61c88647u;
#define MIX(v)                                                                                     \
    do {                                                                                           \
        hash = (hash ^ (uint32_t)(v)) * UINT64_C(0x100000001b3);                                   \
    } while (0)
    for (unsigned trial = 0; trial < 400; trial++) {
        int values[SGX535_VERTEX_MAX_INSTRUCTIONS];
        struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
        uint32_t defined = 0, outputs = 1u + rnd(5), tcs = 0;
        uint32_t body = 3u + rnd(trial < 300 ? 20 : 120);
        memset(&p, 0, sizeof(p));
        p.zero = 1;
        p.one = 2;
        p.constant_count = 30;
        p.has_position = true;
        for (uint32_t i = 0; i < body; i++) {
            struct sgx535_vertex_instruction *x = &p.instruction[p.count];
            x->opcode = (uint8_t)rnd(SGX535_VERTEX_FRC + 1u);
            x->output = -1;
            for (unsigned k = 0; k < 3; k++)
                if (k < (x->opcode == SGX535_VERTEX_MAD                                     ? 3u
                         : x->opcode <= SGX535_VERTEX_MOV                                   ? 1u
                         : x->opcode <= SGX535_VERTEX_MAX || x->opcode == SGX535_VERTEX_FRC ? 2u
                                                                                            : 1u))
                    x->source[k] = random_source(defined, values, x->opcode != SGX535_VERTEX_MOV);
            values[defined++] = (int)p.count++;
        }
        for (unsigned r = 0; r < 4; r++)
            p.position[r] = random_source(defined, values, true);
        for (uint32_t k = 0; k < outputs; k++) {
            uint16_t location =
                locations[(k + rnd(3)) % (sizeof(locations) / sizeof(locations[0]))];
            struct sgx535_vertex_nir_output *o =
                output(&p, k, location, (uint8_t)(1u + rnd(15)), location == 1);
            for (unsigned r = 0; r < 4; r++)
                o->source[r] = random_source(defined, values, true);
            tc[tcs++] = (struct sgx535_vertex_tc){
                location, (uint8_t)(location == 12 ? 1u : 1u + rnd(4)), 0, 0, 0};
        }
        for (unsigned layout = 0; layout < 3; layout++) {
            uint32_t count = layout == 2 ? 0 : tcs;
            struct sgx535_vertex_tc order[SGX535_VERTEX_TCS];
            for (uint32_t t = 0; t < count; t++)
                order[t] = tc[layout ? count - 1u - t : t];
            enum sgx535_vertex_status status = sgx535_vertex_nir_link(&p, full, order, count, &c);
            enum sgx535_vertex_status clip =
                sgx535_vertex_nir_link_clip(&p, full, order, count, 0, &d);
            CHECK(clip == status);
            MIX(status);
            if (status != SGX535_VERTEX_OK)
                continue;
            CHECK(d.instruction_count == c.instruction_count && d.temps == c.temps &&
                  !memcmp(d.words, c.words, 8u * c.instruction_count));
            MIX(c.instruction_count);
            MIX(c.temps);
            MIX(c.per_instance);
            MIX(c.loop_instructions);
            for (uint32_t w = 0; w < 2u * c.instruction_count; w++)
                MIX(c.words[w]);
        }
    }
#undef MIX
    rng_state = saved;
    return hash;
}

static void test_link_no_planes(void)
{
    CHECK(corpus_hash() == UINT64_C(0x055b7eccdb53ef30));
}

static void test_passthrough(void)
{
    struct sgx535_vertex_code code, before;
    for (uint32_t outputs = 1; outputs <= SGX535_VERTEX_OUTPUTS; outputs++) {
        struct machine m = {0};
        for (uint32_t i = 0; i < outputs; i++)
            m.pa[i] = (float)i * -.375f + .25f;
        CHECK(sgx535_vertex_passthrough(SGX_USE_SGX535, outputs, &code) == SGX535_VERTEX_OK);
        CHECK(code.instruction_count == (outputs + 15u) / 16u + 1u && !code.temps);
        run(&code, &m);
        CHECK(!memcmp(m.pa, m.o, outputs * sizeof(m.o[0])));
    }
    memset(&code, 0xa5, sizeof(code));
    before = code;
    CHECK(sgx535_vertex_passthrough(SGX_USE_SGX535, 0, &code) == SGX535_VERTEX_INVALID);
    CHECK(!memcmp(&code, &before, sizeof(code)));
    CHECK(sgx535_vertex_passthrough(SGX_USE_SGX535, SGX535_VERTEX_OUTPUTS + 1u, &code) ==
          SGX535_VERTEX_INVALID);
    CHECK(!memcmp(&code, &before, sizeof(code)));
    static const uint32_t phases[] = {0x3u,        0xfa440200u, 0xa0000000u, 0x28a13001u,
                                      0xa0000000u, 0xfb27d400u, 0u,          0xfa440700u,
                                      0xa0200000u, 0xfb275400u};
    CHECK(sgx535_vertex_passthrough(SGX_USE_SGX545, 4, &code) == SGX535_VERTEX_OK);
    CHECK(code.instruction_count == 5 && !memcmp(code.words, phases, sizeof(phases)));
}

/* ---- texture reads ---- */

/* The unpack writes binary32 even when the host evaluates division in x87 registers. */
static float sample_unorm8(float byte)
{
    return (float)(byte / 255.0f);
}

/* The texel the model returns: a byte each of u and v (clamped to [0, 1]), the LOD in
 * sixteenths plus the sampler, and 0x80 plus the sampler, so that every operand and the
 * sampler show in a different byte. */
static uint8_t clamped_byte(float x)
{
    return (uint8_t)fminf(fmaxf(x, 0.0f), 255.0f);
}
static uint32_t fixture_texel(unsigned sampler, float u, float v, float lod)
{
    return (uint32_t)clamped_byte(255.0f * u) | (uint32_t)clamped_byte(255.0f * v) << 8 |
           (uint32_t)clamped_byte(16.0f * lod + (float)sampler) << 16 |
           (uint32_t)(0x80u + sampler) << 24;
}
/* A cube map's: a byte each of s, t and r, then the LOD in sixteenths plus the sampler. */
static uint32_t fixture_texel_cube(unsigned sampler, float s, float t, float r, float lod)
{
    return (uint32_t)clamped_byte(255.0f * s) | (uint32_t)clamped_byte(255.0f * t) << 8 |
           (uint32_t)clamped_byte(255.0f * r) << 16 |
           (uint32_t)clamped_byte(16.0f * lod + (float)sampler) << 24;
}
enum { LOD_SA = 1, STATE_A = 4, SAMPLER_A = 3, LOD2_SA = 12, STATE_B = 8, SAMPLER_B = 9 };
static struct machine sample_machine(void)
{
    struct machine m = {.texel = fixture_texel, .texel_cube = fixture_texel_cube};
    for (unsigned r = 0; r < 128; r++)
        m.r[r] = m.o[r] = -12345.0f;
    m.pa[0] = 0.25f;
    m.pa[1] = 0.75f;
    m.pa[2] = -0.5f;
    m.pa[3] = 2.0f;
    m.sa[LOD_SA] = 1.5f;
    for (unsigned k = 0; k < 4; k++) { /* SGX535 reads three */
        put_bits(m.sa + STATE_A + k, TEXTURE_WORD(SAMPLER_A, k));
        put_bits(m.sa + STATE_B + k, TEXTURE_WORD(SAMPLER_B, k));
    }
    return m;
}
#define SPA(n) {SGX535_VERTEX_ATTRIBUTE, 0, 0, n}
#define SSA(n) {SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)(n)}
#define SV(n) {SGX535_VERTEX_VALUE, 0, 0, n}
#define BYTE_OF(texel, lane)                                                                       \
    SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_U8_UNORM, lane), .output = (texel)
/* The outputs of the program IN of COUNT instructions and OUTPUTS outputs: the model's run of
 * the encoded words against the IR evaluated directly, and the result. */
static struct sgx535_vertex_code run_sample(const struct sgx535_vertex_instruction *in,
                                            uint32_t count, uint32_t outputs, struct machine *m)
{
    struct sgx535_vertex_code c;
    struct machine model = *m;
    CHECK(sgx535_vertex_encode(in, count, outputs, &c) == SGX535_VERTEX_OK);
    evaluate(in, count, &model);
    m->tolerate = true;
    run(&c, m);
    CHECK(!m->error);
    for (uint32_t o = 0; o < outputs; o++)
        CHECK(!memcmp(&m->o[o], &model.o[o], 4));
    return c;
}
/* The smp, wdf and unpack words of one sample with its four bytes read in GL order, golden
 * and as the USSE model prints them. */
struct golden_word {
    uint32_t low, high;
    const char *text;
};
static const struct golden_word sample_words[] = {
    {0xa0000000u, 0x28a10000u, "mov.skipinv r0, pa0"},
    {0xa0200080u, 0x28a10000u, "mov.skipinv r1, pa1"},
    {0xf0400201u, 0xe0801600u, "smp2dreplace.skipinv r2, r0, sa4, sa1, drc0"},
    {0x00000000u, 0xf9200000u, "wdf drc0"},
    {0x20060100u, 0x40a101bdu, "unpckf32u8.skipinv.scale o0, r2.2, #0.0, nearest"},
    {0x20250100u, 0x40a101bdu, "unpckf32u8.skipinv.scale o1, r2.1, #0.0, nearest"},
    {0x20440100u, 0x40a101bdu, "unpckf32u8.skipinv.scale o2, r2.0, #0.0, nearest"},
    {0x20670100u, 0x40a101bdu, "unpckf32u8.skipinv.scale o3, r2.3, #0.0, nearest"},
};
#define SAMPLE_WORDS (sizeof(sample_words) / sizeof(*sample_words))
static const struct sgx535_vertex_instruction one_sample[] = {
    {.opcode = SGX535_VERTEX_SAMPLE,
     .output = -1,
     .source = {SPA(0), SPA(1), SSA(LOD_SA)},
     .target = STATE_A},
    {.opcode = BYTE_OF(0, 2), .source = {SV(0)}},
    {.opcode = BYTE_OF(1, 1), .source = {SV(0)}},
    {.opcode = BYTE_OF(2, 0), .source = {SV(0)}},
    {.opcode = BYTE_OF(3, 3), .source = {SV(0)}},
};
/* The model's run of the encoded words on the four vertices of the USSE model's quad, with
 * PA0..3 differing between them, against the vertex suite's own model and the IR. */
static uint32_t sim_texel(void *data, unsigned sampler, unsigned plane, const float coord[3],
                          unsigned dim)
{
    const struct sgx535_sim *sim = data;
    CHECK(plane == 0 && (dim == 2 || dim == 3) && sim->smp_lodm == 2);
    return dim == 2 ? fixture_texel(sampler, coord[0], coord[1], sim->smp_lod)
                    : fixture_texel_cube(sampler, coord[0], coord[1], coord[2], sim->smp_lod);
}
static void run_on_sim(const struct sgx535_vertex_code *c, const struct machine *base,
                       uint32_t outputs)
{
    static const uint32_t nop_end[2] = {SGX535_VERTEX_NOP_END_LOW, SGX535_VERTEX_NOP_END_HIGH};
    struct sgx535_sim sim = {.sample = sim_texel};
    uint32_t words[2u * SGX535_VERTEX_MAX_CODE];
    memcpy(words, c->words, 8u * c->instruction_count);
    memcpy(words + 2u * (c->instruction_count - 1u), nop_end, sizeof(nop_end)); /* for the emit */
    sim.sample_data = &sim;
    for (unsigned r = 0; r < 128; r++)
        sim.sa[r] = bits_of(base->sa + r);
    for (unsigned p = 0; p < 4; p++)
        for (unsigned r = 0; r < 128; r++) {
            const float pa = base->pa[r] + (r < 4 ? 0.0625f * (float)p : 0.0f);
            memcpy(&sim.pixel[p].pa[r], &pa, 4);
        }
    CHECK(sgx535_sim_run(&sim, words, c->instruction_count));
    for (unsigned p = 0; p < 4; p++) {
        struct machine m = *base;
        m.usse_sums = true;
        for (unsigned r = 0; r < 4; r++)
            m.pa[r] += 0.0625f * (float)p;
        run(c, &m);
        CHECK(!m.error);
        for (uint32_t o = 0; o < outputs; o++)
            CHECK(sim.pixel[p].o[o] == bits_of(&m.o[o]));
    }
}
/* The model's text of a program's words, which are the COUNT of WORDS. */
static void check_text(const struct sgx535_vertex_code *c, const struct golden_word *words,
                       unsigned count)
{
    for (unsigned k = 0; k < count; k++) {
        char text[160];
        CHECK(sgx535_sim_text(c->words[2u * k], c->words[2u * k + 1u], text, sizeof(text)));
        CHECK(!strcmp(text, words[k].text));
    }
}
/* One sample: u and v moved to two consecutive temporaries, the smp on the sampler's three SA
 * words with the LOD in an SA register, one wdf before the first byte is read. The texel
 * arrives at the wdf only: the u, v, LOD and sampler bytes come out in order. */
static void test_sample(void)
{
    struct machine m = sample_machine();
    struct sgx535_vertex_code c = run_sample(one_sample, 5, 4, &m);
    CHECK(c.instruction_count == SAMPLE_WORDS + 1u && c.temps == 3 && !c.loop_instructions);
    for (unsigned k = 0; k < SAMPLE_WORDS; k++)
        CHECK(c.words[2u * k] == sample_words[k].low &&
              c.words[2u * k + 1u] == sample_words[k].high);
    check_text(&c, sample_words, SAMPLE_WORDS);
    /* the texel of u = 0.25, v = 0.75, LOD 1.5 and sampler 3, read bytes 2, 1, 0 and 3 */
    CHECK(m.o[0] == sample_unorm8(27.0f) && m.o[1] == sample_unorm8(191.0f) &&
          m.o[2] == sample_unorm8(63.0f) && m.o[3] == sample_unorm8(131.0f));
    m = sample_machine();
    run_on_sim(&c, &m, 4);
    same_on_545(one_sample, 5, 4, &c, &m);
}

/* The wdf instructions of C, and the index of the first. */
static unsigned wdf_count(const struct sgx535_vertex_code *c, unsigned *first)
{
    unsigned n = 0;
    for (unsigned i = 0; i < c->instruction_count; i++)
        if (c->words[2u * i + 1u] == 0xf9200000u && !c->words[2u * i]) {
            if (!n && first)
                *first = i;
            n++;
        }
    return n;
}
/* The index of the first br at or after FROM, and its target. */
static unsigned find_branch(const struct sgx535_vertex_code *c, unsigned from, int *target)
{
    for (unsigned i = from; i < c->instruction_count; i++) {
        const uint32_t hi = c->words[2u * i + 1u];
        if (hi >> 27 == 31u && !(hi >> 20 & 3u) && (hi >> 6 & 7u) == 1u) {
            *target = (int)i + ((int32_t)(c->words[2u * i] << 20) >> 20);
            return i;
        }
    }
    CHECK(!"br");
    return 0;
}
/* Two samplers, two samples in flight in turn: the second waits for the first, whose texel
 * is read after the second was issued; the coordinates carry modifiers (-pa2, |pa3|) and so
 * does the LOD (-sa12, a fourth temporary). */
static void test_sample_two(void)
{
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {SPA(0), SPA(1), SSA(LOD_SA)},
         .target = STATE_A},
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {{SGX535_VERTEX_ATTRIBUTE, 1, 0, 2},
                    {SGX535_VERTEX_ATTRIBUTE, 0, 1, 3},
                    {SGX535_VERTEX_CONSTANT, 1, 0, LOD2_SA}},
         .target = STATE_B},
        {.opcode = BYTE_OF(-1, 0), .source = {SV(1)}},
        {.opcode = BYTE_OF(-1, 1), .source = {SV(0)}},
        {.opcode = SGX535_VERTEX_MAD, .output = 0, .source = {SV(2), SV(3), SPA(0)}},
        {.opcode = BYTE_OF(1, 2), .source = {SV(1)}},
        {.opcode = BYTE_OF(2, 3), .source = {SV(0)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 3, .source = {SV(3)}},
    };
    struct machine m = sample_machine();
    struct sgx535_vertex_code c;
    unsigned first = 0;
    m.pa[3] = -0.625f;
    m.sa[LOD2_SA] = -2.0f;
    c = run_sample(in, 8, 4, &m);
    /* one wait before the second smp and one before the first byte read of it */
    CHECK(wdf_count(&c, &first) == 2 && c.words[2u * (first + 4u) + 1u] >> 27 == 28u);
    CHECK(c.temps == 5);
    /* sampler A at (0.25, 0.75), LOD 1.5 gives bytes [63, 191, 27, 131]; sampler B at (0.5,
     * 0.625), LOD 2: [127, 159, 41, 137] */
    {
        volatile float product = sample_unorm8(127.0f) * sample_unorm8(191.0f);
        CHECK(m.o[0] == (float)(product + 0.25f) && m.o[1] == sample_unorm8(41.0f) &&
              m.o[2] == sample_unorm8(131.0f) && m.o[3] == sample_unorm8(191.0f));
    }
    m = sample_machine();
    m.pa[3] = -0.625f;
    m.sa[LOD2_SA] = -2.0f;
    run_on_sim(&c, &m, 4);
}

/* A LOD in a temporary of its own, no modifiers, last used by the sample is read from that
 * register: the sample's result goes to another (the model flags a destination that is the LOD's
 * register). */
static void test_sample_lod_register(void)
{
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SPA(2)}},
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {SPA(0), SPA(1), SV(0)},
         .target = STATE_A},
        {.opcode = BYTE_OF(-1, 0), .source = {SV(1)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {SV(2)}},
    };
    struct machine m = sample_machine();
    struct sgx535_vertex_code c;
    m.pa[2] = 1.5f;
    c = run_sample(in, 4, 1, &m);
    CHECK(m.samples == 1 && c.temps >= 4);
}

/* A sample nothing reads waits at once, so that its register is free for the next value; its
 * smp is the third instruction (two moves) and the wdf the fourth. */
static void test_sample_unread(void)
{
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {SPA(0), SPA(1), SSA(LOD_SA)},
         .target = STATE_A},
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {SPA(2)}},
    };
    struct machine m = sample_machine();
    struct sgx535_vertex_code c = run_sample(in, 2, 1, &m);
    unsigned first = 0;
    CHECK(c.instruction_count == 6 && wdf_count(&c, &first) == 1 && first == 3 &&
          c.words[2u * 2u + 1u] >> 27 == 28u && m.o[0] == -0.5f);
}

/* A branch leaves with no sample in flight: the wdf comes before it although nothing has read
 * the texel, and the texel read at the join is whole whichever way the branch went. */
static void test_sample_branch(void)
{
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {SPA(0), SPA(1), SSA(LOD_SA)},
         .target = STATE_A},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .reg = 1, .source = {SPA(3)}},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {SPA(2), SSA(LOD_SA)},
         .condition = SGX535_VERTEX_GE},
        {.opcode = SGX535_VERTEX_BR,
         .output = -1,
         .condition = SGX535_VERTEX_UNLESS_P0,
         .target = 5},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .reg = 1, .source = {SPA(0)}},
        {.opcode = BYTE_OF(0, 0), .source = {SV(0)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 1, .source = {{SGX535_VERTEX_REGISTER, 0, 0, 0}}},
    };
    struct sgx535_vertex_code c;
    unsigned first = 0;
    for (unsigned side = 0; side < 2; side++) {
        struct machine m = sample_machine();
        m.pa[2] = side ? 2.0f : -0.5f; /* GE sa1: the add side runs, or the branch skips it */
        c = run_sample(in, 7, 2, &m);
        CHECK(m.o[0] == sample_unorm8(63.0f) && m.o[1] == (side ? 0.25f : 2.0f));
        m = sample_machine();
        m.pa[2] = side ? 2.0f : -0.5f;
        run_on_sim(&c, &m, 2);
    }
    /* moves, smp, then the register move and the test, the wdf, and the branch */
    CHECK(wdf_count(&c, &first) == 1 && first == 5 && c.words[2u * 6u + 1u] >> 27 == 31u);
}

/* A value live into a loop: the sample is issued before it, its texel is read by every round,
 * and the wait comes before the loop's first instruction, so that the back edge lands after it
 * and the loop does not repeat it. The accumulated byte 63/255 reaches 1.0 in five rounds. */
static void test_sample_loop(void)
{
    enum { TOP = 2 };
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {SPA(0), SPA(1), SSA(LOD_SA)},
         .target = STATE_A},
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .reg = 1, .source = {SSA(2)}, .uniform = 1},
        /* TOP */
        {.opcode = BYTE_OF(-1, 0), .source = {SV(0)}},
        {.opcode = SGX535_VERTEX_MAD,
         .output = -1,
         .reg = 1,
         .source = {SV(2), SSA(3), {SGX535_VERTEX_REGISTER, 0, 0, 0}}},
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {{SGX535_VERTEX_REGISTER, 0, 0, 0}, SSA(3)},
         .condition = SGX535_VERTEX_LT},
        {.opcode = SGX535_VERTEX_BR, .output = -1, .condition = SGX535_VERTEX_IF_P0, .target = TOP},
        {.opcode = SGX535_VERTEX_MOV, .output = 0, .source = {{SGX535_VERTEX_REGISTER, 0, 0, 0}}},
    };
    struct machine m = sample_machine();
    struct sgx535_vertex_code c;
    unsigned first = 0, br = 0;
    volatile float sum = 0.0f;
    int target;
    m.sa[2] = 0.0f;
    m.sa[3] = 1.0f;
    c = run_sample(in, 7, 1, &m);
    do {
        volatile float round = sample_unorm8(63.0f) * 1.0f;
        sum = round + sum;
    } while (sum < 1.0f);
    CHECK(m.o[0] == sum && m.o[0] > 1.0f);
    CHECK(wdf_count(&c, &first) == 1);
    br = find_branch(&c, first, &target);
    CHECK(target == (int)first + 1 && c.loop_instructions == br + 1u - (unsigned)target);
}

/* A branch over the sample lands after the wait the fall-through path makes. */
static void test_sample_target(void)
{
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_TEST,
         .output = -1,
         .source = {SPA(2), SSA(LOD_SA)},
         .condition = SGX535_VERTEX_GE},
        {.opcode = SGX535_VERTEX_BR, .output = -1, .condition = SGX535_VERTEX_IF_P0, .target = 3},
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {SPA(0), SPA(1), SSA(LOD_SA)},
         .target = STATE_A},
        {.opcode = BYTE_OF(0, 0), .source = {SV(2)}},
    };
    struct sgx535_vertex_code c;
    unsigned first = 0;
    int target;
    CHECK(sgx535_vertex_encode(in, 4, 1, &c) == SGX535_VERTEX_OK);
    /* test, br, mov, mov, smp, wdf, unpack: the branch lands on the unpack, past the wdf */
    CHECK(wdf_count(&c, &first) == 1 && first == 5 && find_branch(&c, 0, &target) == 1 &&
          target == 6);
}

/* A sample keeps .skipinv whatever its uniform flag says (the moves of its coordinates too);
 * the unpack that reads it loses it. */
static void test_sample_uniform(void)
{
    struct sgx535_vertex_instruction in[5];
    struct sgx535_vertex_code c;
    memcpy(in, one_sample, sizeof(in));
    in[0].uniform = in[1].uniform = 1;
    CHECK(sgx535_vertex_encode(in, 5, 4, &c) == SGX535_VERTEX_OK);
    for (unsigned k = 0; k < 4; k++)
        CHECK(c.words[2u * k + 1u] == sample_words[k].high);
    CHECK(c.words[9] == (sample_words[4].high & ~(UINT32_C(1) << 23)));
}

/* A refusal leaves the output unchanged. */
static void refused(const struct sgx535_vertex_instruction *in, enum sgx535_vertex_status status)
{
    struct sgx535_vertex_code c, before;
    memset(&c, 0x5a, sizeof(c));
    before = c;
    CHECK(sgx535_vertex_encode(in, 5, 4, &c) == status && !memcmp(&c, &before, sizeof(c)));
}
/* What the encoder refuses: a state outside the SA registers (sa0 is reserved, the three words
 * end at sa127), a sample that names an output, a texel read by anything but an unpack or a
 * move (an F32 plane's dword), and an unpack of a value that is not a texel or of a constant. */
static void test_sample_refusals(void)
{
    struct sgx535_vertex_instruction in[5];
    struct sgx535_vertex_code c;
    memcpy(in, one_sample, sizeof(in));
    in[0].target = 0;
    refused(in, SGX535_VERTEX_INVALID);
    in[0].target = SGX535_VERTEX_CONSTANTS - 2u; /* sa126..sa128 */
    refused(in, SGX535_VERTEX_INVALID);
    in[0].target = SGX535_VERTEX_CONSTANTS - 3u; /* sa125..sa127 */
    CHECK(sgx535_vertex_encode(in, 5, 4, &c) == SGX535_VERTEX_OK);
    memcpy(in, one_sample, sizeof(in));
    in[0].output = 0; /* a sample defines a value */
    in[1].output = -1;
    in[2].output = 1;
    refused(in, SGX535_VERTEX_INVALID);
    memcpy(in, one_sample, sizeof(in));
    in[1] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MAD, .output = 0, .source = {SV(0), SSA(1), SSA(1)}};
    refused(in, SGX535_VERTEX_INVALID); /* a texel is no F32 operand */
    in[1] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MOV, .output = 0, .source = {SV(0)}}; /* an F32 plane's dword */
    CHECK(sgx535_vertex_encode(in, 5, 4, &c) == SGX535_VERTEX_OK);
    memcpy(in, one_sample, sizeof(in));
    in[1] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_UNPACK_F16, .output = 0, .source = {SPA(0)}};
    in[0].output = -1;
    CHECK(sgx535_vertex_encode(in, 5, 4, &c) == SGX535_VERTEX_OK); /* an F16 half of PA */
    in[1].source[0] = (struct sgx535_vertex_source)SV(0);
    in[1].condition = 2; /* a dword has two halves */
    refused(in, SGX535_VERTEX_INVALID);
    memcpy(in, one_sample, sizeof(in));
    in[0] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SPA(0)}}; /* an F32 is no texel */
    refused(in, SGX535_VERTEX_INVALID);
    memcpy(in, one_sample, sizeof(in));
    in[1].source[0] = (struct sgx535_vertex_source)SSA(1); /* nor an SA word */
    refused(in, SGX535_VERTEX_INVALID);
}

/* A clip distance on SGX545: fdpc.repeat4 over the distance and three zeros, the sum in the third
 * dword behind the destination that it names; a point's size behind the distances. */
static void test_clip_545(void)
{
    uint8_t full[SGX535_VERTEX_INPUTS];
    static const struct sgx535_vertex_tc tc[] = {{32, 2, 0, 0, 0},
                                                 {SGX535_VERTEX_POINT_SIZE, 1, 0, 0, 0}};
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code c;
    static struct sgx535_sim sim;
    unsigned phases = 0, planes = 0;
    memset(full, 4, sizeof(full));
    memset(&p, 0, sizeof(p));
    p.core = SGX_USE_SGX545;
    p.zero = 1, p.one = 2, p.constant_count = 3;
    p.has_position = true;
    struct sgx535_vertex_nir_output *set = output(&p, 0, 32, 3, false),
                                    *dist = output(&p, 1, SGX535_VERTEX_CLIP_DIST0, 15, false);
    for (uint16_t r = 0; r < 4; r++) {
        p.position[r] = (struct sgx535_vertex_source)SPA(r);
        set->source[r] = (struct sgx535_vertex_source)SPA(4 + r);
        dist->source[r] = (struct sgx535_vertex_source)SPA(8 + r);
    }
    dist->source[3].negate = true;
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 2, 0x0a, &c) == SGX535_VERTEX_OK);
    memset(&sim, 0, sizeof(sim));
    sim.sa[2] = 0x3f800000u;
    for (unsigned v = 0; v < 4; v++)
        for (unsigned r = 0; r < 12; r++)
            sim.pixel[v].pa[r] = sgx535_sim_bits((float)(v * 16u + r) - 20.0f);
    sgx535_sim_core = 545;
    CHECK(sgx535_sim_run_phases(&sim, c.words, c.instruction_count, c.temps, &phases));
    sgx535_sim_core = 535;
    for (unsigned v = 0; v < 4; v++) {
        const uint32_t *const o = sim.pixel[v].o, *const pa = sim.pixel[v].pa;
        CHECK(!memcmp(o, pa, 6u * 4u) && o[6] == pa[9] && o[8] == 0x3f800000u);
        CHECK(sgx535_sim_f32(o[7]) == -sgx535_sim_f32(pa[11]));
    }
    for (uint32_t i = 0; i < c.instruction_count; i++) {
        const uint32_t lo = c.words[2u * i], hi = c.words[2u * i + 1u];
        if (hi >> 27 != 2u)
            continue;
        /* the flag and its plane, the dword that is named, four terms */
        CHECK((lo >> 14 & 15u) == (planes << 1 | 1u) && (lo >> 21 & 127u) == 3u + planes);
        CHECK((hi >> 21 & 1u) && (hi >> 12 & 3u) == 3u);
        planes++;
    }
    CHECK(planes == 2);
    /* without a point's size, which has no entry among the ten that a vertex's sizes have */
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 1, 0x02, &c) == SGX535_VERTEX_OK);
    struct sgx535_vertex_tc many[SGX535_VERTEX_LINK_TCS];
    for (unsigned t = 0; t < SGX535_VERTEX_LINK_TCS; t++)
        many[t] = (struct sgx535_vertex_tc){(uint16_t)(32 + t), 1, 0, 0, 0};
    many[9] = tc[1];
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 10, 0x0f, &c) == SGX535_VERTEX_OK);
    many[9] = many[8], many[10] = tc[1];
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 11, 0, &c) == SGX535_VERTEX_OK);
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 11, 1, &c) == SGX535_VERTEX_UNSUPPORTED);
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 10, 1, &c) == SGX535_VERTEX_UNSUPPORTED);
    p.core = SGX_USE_SGX535;
    CHECK(sgx535_vertex_nir_link_clip(&p, full, many, 11, 1, &c) == SGX535_VERTEX_OK);
    /* a distance that has no room for the terms before it */
    const struct sgx535_vertex_instruction low[] = {
        {.opcode = SGX535_VERTEX_MOV, .source = {SPA(0)}},
        {.opcode = SGX535_VERTEX_CLIP, .output = 1, .source = {SPA(1)}}};
    CHECK(sgx535_vertex_encode_within(SGX_USE_SGX545, low, 2, 2, SGX535_VERTEX_USUAL_TEMPS,
                                      SGX535_VERTEX_MAX_CODE, NULL, &c) != SGX535_VERTEX_OK);
}

/* The sample's temporaries: u and v in two consecutive ones, the texel in a third, and the
 * LOD's if it has modifiers. With the registers holding 44 of the 48, two samples one after
 * the other fit only if the first one's coordinates were released (3 + 3 - 2 = 4); with 45
 * the second one is out of temporaries and the program is refused whole. */
static void test_sample_temporaries(void)
{
    struct sgx535_vertex_instruction in[8] = {
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SPA(0)}, .reg = 44},
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {SPA(0), SPA(1), SSA(LOD_SA)},
         .target = STATE_A},
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {SPA(1), SPA(0), SSA(LOD_SA)},
         .target = STATE_B},
        {.opcode = BYTE_OF(0, 0), .source = {SV(1)}},
        {.opcode = BYTE_OF(1, 0), .source = {SV(2)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 2, .source = {{SGX535_VERTEX_REGISTER, 0, 0, 43}}},
    };
    struct sgx535_vertex_code c, before;
    struct machine m = sample_machine();
    c = run_sample(in, 6, 3, &m);
    CHECK(c.temps == 48);
    CHECK(m.o[0] == sample_unorm8(63.0f) && m.o[1] == sample_unorm8(191.0f) && m.o[2] == 0.25f);
    in[0].reg = 45;
    in[5].source[0].index = 44;
    memset(&c, 0x33, sizeof(c));
    before = c;
    CHECK(sgx535_vertex_encode(in, 6, 3, &c) == SGX535_VERTEX_RANGE &&
          !memcmp(&c, &before, sizeof(c)));
}

/* Random programs of arithmetic, samples (a third of them cube reads, a third with the LOD
 * cutoff) of the two samplers and unpacks of the last four texels, with modifiers on every
 * operand: the encoded words give each
 * output exactly as the IR evaluated directly, and the model stops a texel read or a register
 * written early. */
static void test_sample_random(void)
{
    static struct sgx535_vertex_instruction in[SGX535_VERTEX_MAX_INSTRUCTIONS];
    static int values[SGX535_VERTEX_MAX_INSTRUCTIONS], texels[SGX535_VERTEX_MAX_INSTRUCTIONS];
    unsigned samples = 0;
    for (unsigned trial = 0; trial < 1500; trial++) {
        const uint32_t outputs = 1u + rnd(8), body = 2u + rnd(60);
        uint32_t count = 0, defined = 0, sampled = 0, next = 0;
        random_attributes = trial & 1u ? 96 : SGX535_VERTEX_ATTRIBUTES;
        bool written[8] = {false};
        struct machine m = sample_machine(), model;
        struct sgx535_vertex_code c;
        for (uint32_t i = 0; i < body + outputs; i++) {
            struct sgx535_vertex_instruction *x = &in[count];
            const bool out = i >= body;
            const uint32_t kind = rnd(5);
            memset(x, 0, sizeof(*x));
            x->output = -1;
            if (kind == 2 && !out) {
                const bool cube = rnd(3) == 0;
                x->opcode = cube ? SGX535_VERTEX_SAMPLE_CUBE : SGX535_VERTEX_SAMPLE;
                for (unsigned k = 0; k < (cube ? 4u : 3u); k++)
                    x->source[k] = random_source(defined, values, true);
                x->target = rnd(2) ? STATE_A : STATE_B;
                x->condition = rnd(3) == 0; /* with the LOD cutoff */
            } else if (kind >= 3 && sampled) {
                const unsigned window = sampled < 4u ? sampled : 4u;
                x->opcode = (uint8_t)SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_U8_UNORM, rnd(4));
                x->source[0] = (struct sgx535_vertex_source){
                    SGX535_VERTEX_VALUE, 0, 0, (uint16_t)texels[sampled - 1u - rnd(window)]};
            } else {
                x->opcode = (uint8_t)(rnd(2) ? SGX535_VERTEX_MAD : SGX535_VERTEX_MIN);
                for (unsigned k = 0; k < (x->opcode == SGX535_VERTEX_MAD ? 3u : 2u); k++)
                    x->source[k] = random_source(defined, values, true);
            }
            if (out) {
                while (written[next])
                    next++;
                written[next] = true;
                x->output = (int8_t)next;
            } else if (x->opcode == SGX535_VERTEX_SAMPLE || x->opcode == SGX535_VERTEX_SAMPLE_CUBE)
                texels[sampled++] = (int)count;
            else
                values[defined++] = (int)count;
            count++;
        }
        CHECK(sgx535_vertex_encode(in, count, outputs, &c) == SGX535_VERTEX_OK);
        model = m;
        evaluate(in, count, &model);
        m.tolerate = true;
        run(&c, &m);
        CHECK(!m.error);
        samples += m.samples;
        for (uint32_t o = 0; o < outputs; o++)
            CHECK(!memcmp(&m.o[o], &model.o[o], 4) ||
                  (m.o[o] != m.o[o] && model.o[o] != model.o[o]));
        m = sample_machine();
        if (random_attributes == 96)
            same_on_545(in, count, outputs, &c, &m);
    }
    random_attributes = SGX535_VERTEX_ATTRIBUTES;
    CHECK(samples > 9000); /* about a fifth of the instructions */
}

/* ---- cube maps: SAMPLE_CUBE, smp3d (UVS) on three consecutive coordinate temporaries ---- */

/* The fixture's cube read has r in pa2 (the sample machine's is negative, which clamps). */
static struct machine cube_machine(void)
{
    struct machine m = sample_machine();
    m.pa[2] = 0.625f;
    return m;
}
/* One cube sample of sampler A (direction pa0, pa1, pa2; LOD sa1) with its four bytes read in GL
 * order: three moves of the direction into r0..r2, the smp3d with its texel in r3, one wdf. */
static const struct golden_word cube_words[] = {
    {0xa0000000u, 0x28a10000u, "mov.skipinv r0, pa0"},
    {0xa0200080u, 0x28a10000u, "mov.skipinv r1, pa1"},
    {0xa0400100u, 0x28a10000u, "mov.skipinv r2, pa2"},
    {0xf0600201u, 0xe0801a00u, "smp3dreplace.skipinv r3, r0, sa4, sa1, drc0"},
    {0x00000000u, 0xf9200000u, "wdf drc0"},
    {0x20060180u, 0x40a101bdu, "unpckf32u8.skipinv.scale o0, r3.2, #0.0, nearest"},
    {0x20250180u, 0x40a101bdu, "unpckf32u8.skipinv.scale o1, r3.1, #0.0, nearest"},
    {0x20440180u, 0x40a101bdu, "unpckf32u8.skipinv.scale o2, r3.0, #0.0, nearest"},
    {0x20670180u, 0x40a101bdu, "unpckf32u8.skipinv.scale o3, r3.3, #0.0, nearest"},
};
#define CUBE_WORDS (sizeof(cube_words) / sizeof(*cube_words))
static const struct sgx535_vertex_instruction one_cube[] = {
    {.opcode = SGX535_VERTEX_SAMPLE_CUBE,
     .output = -1,
     .source = {SPA(0), SPA(1), SPA(2), SSA(LOD_SA)},
     .target = STATE_A},
    {.opcode = BYTE_OF(0, 2), .source = {SV(0)}},
    {.opcode = BYTE_OF(1, 1), .source = {SV(0)}},
    {.opcode = BYTE_OF(2, 0), .source = {SV(0)}},
    {.opcode = BYTE_OF(3, 3), .source = {SV(0)}},
};
/* The words differ from the 2D read's in the third move, the destination (r3, the fourth
 * temporary: the direction's three stay busy while the texel is allocated) and CDIM 2; the
 * texel's bytes are s, t, r and the LOD with the sampler. */
static void test_sample_cube(void)
{
    struct machine m = cube_machine();
    struct sgx535_vertex_code c = run_sample(one_cube, 5, 4, &m);
    CHECK(c.instruction_count == CUBE_WORDS + 1u && c.temps == 4 && !c.loop_instructions);
    for (unsigned k = 0; k < CUBE_WORDS; k++)
        CHECK(c.words[2u * k] == cube_words[k].low && c.words[2u * k + 1u] == cube_words[k].high);
    check_text(&c, cube_words, CUBE_WORDS);
    CHECK(m.samples == 1u);
    /* s = 0.25, t = 0.75, r = 0.625, LOD 1.5 and sampler 3: bytes 63, 191, 159 and 27, read as
     * bytes 2, 1, 0 and 3 */
    CHECK(m.o[0] == sample_unorm8(159.0f) && m.o[1] == sample_unorm8(191.0f) &&
          m.o[2] == sample_unorm8(63.0f) && m.o[3] == sample_unorm8(27.0f));
    m = cube_machine();
    run_on_sim(&c, &m, 4);
    /* the words of a 2D read differ only where a cube's do */
    {
        struct sgx535_vertex_instruction in[5];
        struct sgx535_vertex_code d;
        memcpy(in, one_cube, sizeof(in));
        in[0].opcode = SGX535_VERTEX_SAMPLE;
        in[0].source[2] = in[0].source[3];
        memset(&in[0].source[3], 0, sizeof(in[0].source[3]));
        CHECK(sgx535_vertex_encode(in, 5, 4, &d) == SGX535_VERTEX_OK);
        CHECK(d.instruction_count == SAMPLE_WORDS + 1u);
        for (unsigned k = 0; k < SAMPLE_WORDS; k++)
            CHECK(d.words[2u * k] == sample_words[k].low &&
                  d.words[2u * k + 1u] == sample_words[k].high);
    }
}

/* A cube read and a 2D one in turn, the cube's operands with modifiers on the direction (|pa2|,
 * -pa3) and on the LOD (-sa12: a fifth temporary): the second sample waits for the first, and the
 * cube's texel is read after the second was issued. */
static void test_sample_cube_two(void)
{
    static const struct sgx535_vertex_instruction in[] = {
        {.opcode = SGX535_VERTEX_SAMPLE_CUBE,
         .output = -1,
         .source = {SPA(1),
                    {SGX535_VERTEX_ATTRIBUTE, 0, 1, 2},
                    {SGX535_VERTEX_ATTRIBUTE, 1, 0, 3},
                    {SGX535_VERTEX_CONSTANT, 1, 0, LOD2_SA}},
         .target = STATE_B},
        {.opcode = SGX535_VERTEX_SAMPLE,
         .output = -1,
         .source = {SPA(0), SPA(1), SSA(LOD_SA)},
         .target = STATE_A},
        {.opcode = BYTE_OF(-1, 0), .source = {SV(0)}},
        {.opcode = BYTE_OF(-1, 1), .source = {SV(1)}},
        {.opcode = SGX535_VERTEX_MAD, .output = 0, .source = {SV(2), SV(3), SPA(0)}},
        {.opcode = BYTE_OF(1, 2), .source = {SV(0)}},
        {.opcode = BYTE_OF(2, 3), .source = {SV(1)}},
        {.opcode = BYTE_OF(3, 1), .source = {SV(0)}},
        {.opcode = BYTE_OF(4, 3), .source = {SV(0)}},
    };
    struct machine m = sample_machine();
    struct sgx535_vertex_code c;
    unsigned first = 0;
    m.pa[3] = -0.625f;
    m.sa[LOD2_SA] = -2.0f;
    c = run_sample(in, 9, 5, &m);
    /* four moves (the LOD's too), the smp3d, the wdf, two moves and the 2D smp */
    CHECK(wdf_count(&c, &first) == 2 && first == 5 && c.words[2u * 4u + 1u] >> 27 == 28u &&
          c.words[2u * 8u + 1u] >> 27 == 28u);
    CHECK(c.temps == 5);
    /* the cube of sampler B at (0.75, |-0.5|, 0.625), LOD 2: bytes [191, 127, 159, 41]; the 2D
     * read of sampler A at (0.25, 0.75), LOD 1.5: [63, 191, 27, 131] */
    {
        volatile float product = sample_unorm8(191.0f) * sample_unorm8(191.0f);
        CHECK(m.o[0] == (float)(product + 0.25f) && m.o[1] == sample_unorm8(159.0f) &&
              m.o[2] == sample_unorm8(131.0f) && m.o[3] == sample_unorm8(127.0f) &&
              m.o[4] == sample_unorm8(41.0f));
    }
    m = sample_machine();
    m.pa[3] = -0.625f;
    m.sa[LOD2_SA] = -2.0f;
    run_on_sim(&c, &m, 5);
}

/* ---- the LOD cutoff: CONDITION 1 reads the LOD as -1.0 unless it is above 0.5 ---- */

/* The words of the 2D read of one_sample with the cutoff: the LOD moved into r2 (the fourth
 * temporary comes before the texel's, r3), 2 * LOD in r3, p0 = (2 * LOD - 1.0 <= 0), r2 = -1.0
 * under p0, then the smp on r2. */
static const struct golden_word cutoff_words[] = {
    {0xa0000000u, 0x28a10000u, "mov.skipinv r0, pa0"},
    {0xa0200080u, 0x28a10000u, "mov.skipinv r1, pa1"},
    {0xe0400080u, 0x28a10000u, "mov.skipinv r2, sa1"},
    {0x40609a02u, 0x00a20000u, "fmad.skipinv r3, r2, c52, r2"},
    {0x100381b4u, 0x48891501u, "fsub.skipinv.testnoz.chan0 !c0, p0, r3, c52"},
    {0x50401a34u, 0x19a30228u, "p0 fmax.skipinv r2, c52.neg, c52.neg"},
    {0xc0600202u, 0xe0801600u, "smp2dreplace.skipinv r3, r0, sa4, r2, drc0"},
    {0x00000000u, 0xf9200000u, "wdf drc0"},
    {0x20060180u, 0x40a101bdu, "unpckf32u8.skipinv.scale o0, r3.2, #0.0, nearest"},
    {0x20250180u, 0x40a101bdu, "unpckf32u8.skipinv.scale o1, r3.1, #0.0, nearest"},
    {0x20440180u, 0x40a101bdu, "unpckf32u8.skipinv.scale o2, r3.0, #0.0, nearest"},
    {0x20670180u, 0x40a101bdu, "unpckf32u8.skipinv.scale o3, r3.3, #0.0, nearest"},
};
#define CUTOFF_WORDS (sizeof(cutoff_words) / sizeof(*cutoff_words))
/* The texel's LOD byte of SAMPLER (A is 3, B 9) at LOD, as the fixture makes it. */
static float lod_byte(unsigned sampler, float lod)
{
    return sample_unorm8(clamped_byte(16.0f * lod + (float)sampler));
}
static float lod_byte_a(float lod)
{
    return lod_byte(SAMPLER_A, lod);
}
/* GL's rule for the LOD the texture unit gets: magnification (-1.0) up to 0.5. */
static float unit_lod(float lod)
{
    return lod > 0.5f ? lod : -1.0f;
}
static void test_sample_cutoff(void)
{
    static const float lods[] = {-2.0f,      -0.0f, 0.0f, 0.25f, 0.375f, 0.5f,
                                 0.5000001f, 0.75f, 1.5f, 3.0f,  1e30f,  HUGE_VALF};
    struct sgx535_vertex_instruction in[5];
    struct sgx535_vertex_code c, plain;
    struct machine m;
    memcpy(in, one_sample, sizeof(in));
    CHECK(sgx535_vertex_encode(in, 5, 4, &plain) == SGX535_VERTEX_OK);
    in[0].condition = 1;
    m = sample_machine();
    c = run_sample(in, 5, 4, &m);
    /* the plain read's words with the LOD's move and three instructions ahead of the smp, and
     * the smp now reading the move's register (r2) with its result in r3 */
    CHECK(c.instruction_count == plain.instruction_count + 4u && c.temps == 4 &&
          !c.loop_instructions);
    for (unsigned k = 0; k < 2; k++)
        CHECK(c.words[2u * k] == plain.words[2u * k] &&
              c.words[2u * k + 1u] == plain.words[2u * k + 1u]);
    for (unsigned k = 0; k < CUTOFF_WORDS; k++)
        CHECK(c.words[2u * k] == cutoff_words[k].low &&
              c.words[2u * k + 1u] == cutoff_words[k].high);
    check_text(&c, cutoff_words, CUTOFF_WORDS);
    CHECK(wdf_count(&c, NULL) == 1u);
    m = sample_machine();
    run_on_sim(&c, &m, 4);
    /* the LOD as GL has it: up to 0.5 the unit reads -1.0 (byte 0), above it the LOD itself */
    for (unsigned k = 0; k < sizeof(lods) / sizeof(*lods); k++) {
        m = sample_machine();
        m.sa[LOD_SA] = lods[k];
        c = run_sample(in, 5, 4, &m);
        CHECK(m.o[2] == sample_unorm8(63.0f) && m.o[1] == sample_unorm8(191.0f));
        CHECK(m.o[0] == lod_byte_a(unit_lod(lods[k])));
        m = sample_machine();
        m.sa[LOD_SA] = lods[k];
        run_on_sim(&c, &m, 4);
        /* without the flag the unit gets the LOD as it is */
        m = sample_machine();
        m.sa[LOD_SA] = lods[k];
        m.tolerate = true;
        run(&plain, &m);
        CHECK(!m.error && m.o[0] == lod_byte_a(lods[k]));
    }
    CHECK(lod_byte_a(unit_lod(0.5f)) == 0.0f && lod_byte_a(unit_lod(0.5000001f)) > 0.0f);
    /* a LOD with modifiers goes through the same move (-sa1, |sa1|) */
    for (unsigned neg = 0; neg < 2; neg++) {
        const float values[] = {0.75f, -0.75f, 0.25f, -0.25f, -1.5f};
        for (unsigned k = 0; k < sizeof(values) / sizeof(*values); k++) {
            const float lod = neg ? -values[k] : absolute(values[k]);
            m = sample_machine();
            in[0].source[2] = (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, (uint8_t)neg,
                                                            (uint8_t)!neg, LOD_SA};
            m.sa[LOD_SA] = values[k];
            c = run_sample(in, 5, 4, &m);
            CHECK(c.instruction_count == plain.instruction_count + 4u && c.temps == 4);
            CHECK(m.o[0] == lod_byte_a(unit_lod(lod)));
        }
    }
    /* a LOD in a temporary, a PA register and a negated attribute: any first factor of the
     * sum is a temporary */
    for (unsigned kind = 0; kind < 2; kind++) {
        static const struct sgx535_vertex_instruction with_value[] = {
            {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SSA(LOD_SA)}},
            {.opcode = SGX535_VERTEX_SAMPLE,
             .output = -1,
             .source = {SPA(0), SPA(1), SV(0)},
             .target = STATE_A,
             .condition = 1},
            {.opcode = BYTE_OF(0, 2), .source = {SV(1)}},
        };
        struct sgx535_vertex_instruction v[3];
        memcpy(v, with_value, sizeof(v));
        if (kind)
            v[1].source[2] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 3};
        for (unsigned k = 0; k < sizeof(lods) / sizeof(*lods); k++) {
            m = sample_machine();
            m.sa[LOD_SA] = lods[k];
            m.pa[3] = lods[k];
            c = run_sample(v, 3, 1, &m);
            CHECK(m.o[0] == lod_byte_a(unit_lod(lods[k])));
        }
    }
    /* a sample that is not flagged is unchanged by the others in the program: the second of
     * two keeps the plain read's words */
    if (POULSBACK_SELFCHECK) {
        memcpy(in, one_sample, sizeof(in));
        in[0].condition = 2;
        refused(in, SGX535_VERTEX_INVALID);
    }
}

/* The cube read with the cutoff: the direction in r0..r2, the LOD in r3, the texel in r4. */
static const struct golden_word cube_cutoff_words[] = {
    {0xa0000000u, 0x28a10000u, "mov.skipinv r0, pa0"},
    {0xa0200080u, 0x28a10000u, "mov.skipinv r1, pa1"},
    {0xa0400100u, 0x28a10000u, "mov.skipinv r2, pa2"},
    {0xe0600080u, 0x28a10000u, "mov.skipinv r3, sa1"},
    {0x4080da03u, 0x00a20000u, "fmad.skipinv r4, r3, c52, r3"},
    {0x10038234u, 0x48891501u, "fsub.skipinv.testnoz.chan0 !c0, p0, r4, c52"},
    {0x50601a34u, 0x19a30228u, "p0 fmax.skipinv r3, c52.neg, c52.neg"},
    {0xc0800203u, 0xe0801a00u, "smp3dreplace.skipinv r4, r0, sa4, r3, drc0"},
    {0x00000000u, 0xf9200000u, "wdf drc0"},
    {0x20060200u, 0x40a101bdu, "unpckf32u8.skipinv.scale o0, r4.2, #0.0, nearest"},
    {0x20250200u, 0x40a101bdu, "unpckf32u8.skipinv.scale o1, r4.1, #0.0, nearest"},
    {0x20440200u, 0x40a101bdu, "unpckf32u8.skipinv.scale o2, r4.0, #0.0, nearest"},
    {0x20670200u, 0x40a101bdu, "unpckf32u8.skipinv.scale o3, r4.3, #0.0, nearest"},
};
#define CUBE_CUTOFF_WORDS (sizeof(cube_cutoff_words) / sizeof(*cube_cutoff_words))
static void test_sample_cube_cutoff(void)
{
    static const float lods[] = {-2.0f, 0.0f, 0.25f, 0.375f, 0.5f, 0.5000001f, 0.75f, 1.5f, 3.0f};
    struct sgx535_vertex_instruction in[5];
    struct sgx535_vertex_code c, plain;
    struct machine m = cube_machine();
    memcpy(in, one_cube, sizeof(in));
    CHECK(sgx535_vertex_encode(in, 5, 4, &plain) == SGX535_VERTEX_OK);
    in[0].condition = 1;
    c = run_sample(in, 5, 4, &m);
    CHECK(c.instruction_count == plain.instruction_count + 4u && c.temps == 5 &&
          !c.loop_instructions);
    for (unsigned k = 0; k < CUBE_CUTOFF_WORDS; k++)
        CHECK(c.words[2u * k] == cube_cutoff_words[k].low &&
              c.words[2u * k + 1u] == cube_cutoff_words[k].high);
    check_text(&c, cube_cutoff_words, CUBE_CUTOFF_WORDS);
    m = cube_machine();
    run_on_sim(&c, &m, 4);
    /* the cube's last byte is the LOD with the sampler (A: 3) */
    for (unsigned k = 0; k < sizeof(lods) / sizeof(*lods); k++) {
        m = cube_machine();
        m.sa[LOD_SA] = lods[k];
        c = run_sample(in, 5, 4, &m);
        CHECK(m.o[3] == lod_byte_a(unit_lod(lods[k])) && m.o[2] == sample_unorm8(63.0f));
        m = cube_machine();
        m.sa[LOD_SA] = lods[k];
        run_on_sim(&c, &m, 4);
    }
    /* a negated LOD: the same move, the same instruction count */
    in[0].source[3].negate = 1;
    m = cube_machine();
    m.sa[LOD_SA] = -0.75f;
    c = run_sample(in, 5, 4, &m);
    CHECK(c.instruction_count == plain.instruction_count + 4u && m.o[3] == lod_byte_a(0.75f));
    m = cube_machine();
    m.sa[LOD_SA] = 0.75f;
    run_sample(in, 5, 4, &m);
    CHECK(m.o[3] == 0.0f);
}

/* The cutoff costs the fourth temporary a cube read without modifiers does not need: with the
 * registers holding 43 of the 48, a flagged cube sample (direction 3, LOD, texel) fits; with 44
 * the program is refused whole, as the unflagged one fits. */
static void test_sample_cutoff_temporaries(void)
{
    struct sgx535_vertex_instruction in[4] = {
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SPA(0)}, .reg = 43},
        {.opcode = SGX535_VERTEX_SAMPLE_CUBE,
         .output = -1,
         .source = {SPA(0), SPA(1), SPA(2), SSA(LOD_SA)},
         .target = STATE_A,
         .condition = 1},
        {.opcode = BYTE_OF(0, 0), .source = {SV(1)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 1, .source = {{SGX535_VERTEX_REGISTER, 0, 0, 42}}},
    };
    struct sgx535_vertex_code c, before;
    struct machine m = cube_machine();
    c = run_sample(in, 4, 2, &m);
    CHECK(c.temps == 48 && m.o[0] == sample_unorm8(63.0f));
    in[0].reg = 44;
    in[3].source[0].index = 43;
    memset(&c, 0x33, sizeof(c));
    before = c;
    CHECK(sgx535_vertex_encode(in, 4, 2, &c) == SGX535_VERTEX_RANGE &&
          !memcmp(&c, &before, sizeof(c)));
    in[1].condition = 0;
    m = cube_machine();
    c = run_sample(in, 4, 2, &m);
    CHECK(c.temps == 48);
}

/* A cube sample takes four temporaries (the direction and the texel) and a fifth for a LOD with
 * modifiers; the direction's three are free again after it. With the registers holding 43 of the
 * 48, two cube samples one after the other fit (1 + 4 = 5); with 44 the second is out of
 * temporaries and the program is refused whole, as a LOD with modifiers is with 44 for the
 * first. */
static void test_sample_cube_temporaries(void)
{
    struct sgx535_vertex_instruction in[6] = {
        {.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SPA(0)}, .reg = 43},
        {.opcode = SGX535_VERTEX_SAMPLE_CUBE,
         .output = -1,
         .source = {SPA(0), SPA(1), SPA(2), SSA(LOD_SA)},
         .target = STATE_A},
        {.opcode = SGX535_VERTEX_SAMPLE_CUBE,
         .output = -1,
         .source = {SPA(1), SPA(0), SPA(2), SSA(LOD_SA)},
         .target = STATE_B},
        {.opcode = BYTE_OF(0, 0), .source = {SV(1)}},
        {.opcode = BYTE_OF(1, 0), .source = {SV(2)}},
        {.opcode = SGX535_VERTEX_MOV, .output = 2, .source = {{SGX535_VERTEX_REGISTER, 0, 0, 42}}},
    };
    struct sgx535_vertex_code c, before;
    struct machine m = cube_machine();
    c = run_sample(in, 6, 3, &m);
    CHECK(c.temps == 48);
    CHECK(m.o[0] == sample_unorm8(63.0f) && m.o[1] == sample_unorm8(191.0f) && m.o[2] == 0.25f);
    in[0].reg = 44;
    in[5].source[0].index = 43;
    memset(&c, 0x33, sizeof(c));
    before = c;
    CHECK(sgx535_vertex_encode(in, 6, 3, &c) == SGX535_VERTEX_RANGE &&
          !memcmp(&c, &before, sizeof(c)));
    /* one cube sample with 44 registers: four temporaries, but not the fifth of a negated LOD */
    in[1].source[3].negate = 1;
    in[2] = (struct sgx535_vertex_instruction){
        .opcode = BYTE_OF(0, 0), .source = {SV(1)}}; /* the one sample's byte, in output 0 */
    in[3] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MOV, .output = 1, .source = {{SGX535_VERTEX_REGISTER, 0, 0, 43}}};
    in[0].reg = 44;
    memset(&c, 0x33, sizeof(c));
    before = c;
    CHECK(sgx535_vertex_encode(in, 4, 2, &c) == SGX535_VERTEX_RANGE &&
          !memcmp(&c, &before, sizeof(c)));
    in[1].source[3].negate = 0;
    m = cube_machine();
    c = run_sample(in, 4, 2, &m);
    CHECK(c.temps == 48 && m.o[0] == sample_unorm8(63.0f));
}

/* A cube sample keeps .skipinv whatever its uniform flag says (the three moves too); the unpack
 * that reads it loses it. */
static void test_sample_cube_uniform(void)
{
    struct sgx535_vertex_instruction in[5];
    struct sgx535_vertex_code c;
    memcpy(in, one_cube, sizeof(in));
    in[0].uniform = in[1].uniform = 1;
    CHECK(sgx535_vertex_encode(in, 5, 4, &c) == SGX535_VERTEX_OK);
    for (unsigned k = 0; k < 5; k++)
        CHECK(c.words[2u * k + 1u] == cube_words[k].high);
    CHECK(c.words[11] == (cube_words[5].high & ~(UINT32_C(1) << 23)));
}

/* What the encoder refuses of a cube read as of a 2D one: a state outside the SA registers, an
 * output of its own, a texel read by anything but an unpack; and a 2D read with a fourth source. */
static void test_sample_cube_refusals(void)
{
    struct sgx535_vertex_instruction in[5];
    struct sgx535_vertex_code c;
    memcpy(in, one_cube, sizeof(in));
    in[0].target = 0;
    refused(in, SGX535_VERTEX_INVALID);
    in[0].target = SGX535_VERTEX_CONSTANTS - 2u;
    refused(in, SGX535_VERTEX_INVALID);
    in[0].target = SGX535_VERTEX_CONSTANTS - 3u;
    CHECK(sgx535_vertex_encode(in, 5, 4, &c) == SGX535_VERTEX_OK);
    memcpy(in, one_cube, sizeof(in));
    in[0].output = 0;
    in[1].output = -1;
    in[2].output = 1;
    refused(in, SGX535_VERTEX_INVALID);
    memcpy(in, one_cube, sizeof(in));
    in[0].reg = 1; /* a sample is no register write */
    refused(in, SGX535_VERTEX_INVALID);
    /* nor is a sample that nothing reads one that names an output or a register */
    for (unsigned k = 1; k < 5; k++)
        in[k] = (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MOV,
                                                   .output = k < 4 ? (int8_t)k : -1,
                                                   .source = {SPA((uint16_t)k)}};
    in[0].reg = 0;
    in[0].output = 0;
    refused(in, SGX535_VERTEX_INVALID);
    in[0].output = -1;
    in[0].reg = 1;
    refused(in, SGX535_VERTEX_INVALID);
    memcpy(in, one_cube, sizeof(in));
    in[1] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MAX, .output = 0, .source = {SV(0), SPA(0)}};
    refused(in, SGX535_VERTEX_INVALID); /* a texel is no F32 operand */
    memcpy(in, one_cube, sizeof(in));
    in[0].source[3].index = SGX535_VERTEX_CONSTANTS; /* a LOD past the SA registers */
    refused(in, SGX535_VERTEX_RANGE);
    memcpy(in, one_cube, sizeof(in));
    in[0].opcode = SGX535_VERTEX_SAMPLE; /* the 2D read has three sources: no fourth */
    in[0].source[2] = in[0].source[3];
    refused(in, SGX535_VERTEX_INVALID);
    memset(&in[0].source[3], 0, sizeof(in[0].source[3]));
    CHECK(sgx535_vertex_encode(in, 5, 4, &c) == SGX535_VERTEX_OK);
}

/* The link of a texture read: a SAMPLE of sampler A (coordinates pa0, pa1, LOD sa3, the three
 * state words sa4..sa6) and its four CHANNELs, which the link turns into the unpack of the
 * byte the sampler's form reads each component from, or a move of 0.0 or 1.0. With TWO a
 * second sample of sampler B (pa1, pa0, sa8..sa10) and four more CHANNELs follow, and each
 * sampler's four components are one varying (32, 33) after the position. */
enum { TEXEL_LOD = 3 };
static void texel_program(struct sgx535_vertex_nir_program *p, bool two)
{
    memset(p, 0, sizeof(*p));
    p->zero = 1;
    p->one = 2;
    p->constant_count = 11;
    p->has_position = true;
    p->constant[TEXEL_LOD].kind = SGX535_VERTEX_WORD;
    for (unsigned k = 0; k < 3; k++) {
        p->constant[STATE_A + k] =
            (struct sgx535_vertex_constant){SGX535_VERTEX_TEXTURE, SAMPLER_A << 2 | k};
        p->constant[STATE_B + k] =
            (struct sgx535_vertex_constant){SGX535_VERTEX_TEXTURE, SAMPLER_B << 2 | k};
    }
    for (uint16_t r = 0; r < 4; r++)
        p->position[r] = (struct sgx535_vertex_source)SPA(r);
    for (unsigned t = 0; t < (two ? 2u : 1u); t++) {
        const uint16_t first = (uint16_t)p->count;
        p->instruction[p->count++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_SAMPLE,
            .output = -1,
            .source = {SPA(t ? 1 : 0), SPA(t ? 0 : 1), SSA(TEXEL_LOD)},
            .target = (uint16_t)(t ? STATE_B : STATE_A)};
        output(p, t, (uint16_t)(32u + t), 15, false);
        for (uint16_t c = 0; c < 4; c++) {
            p->instruction[p->count] =
                (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_CHANNEL,
                                                   .output = -1,
                                                   .source = {SV(first)},
                                                   .condition = (uint8_t)c};
            p->output[t].source[c] = (struct sgx535_vertex_source)SV((uint16_t)p->count);
            p->count++;
        }
    }
}
static struct machine texel_machine(void)
{
    struct machine m = sample_machine();
    m.sa[1] = 0.0f;
    m.sa[2] = 1.0f;
    m.sa[TEXEL_LOD] = 1.5f;
    return m;
}
/* The texels of the fixture's coordinates (pa0 0.25, pa1 0.75, LOD 1.5): the bytes 0 to 3 of
 * sampler A's are 63, 191, 27 and 131, sampler B's (coordinates swapped) 191, 63, 33 and 137. */
static const struct {
    const char *what;
    struct sgx535_vertex_sampler form;
    float expect[4]; /* in 255ths; 256 is 1.0 */
} texel_forms[] = {
    {"U8X4: R, G, B, A in bytes 2, 1, 0, 3",
     {.texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {0, 0, 0, 0}, .lod_cutoff = 0},
     {27, 191, 63, 131}},
    {"U8: R in byte 0, G and B 0.0, A 1.0",
     {.texel = SGX535_VERTEX_TEXEL_U8, .swizzle = {0, 0, 0, 0}, .lod_cutoff = 0},
     {63, 0, 0, 256}},
    {"U88: R and G in bytes 0 and 1",
     {.texel = SGX535_VERTEX_TEXEL_U88, .swizzle = {0, 0, 0, 0}, .lod_cutoff = 0},
     {63, 191, 0, 256}},
    {"U8X4 reversed",
     {.texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {4, 3, 2, 1}, .lod_cutoff = 0},
     {131, 63, 191, 27}},
    {"U8X4 zero and one",
     {.texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {5, 6, 1, 2}, .lod_cutoff = 0},
     {0, 256, 27, 191}},
    {"U8X4 own and R",
     {.texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {0, 1, 0, 1}, .lod_cutoff = 0},
     {27, 27, 63, 27}},
    {"U8 as luminance",
     {.texel = SGX535_VERTEX_TEXEL_U8, .swizzle = {1, 1, 1, 6}, .lod_cutoff = 0},
     {63, 63, 63, 256}},
    {"U8 channels it lacks",
     {.texel = SGX535_VERTEX_TEXEL_U8, .swizzle = {2, 3, 4, 1}, .lod_cutoff = 0},
     {0, 0, 256, 63}},
    {"U88 G, R, B, A",
     {.texel = SGX535_VERTEX_TEXEL_U88, .swizzle = {2, 1, 3, 4}, .lod_cutoff = 0},
     {191, 63, 0, 256}},
};
static float in_255ths(float x)
{
    return x == 256.0f ? 1.0f : sample_unorm8(x);
}
static void test_link_texel(void)
{
    static struct sgx535_vertex_nir_program p;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_tc tc[2] = {{32, 4, 0, 0, 0}, {33, 4, 0, 0, 0}};
    texel_program(&p, false);
    for (unsigned f = 0; f < sizeof(texel_forms) / sizeof(*texel_forms); f++) {
        struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
        struct machine m = texel_machine();
        struct sgx535_vertex_code c;
        forms[SAMPLER_A] = texel_forms[f].form;
        CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_OK);
        /* the position, the varying; the one sample waited for once */
        m.tolerate = true;
        run(&c, &m);
        CHECK(!m.error && m.samples == 1u && wdf_count(&c, NULL) == 1u);
        for (unsigned k = 0; k < 4; k++) {
            CHECK(m.o[k] == m.pa[k]);
            CHECK(m.o[4 + k] == in_255ths(texel_forms[f].expect[k]));
        }
        m = texel_machine();
        run_on_sim(&c, &m, 8);
    }
}
/* Two samplers with forms of their own in one program, and the forms of the unit not read are
 * of no consequence. */
static void test_link_texel_two(void)
{
    static struct sgx535_vertex_nir_program p;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_tc tc[2] = {{32, 4, 0, 0, 0}, {33, 4, 0, 0, 0}};
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    struct sgx535_vertex_code c;
    struct machine m = texel_machine();
    static const float a[4] = {131, 63, 191, 27}, b[4] = {191, 0, 0, 256},
                       b88[4] = {191, 63, 0, 256};
    texel_program(&p, true);
    for (unsigned k = 0; k < SGX535_VERTEX_SAMPLERS; k++)
        forms[k] = (struct sgx535_vertex_sampler){
            .texel = SGX535_VERTEX_TEXEL_U88, .swizzle = {5, 6, 5, 6}, .lod_cutoff = 0};
    forms[SAMPLER_A] = (struct sgx535_vertex_sampler){
        .texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {4, 3, 2, 1}, .lod_cutoff = 0};
    forms[SAMPLER_B] = (struct sgx535_vertex_sampler){
        .texel = SGX535_VERTEX_TEXEL_U8, .swizzle = {0, 0, 0, 0}, .lod_cutoff = 0};
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 2, 0, forms, &c) == SGX535_VERTEX_OK);
    m.tolerate = true;
    run(&c, &m);
    CHECK(!m.error && m.samples == 2u && wdf_count(&c, NULL) == 2u);
    for (unsigned k = 0; k < 4; k++)
        CHECK(m.o[4 + k] == in_255ths(a[k]) && m.o[8 + k] == in_255ths(b[k]));
    m = texel_machine();
    run_on_sim(&c, &m, 12);
    /* B's form changes only B's component words */
    forms[SAMPLER_B].texel = SGX535_VERTEX_TEXEL_U88;
    m = texel_machine();
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 2, 0, forms, &c) == SGX535_VERTEX_OK);
    m.tolerate = true;
    run(&c, &m);
    for (unsigned k = 0; k < 4; k++)
        CHECK(m.o[4 + k] == in_255ths(a[k]) && m.o[8 + k] == in_255ths(b88[k]));
    /* no byte of a sampler's texel is read when its form gives constants only: no sample */
    forms[SAMPLER_B].swizzle[0] = forms[SAMPLER_B].swizzle[2] = 5;
    forms[SAMPLER_B].swizzle[1] = forms[SAMPLER_B].swizzle[3] = 6;
    m = texel_machine();
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 2, 0, forms, &c) == SGX535_VERTEX_OK);
    m.tolerate = true;
    run(&c, &m);
    CHECK(!m.error && m.samples == 1u && wdf_count(&c, NULL) == 1u);
    CHECK(m.o[8] == 0.0f && m.o[9] == 1.0f && m.o[10] == 0.0f && m.o[11] == 1.0f);
}
/* No forms, no link of a program that reads a texture; and a link of one that does not takes
 * none. A refusal leaves the code as it was. */
static void test_link_texel_refusals(void)
{
    static struct sgx535_vertex_nir_program p, q;
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_tc tc[2] = {{32, 4, 0, 0, 0}, {33, 4, 0, 0, 0}};
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
    struct sgx535_vertex_code c, before;
    memset(&c, 0x5a, sizeof(c));
    before = c;
    texel_program(&p, false);
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, NULL, &c) == SGX535_VERTEX_UNSUPPORTED);
    CHECK(sgx535_vertex_nir_link_clip(&p, full, tc, 1, 0, &c) == SGX535_VERTEX_UNSUPPORTED);
    CHECK(sgx535_vertex_nir_link(&p, full, tc, 1, &c) == SGX535_VERTEX_UNSUPPORTED);
    CHECK(!memcmp(&c, &before, sizeof(c)));
    /* a program without a texture read links with or without forms */
    memset(&q, 0, sizeof(q));
    q.zero = 1;
    q.one = 2;
    q.constant_count = 3;
    q.has_position = true;
    for (uint16_t r = 0; r < 4; r++)
        q.position[r] = (struct sgx535_vertex_source)SPA(r);
    CHECK(sgx535_vertex_nir_link_forms(&q, full, NULL, 0, 0, forms, &c) == SGX535_VERTEX_OK);
    before = c;
    CHECK(sgx535_vertex_nir_link_forms(&q, full, NULL, 0, 0, NULL, &c) == SGX535_VERTEX_OK &&
          !memcmp(&c, &before, sizeof(c)));
    if (!POULSBACK_SELFCHECK)
        return;
    /* forms and programs the link does not read, in a build that checks them */
    memset(&c, 0x5a, sizeof(c));
    before = c;
    for (unsigned k = 0; k < 7; k++) {
        const struct sgx535_vertex_sampler bad[] = {
            {.texel = 3, .swizzle = {0, 0, 0, 0}, .lod_cutoff = 0},
            {.texel = 0, .swizzle = {7, 0, 0, 0}, .lod_cutoff = 0},
            {.texel = 0, .swizzle = {0, 7, 0, 0}, .lod_cutoff = 0},
            {.texel = 0, .swizzle = {0, 0, 7, 0}, .lod_cutoff = 0},
            {.texel = 0, .swizzle = {0, 0, 0, 7}, .lod_cutoff = 0},
            {.texel = 255, .swizzle = {0, 0, 0, 0}, .lod_cutoff = 0},
            {.texel = 0, .swizzle = {0, 0, 0, 0}, .lod_cutoff = 2}};
        forms[SAMPLER_A] = bad[k];
        CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_INVALID);
    }
    forms[SAMPLER_A] = (struct sgx535_vertex_sampler){0};
    CHECK(!memcmp(&c, &before, sizeof(c)));
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_OK);
    before = c;
    p.instruction[1].condition = 4; /* GL has four components */
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_INVALID);
    p.instruction[1].condition = 0;
    p.instruction[0].target = TEXEL_LOD; /* not the state words of a sampler */
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_INVALID);
    p.instruction[0].target = STATE_A;
    p.constant[STATE_A].value = SGX535_VERTEX_SAMPLERS << 2; /* a unit past the forms */
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_INVALID);
    p.constant[STATE_A].value = SAMPLER_A << 2;
    p.instruction[0].opcode = SGX535_VERTEX_MAD; /* a CHANNEL of what is no texel */
    p.instruction[0].source[1] = (struct sgx535_vertex_source)SPA(1);
    p.instruction[0].source[2] = (struct sgx535_vertex_source)SPA(2);
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_INVALID);
    p.instruction[0].opcode = SGX535_VERTEX_SAMPLE;
    p.instruction[0].source[1] = (struct sgx535_vertex_source)SPA(1);
    p.instruction[0].source[2] = (struct sgx535_vertex_source)SSA(TEXEL_LOD);
    texel_program(&q, false);
    CHECK(sgx535_vertex_nir_link_forms(&q, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_OK &&
          !memcmp(&c, &before, sizeof(c)));
}

/* The link of a cube read: texel_program's sample of sampler A as a SAMPLE_CUBE of the direction
 * pa0, pa1, pa2 (0.25, 0.75, 0.625) at LOD sa3 (1.5), whose texel's bytes are 63, 191, 159, 27.
 * Each sampler's form takes its channels from them as for a 2D read; the second sampler's read
 * stays 2D in a program of both. */
static struct machine cube_link_machine(void)
{
    struct machine m = cube_machine();
    m.sa[1] = 0.0f;
    m.sa[2] = 1.0f;
    m.sa[TEXEL_LOD] = 1.5f;
    return m;
}
static void cube_program(struct sgx535_vertex_nir_program *p, bool two)
{
    texel_program(p, two);
    p->instruction[0].opcode = SGX535_VERTEX_SAMPLE_CUBE;
    p->instruction[0].source[2] = (struct sgx535_vertex_source)SPA(2);
    p->instruction[0].source[3] = (struct sgx535_vertex_source)SSA(TEXEL_LOD);
}
static void test_link_texel_cube(void)
{
    static struct sgx535_vertex_nir_program p;
    static const struct {
        struct sgx535_vertex_sampler form;
        float expect[4]; /* in 255ths; 256 is 1.0 */
    } forms_of[] = {
        {{.texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {0, 0, 0, 0}, .lod_cutoff = 0},
         {159, 191, 63, 27}},
        {{.texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {4, 3, 2, 1}, .lod_cutoff = 0},
         {27, 63, 191, 159}},
        {{.texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {5, 6, 1, 2}, .lod_cutoff = 0},
         {0, 256, 159, 191}},
        {{.texel = SGX535_VERTEX_TEXEL_U8, .swizzle = {1, 1, 1, 6}, .lod_cutoff = 0},
         {63, 63, 63, 256}},
        {{.texel = SGX535_VERTEX_TEXEL_U88, .swizzle = {2, 1, 3, 4}, .lod_cutoff = 0},
         {191, 63, 0, 256}},
    };
    uint8_t full[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc[2] = {{32, 4, 0, 0, 0}, {33, 4, 0, 0, 0}};
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    memset(full, 4, sizeof(full));
    cube_program(&p, false);
    for (unsigned f = 0; f < sizeof(forms_of) / sizeof(*forms_of); f++) {
        struct machine m = cube_link_machine();
        struct sgx535_vertex_code c;
        memset(forms, 0, sizeof(forms));
        forms[SAMPLER_A] = forms_of[f].form;
        CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_OK);
        m.tolerate = true;
        run(&c, &m);
        CHECK(!m.error && m.samples == 1u && wdf_count(&c, NULL) == 1u);
        for (unsigned k = 0; k < 4; k++) {
            CHECK(m.o[k] == m.pa[k]);
            CHECK(m.o[4 + k] == in_255ths(forms_of[f].expect[k]));
        }
        m = cube_link_machine();
        run_on_sim(&c, &m, 8);
    }
    /* a cube read of sampler A and a 2D read of sampler B in one program */
    {
        static const float a[4] = {27, 63, 191, 159}, b[4] = {191, 0, 0, 256};
        struct machine m = cube_link_machine();
        struct sgx535_vertex_code c;
        memset(forms, 0, sizeof(forms));
        forms[SAMPLER_A] = (struct sgx535_vertex_sampler){
            .texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {4, 3, 2, 1}, .lod_cutoff = 0};
        forms[SAMPLER_B] = (struct sgx535_vertex_sampler){
            .texel = SGX535_VERTEX_TEXEL_U8, .swizzle = {0, 0, 0, 0}, .lod_cutoff = 0};
        cube_program(&p, true);
        CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 2, 0, forms, &c) == SGX535_VERTEX_OK);
        m.tolerate = true;
        run(&c, &m);
        CHECK(!m.error && m.samples == 2u && wdf_count(&c, NULL) == 2u);
        for (unsigned k = 0; k < 4; k++)
            CHECK(m.o[4 + k] == in_255ths(a[k]) && m.o[8 + k] == in_255ths(b[k]));
    }
    /* the link substitutes the LOD of a cube read as it does a coordinate: pa3 of an element
     * of three components is GL's default 1.0 (LOD 1: the texel's last byte is 16 + 3) */
    {
        struct machine m = cube_link_machine();
        struct sgx535_vertex_code c;
        uint8_t three[SGX535_VERTEX_INPUTS];
        memcpy(three, full, sizeof(three));
        three[0] = 3;
        memset(forms, 0, sizeof(forms));
        forms[SAMPLER_A] = (struct sgx535_vertex_sampler){
            .texel = SGX535_VERTEX_TEXEL_U8X4, .swizzle = {4, 3, 2, 1}, .lod_cutoff = 0};
        cube_program(&p, false);
        p.instruction[0].source[3] = (struct sgx535_vertex_source)SPA(3);
        CHECK(sgx535_vertex_nir_link_forms(&p, three, tc, 1, 0, forms, &c) == SGX535_VERTEX_OK);
        m.tolerate = true;
        run(&c, &m);
        CHECK(!m.error && m.samples == 1u && m.pa[3] == 2.0f);
        CHECK(m.o[4] == sample_unorm8(19.0f) && m.o[7] == sample_unorm8(159.0f));
        /* and the direction's third component of an element of two is 0.0 */
        three[0] = 2;
        m = cube_link_machine();
        m.tolerate = true;
        CHECK(sgx535_vertex_nir_link_forms(&p, three, tc, 1, 0, forms, &c) == SGX535_VERTEX_OK);
        run(&c, &m);
        CHECK(!m.error && m.o[7] == 0.0f && m.o[6] == sample_unorm8(191.0f));
    }
    if (!POULSBACK_SELFCHECK)
        return;
    /* a CHANNEL of a cube read whose target is no sampler's words, or whose unit is past the
     * forms */
    {
        struct sgx535_vertex_code c;
        memset(forms, 0, sizeof(forms));
        cube_program(&p, false);
        p.instruction[0].target = TEXEL_LOD;
        CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_INVALID);
        p.instruction[0].target = STATE_A;
        p.constant[STATE_A].value = SGX535_VERTEX_SAMPLERS << 2;
        CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_INVALID);
    }
}

/* The link sets a sample's cutoff from its sampler's form (lod_cutoff): A's and B's alone, on a
 * 2D read and a cube read (A's), at LODs on both sides of 0.5. Each form's R, G, B, A are the
 * texel's bytes 2, 1, 0, 3, so the LOD byte is R of a 2D read and A of a cube read. */
static void test_link_cutoff(void)
{
    static struct sgx535_vertex_nir_program p;
    static const float lods[] = {-0.5f, 0.25f, 0.375f, 0.5f, 0.75f, 1.5f};
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_tc tc[2] = {{32, 4, 0, 0, 0}, {33, 4, 0, 0, 0}};
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    struct sgx535_vertex_code c, other;
    for (unsigned cube = 0; cube < 2; cube++)
        for (unsigned mask = 0; mask < 4; mask++)
            for (unsigned k = 0; k < sizeof(lods) / sizeof(*lods); k++) {
                struct machine m = cube ? cube_link_machine() : texel_machine();
                memset(forms, 0, sizeof(forms));
                forms[SAMPLER_A] = (struct sgx535_vertex_sampler){
                    .texel = SGX535_VERTEX_TEXEL_U8X4, .lod_cutoff = (uint8_t)(mask & 1u)};
                forms[SAMPLER_B] = (struct sgx535_vertex_sampler){
                    .texel = SGX535_VERTEX_TEXEL_U8X4, .lod_cutoff = (uint8_t)(mask >> 1)};
                if (cube)
                    cube_program(&p, true);
                else
                    texel_program(&p, true);
                m.sa[TEXEL_LOD] = lods[k];
                CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 2, 0, forms, &c) ==
                      SGX535_VERTEX_OK);
                m.tolerate = true;
                run(&c, &m);
                CHECK(!m.error && m.samples == 2u && wdf_count(&c, NULL) == 2u);
                CHECK(m.o[cube ? 7 : 4] ==
                      lod_byte(SAMPLER_A, mask & 1u ? unit_lod(lods[k]) : lods[k]));
                CHECK(m.o[8] == lod_byte(SAMPLER_B, mask >> 1 ? unit_lod(lods[k]) : lods[k]));
                m = cube ? cube_link_machine() : texel_machine();
                m.sa[TEXEL_LOD] = lods[k];
                run_on_sim(&c, &m, 12);
            }
    /* the cutoff of a unit the program does not read changes nothing, and the cutoff of the one
     * it reads adds the move and three instructions of a flagged sample */
    texel_program(&p, false);
    memset(forms, 0, sizeof(forms));
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_OK);
    forms[SAMPLER_B].lod_cutoff = 1;
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &other) == SGX535_VERTEX_OK);
    CHECK(c.instruction_count == other.instruction_count &&
          !memcmp(c.words, other.words, 8u * c.instruction_count));
    forms[SAMPLER_A].lod_cutoff = 1;
    CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &other) == SGX535_VERTEX_OK);
    CHECK(other.instruction_count == c.instruction_count + 4u && other.temps == c.temps + 1u);
}

static void test_tex_w_one_mask(void)
{
    static struct sgx535_vertex_nir_program p;
    uint8_t comps[SGX535_VERTEX_INPUTS];
    memset(&p, 0, sizeof(p));
    memset(comps, 4, sizeof(comps));
    p.zero = 0;
    p.one = 1;
    p.constant[2] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 0x40000000u}; /* 2.0 */
    p.constant_count = 3;

    /* TC0 from 3-component PA4 -> implicit w=1.0; becomes non-unit when PA4 has 4 components. */
    output(&p, 0, 32u, 15u, false);
    p.output[0].source[0] = (struct sgx535_vertex_source)SPA(0);
    p.output[0].source[1] = (struct sgx535_vertex_source)SPA(1);
    p.output[0].source[2] = (struct sgx535_vertex_source)SPA(2);
    p.output[0].source[3] = (struct sgx535_vertex_source)SPA(3);

    /* TC1 has literal 1.0f in w (through a MOV), TC2 has literal 2.0f in w. */
    p.instruction[p.count++] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SSA(1)}};
    output(&p, 1, 33u, 15u, false);
    p.output[1].source[0] = (struct sgx535_vertex_source)SPA(0);
    p.output[1].source[1] = (struct sgx535_vertex_source)SPA(1);
    p.output[1].source[2] = (struct sgx535_vertex_source)SSA(0);
    p.output[1].source[3] = (struct sgx535_vertex_source)SV(0);

    output(&p, 2, 34u, 15u, false);
    p.output[2].source[0] = (struct sgx535_vertex_source)SPA(0);
    p.output[2].source[1] = (struct sgx535_vertex_source)SPA(1);
    p.output[2].source[2] = (struct sgx535_vertex_source)SSA(0);
    p.output[2].source[3] = (struct sgx535_vertex_source)SSA(2);

    /* TC3 computes w via MAD -> unknown/not guaranteed 1.0f. */
    p.instruction[p.count++] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MAD, .output = -1, .source = {SPA(0), SSA(1), SSA(1)}};
    output(&p, 3, 35u, 15u, false);
    p.output[3].source[0] = (struct sgx535_vertex_source)SPA(0);
    p.output[3].source[1] = (struct sgx535_vertex_source)SPA(1);
    p.output[3].source[2] = (struct sgx535_vertex_source)SSA(0);
    p.output[3].source[3] = (struct sgx535_vertex_source)SV(1);

    /* Comps[0] = 3 -> TC0, TC1 and unwritten TC4..TC7 are unit; TC2/TC3 cleared. */
    comps[0] = 3u;
    CHECK(sgx535_vertex_nir_tex_w_one_mask(&p, comps, 32u) == (uint8_t)~0x0cu);

    /* Comps[0] = 4 -> PA4.w comes from VBO/attr, so TC0 bit clears too. */
    comps[0] = 4u;
    CHECK(sgx535_vertex_nir_tex_w_one_mask(&p, comps, 32u) == (uint8_t)~0x0du);
}

/* ---- expanded reads (sgx535_vertex_nir_texture) ---- */

/* The expanded test's texture: W x H (x D) texels of class TEXEL at level 0, the unit's
 * nearest read of it clamped to the edge (an expanded read's words), and what each read saw. */
static struct {
    unsigned w, h, d;
    uint8_t texel, decode; /* DECODE: sRGB, read through TEXTURE_DECODE words */
    uint8_t compare;       /* a compared read's F32 depths: an eighth of grid_float's */
    float border_depth;    /* a compared read's depth outside a bordered axis: the border's R */
    /* LEVELS: a chain, level k max(n >> k, 1) per axis, its values 8 k above level 0's; P: a
     * padded volume's or cube's stored size per axis (level k max(p >> k, 1)), its texels past
     * the logical ones a poison; CUBE: six faces, the face as Z */
    unsigned levels, p[3];
    bool cube;
    float border[4], lod[4]; /* BORDER and LOD (bias, MIN_LOD, MAX_LOD, the bias limit) */
    float seen_lod[4];       /* each pixel's last read: its LOD */
    unsigned reads;
} grid;
/* Texel (X, Y, Z)'s channel CH as the class stores it, every one exact in binary16. */
static unsigned grid_level; /* the level grid_byte and grid_float read */
static uint8_t grid_byte(int x, int y, int z, unsigned ch)
{
    return (uint8_t)(16 + 8 * x + 40 * y + 80 * z + 2 * (int)ch + 4 * (int)grid_level);
}
static float grid_float(int x, int y, int z, unsigned ch)
{
    return 0.5f + 0.25f * (float)x + (float)y + 2.0f * (float)z + 0.0625f * (float)ch +
           8.0f * (float)grid_level;
}
/* Level K's logical size on axis A (A 3: a stored one of axis A - 3). */
static unsigned grid_size(unsigned k, unsigned a)
{
    const unsigned n = a < 3u ? (a == 0 ? grid.w : a == 1 ? grid.h : grid.d) : grid.p[a - 3u];
    const unsigned m = k < 32u ? n >> k : 0u; /* (a constant's other fields read as a level) */
    return m ? m : 1u;
}
static float gl_srgb(float c) /* IEC 61966-2-1 */
{
    return c < 0.04045f ? c / 12.92f : (float)pow((c + 0.055) / 1.055, 2.4);
}
static float grid_value(int x, int y, int z, unsigned ch)
{
    if (grid.compare)
        return 0.125f * grid_float(x, y, z, 0);
    if (grid.decode && grid.texel == SGX535_VERTEX_TEXEL_U8X4 && ch < 3u)
        return gl_srgb(sample_unorm8(grid_byte(x, y, z, ch)));
    const unsigned channels =
        grid.texel == SGX535_VERTEX_TEXEL_U8 || grid.texel == SGX535_VERTEX_TEXEL_F32 ? 1u
        : grid.texel == SGX535_VERTEX_TEXEL_U88                                       ? 2u
                                                                                      : 4u;
    if (ch >= channels)
        return ch == 3u ? 1.0f : 0.0f;
    return grid.texel <= SGX535_VERTEX_TEXEL_U88 ? sample_unorm8(grid_byte(x, y, z, ch))
                                                 : grid_float(x, y, z, ch);
}
static uint32_t grid_half(float f) /* exact values only: normal, 11 significant bits */
{
    int e;
    const float m = frexpf(f, &e);
    return f == 0.0f ? 0u : (uint32_t)(e + 14) << 10 | ((uint32_t)(m * 2048.0f) & 1023u);
}
static int grid_index(float c, unsigned n)
{
    const float i = floorf(c * (float)n);
    return i < 0.0f ? 0 : i >= (float)n ? (int)n - 1 : (int)i;
}
/* GL's nearest level of a chain from LOD (lambda > k - 1/2 reads level k). */
static unsigned grid_nearest(float lod)
{
    unsigned k = 0;
    while (k + 1u < grid.levels && lod > (float)k + 0.5f)
        k++;
    return k;
}
/* GL's cube face of direction D (no ties) and the face's s, t (spec table 3.19). */
static unsigned cube_face(const float d[3], float *s, float *t)
{
    const float ax = fabsf(d[0]), ay = fabsf(d[1]), az = fabsf(d[2]);
    unsigned face;
    float sc, tc, ma;
    if (ax > ay && ax > az)
        face = d[0] > 0 ? 0u : 1u, sc = d[0] > 0 ? -d[2] : d[2], tc = -d[1], ma = ax;
    else if (ay > az)
        face = d[1] > 0 ? 2u : 3u, sc = d[0], tc = d[1] > 0 ? d[2] : -d[2], ma = ay;
    else
        face = d[2] > 0 ? 4u : 5u, sc = d[2] > 0 ? d[0] : -d[0], tc = -d[1], ma = az;
    *s = (sc / ma + 1.0f) / 2.0f, *t = (tc / ma + 1.0f) / 2.0f;
    return face;
}
static uint32_t grid_sample(void *data, unsigned sampler, unsigned plane, const float coord[3],
                            unsigned dim)
{
    const struct sgx535_sim *sim = data;
    /* the words' level: a chain's level k (sampler 32 + k), level 0 alone (63), or the unit's
     * choice from the read's LOD */
    const unsigned level = sampler >= 32u && sampler < 48u      ? sampler - 32u
                           : sampler == 63u || grid.levels < 2u ? 0u
                                                                : grid_nearest(sim->smp_lod);
    const bool padded = grid.p[0] != 0;
    int x, y, z;
    if (grid.cube) {
        float s, t;
        z = (int)cube_face(coord, &s, &t);
        x = grid_index(s, grid_size(level, padded ? 3 : 0));
        y = grid_index(t, grid_size(level, padded ? 3 : 0));
    } else {
        x = grid_index(coord[0], grid_size(level, padded ? 3 : 0));
        y = grid_index(coord[1], grid_size(level, padded ? 4 : 1));
        z = dim == 3u ? grid_index(coord[2], grid_size(level, padded ? 5 : 2)) : 0;
    }
    uint32_t bits;
    CHECK((sampler == SAMPLER_A || sampler >= 32u) && sim->smp_lodm == 2 &&
          dim == (grid.d || grid.cube ? 3u : 2u));
    grid.seen_lod[sim->smp_pixel] = sim->smp_lod;
    grid.reads++;
    grid_level = level;
    if (padded && (x >= (int)grid_size(level, 0) || y >= (int)grid_size(level, grid.cube ? 0 : 1) ||
                   (!grid.cube && dim == 3u && z >= (int)grid_size(level, 2))))
        return bits_of(&(float){1000.0f}); /* a texel of the padding */
    switch (grid.texel) {
    case SGX535_VERTEX_TEXEL_U8X4:
        CHECK(!plane);
        return (uint32_t)grid_byte(x, y, z, 2) | (uint32_t)grid_byte(x, y, z, 1) << 8 |
               (uint32_t)grid_byte(x, y, z, 0) << 16 | (uint32_t)grid_byte(x, y, z, 3) << 24;
    case SGX535_VERTEX_TEXEL_U8:
    case SGX535_VERTEX_TEXEL_U88: /* the unit repeats the texel over the dword */
        CHECK(!plane);
        bits = grid_byte(x, y, z, 0);
        bits |= (uint32_t)grid_byte(x, y, z, grid.texel == SGX535_VERTEX_TEXEL_U88) << 8;
        return bits | bits << 16;
    case SGX535_VERTEX_TEXEL_F16X4:
        CHECK(plane < 2u);
        return grid_half(grid_float(x, y, z, 2u * plane)) |
               grid_half(grid_float(x, y, z, 2u * plane + 1u)) << 16;
    case SGX535_VERTEX_TEXEL_F32X4:
        CHECK(plane < 4u);
        bits = bits_of(&(float){grid_float(x, y, z, plane)});
        return bits;
    default:
        CHECK(!plane);
        return bits_of(&(float){grid_value(x, y, z, 0)});
    }
}
/* GL's texel index on an axis of N texels by WRAP, or -1 outside a bordered axis. */
static int gl_index(int i, unsigned n, uint8_t wrap, bool bordered)
{
    const int m = (int)n;
    switch (wrap) {
    case SGX535_VERTEX_WRAP_REPEAT:
        return ((i % m) + m) % m;
    case SGX535_VERTEX_WRAP_MIRRORED: {
        const int k = ((i % (2 * m)) + 2 * m) % (2 * m);
        return k < m ? k : 2 * m - 1 - k;
    }
    default:
        if (bordered && (i < 0 || i >= m))
            return -1;
        return i < 0 ? 0 : i >= m ? m - 1 : i;
    }
}
/* GL's channel C of texel I (outside a bordered axis: the border colour); a compared read's
 * R is the compare of REF with the texel's depth, then G, B, A 0, 0, 1 before the swizzle. */
static float gl_texel(const struct sgx535_vertex_sampler *f, const int i[3], unsigned c, float ref)
{
    const unsigned s = f->swizzle[c];
    const bool outside = i[0] < 0 || i[1] < 0 || i[2] < 0;
    if (outside && !f->compare)
        return grid.border[c];
    if (s == SGX535_FS_SWIZZLE_ZERO || s == SGX535_FS_SWIZZLE_ONE)
        return s == SGX535_FS_SWIZZLE_ONE ? 1.0f : 0.0f;
    const unsigned ch = s ? s - 1u : c;
    if (!f->compare)
        return grid_value(i[0], i[1], i[2], ch);
    if (ch)
        return ch == 3u ? 1.0f : 0.0f;
    /* outside a bordered axis the depth is the border colour's R (GL 4.6 8.14.2) */
    const float d = outside ? grid.border_depth : grid_value(i[0], i[1], i[2], 0),
                q = fminf(fmaxf(ref, 0.0f), 1.0f);
    const bool pass[8] = {false, q<d, q == d, q <= d, q> d, q != d, q >= d, true};
    return pass[f->compare - 1u] ? 1.0f : 0.0f;
}
/* GL's component C of form F's read at COORD of level LEVEL under the nearest or bilinear
 * (LINEAR) filter (spec 3.8.8-3.8.9). */
static float gl_level(const struct sgx535_vertex_sampler *f, const float coord[3], unsigned c,
                      unsigned level, bool linear)
{
    const unsigned n[3] = {grid_size(level, 0), grid_size(level, 1),
                           grid.d ? grid_size(level, 2) : 1u},
                   dims = grid.d ? 3u : 2u;
    grid_level = level;
    const float ref = f->compare ? coord[2] : 0.0f;
    int i0[3] = {0, 0, 0}, i1[3] = {0, 0, 0};
    float a[3] = {0, 0, 0};
    for (unsigned k = 0; k < dims; k++) {
        float u = coord[k];
        const bool bordered = f->wrap[k] == SGX535_VERTEX_WRAP_BORDER ||
                              (linear && f->wrap[k] == SGX535_VERTEX_WRAP_CLAMP);
        if (f->wrap[k] == SGX535_VERTEX_WRAP_CLAMP)
            u = fminf(fmaxf(u, 0.0f), 1.0f);
        if (!linear) {
            int i = (int)floorf(u * (float)n[k]);
            if (f->wrap[k] == SGX535_VERTEX_WRAP_CLAMP)
                i = i >= (int)n[k] ? (int)n[k] - 1 : i;
            i0[k] = gl_index(i, n[k], f->wrap[k], bordered);
            continue;
        }
        const float t = u * (float)n[k] - 0.5f;
        i0[k] = gl_index((int)floorf(t), n[k], f->wrap[k], bordered);
        i1[k] = gl_index((int)floorf(t) + 1, n[k], f->wrap[k], bordered);
        a[k] = t - floorf(t);
    }
    if (!linear)
        return gl_texel(f, i0, c, ref);
    float sum = 0.0f;
    for (unsigned tap = 0; tap < (1u << dims); tap++) {
        int i[3] = {0, 0, 0};
        float weight = 1.0f;
        for (unsigned k = 0; k < dims; k++) {
            i[k] = tap >> k & 1u ? i1[k] : i0[k];
            weight *= tap >> k & 1u ? a[k] : 1.0f - a[k];
        }
        sum += weight * gl_texel(f, i, c, ref);
    }
    return sum;
}
/* GL's lambda from the read's LOD and the LOD words. */
static float gl_lambda(float lod)
{
    const float bias = fminf(fmaxf(grid.lod[0], -grid.lod[3]), grid.lod[3]);
    return fminf(fmaxf(lod + bias, grid.lod[1]), grid.lod[2]);
}
/* A cube's GL read: the logical face texel of level LEVEL, nearest. */
static float gl_cube(const struct sgx535_vertex_sampler *f, const float d[3], unsigned c,
                     unsigned level)
{
    float s, t;
    const int face = (int)cube_face(d, &s, &t);
    const unsigned n = grid_size(level, 0);
    const int i[3] = {grid_index(s, n), grid_index(t, n), face};
    grid_level = level;
    return gl_texel(f, i, c, 0.0f);
}
/* GL's component C of form F's read at COORD with the read's LOD (COORD[3]). */
static float gl_read(const struct sgx535_vertex_sampler *f, const float coord[4], unsigned c)
{
    const float lambda = gl_lambda(coord[3]);
    if (grid.cube) { /* without a map the unit takes the level, up to the last */
        const unsigned first = f->cube == SGX535_FS_PADDED_POT_BASE ? f->cube_first : 0u;
        unsigned level = first;
        if (!f->cube || f->cube == SGX535_FS_PADDED_CHAIN ||
            (f->cube == SGX535_FS_PADDED_POT_BASE && f->mip))
            while (level + 1u < f->cube_levels && lambda > (float)(level - first) + 0.5f)
                level++;
        return gl_cube(f, coord, c, level);
    }
    if (f->select) /* bilinear level 0 up to lambda 0.5, else the nearest level's nearest */
        return lambda <= 0.5f ? gl_level(f, coord, c, 0, true)
                              : gl_level(f, coord, c, grid_nearest(lambda), false);
    if (!f->levels)
        return gl_level(f, coord, c, 0, f->linear);
    const float cutoff = f->lod_cutoff ? 0.5f : 0.0f;
    if (lambda <= cutoff)
        return gl_level(f, coord, c, 0, f->mag_linear);
    if (!f->mip)
        return gl_level(f, coord, c, 0, f->min_linear);
    if (f->mip == 1u)
        return gl_level(f, coord, c, grid_nearest(lambda), f->min_linear);
    const float l = fminf(fmaxf(lambda, 0.0f), (float)(f->levels - 1u));
    const unsigned d = (unsigned)floorf(l);
    const float a = l - floorf(l);
    const float lo = gl_level(f, coord, c, d, f->min_linear);
    return a > 0.0f ? (1.0f - a) * lo + a * gl_level(f, coord, c, d + 1u, f->min_linear) : lo;
}
/* SA words of the expanded program P: its literals, and the state words the draw fills. */
static void grid_constants(const struct sgx535_vertex_nir_program *p, uint32_t sa[128])
{
    for (uint32_t k = 0; k < 128u; k++)
        sa[k] = 0x7fc0beefu;
    sa[p->zero] = 0;
    sa[p->one] = 0x3f800000u;
    for (uint32_t k = 3; k < p->constant_count; k++) {
        const uint32_t v = p->constant[k].value, kind = v >> 16, w = v & 0xffffu;
        const float size[3] = {(float)grid.w, (float)grid.h, (float)grid.d};
        if (p->constant[k].kind == SGX535_VERTEX_LITERAL)
            sa[k] = v;
        CHECK(p->constant[k].kind != SGX535_VERTEX_TEXTURE || v >> 2 == SAMPLER_B);
        if (p->constant[k].kind != SGX535_VERTEX_STATE)
            continue;
        const bool words =
            kind == SGX535_FS_CONSTANT_TEXTURE || kind == SGX535_FS_CONSTANT_TEXTURE_DECODE;
        /* the sampler field of a level's words names it: 32 + level, 63 level 0 alone */
        const unsigned level = w >> 4 & 15u, axis = w & 1u, field_level = w >> 1 & 15u;
        const float one_over_p = kind == SGX535_FS_CONSTANT_VOLUME_SCALE && (w >> 2 & 3u) < 3u
                                     ? 1.0f / (float)grid.p[w >> 2 & 3u]
                                     : 0.0f,
                    level_size = (float)grid_size(w >> 1 & 127u, axis),
                    cube_scale = w & 1u ? 2.0f / (float)grid_size(field_level, 3)
                                        : (float)grid_size(field_level, 0);
        if (kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL ||
            kind == SGX535_FS_CONSTANT_TEXTURE_LEVEL0)
            CHECK((kind == SGX535_FS_CONSTANT_TEXTURE_LEVEL0 ? w >> 4 : w >> 8) == SAMPLER_A);
        else if (kind == SGX535_FS_CONSTANT_LEVEL_SIZE)
            CHECK(w >> 8 == SAMPLER_A);
        else if (kind == SGX535_FS_CONSTANT_CUBE_SCALE)
            CHECK(w >> 5 == SAMPLER_A);
        else if (kind == SGX535_FS_CONSTANT_VOLUME_SCALE)
            CHECK(w >> 4 == SAMPLER_A && (w & 3u) == 3u);
        else
            CHECK(words ? w >> 4 == SAMPLER_A : w >> 2 == SAMPLER_A);
        CHECK(!words || (kind == SGX535_FS_CONSTANT_TEXTURE_DECODE) == !!grid.decode);
        sa[k] = words ? UINT32_C(0x7e000000) | w
                : kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL
                    ? UINT32_C(0x7e000000) | (32u + level) << 4 | (w & 15u)
                : kind == SGX535_FS_CONSTANT_TEXTURE_LEVEL0
                    ? UINT32_C(0x7e000000) | 63u << 4 | (w & 15u)
                : kind == SGX535_FS_CONSTANT_TEXSIZE      ? bits_of(&size[w & 3u])
                : kind == SGX535_FS_CONSTANT_BORDER       ? bits_of(&grid.border[w & 3u])
                : kind == SGX535_FS_CONSTANT_LOD          ? bits_of(&grid.lod[w & 3u])
                : kind == SGX535_FS_CONSTANT_LEVEL_SIZE   ? bits_of(&level_size)
                : kind == SGX535_FS_CONSTANT_VOLUME_SCALE ? bits_of(&one_over_p)
                : kind == SGX535_FS_CONSTANT_CUBE_SCALE   ? bits_of(&cube_scale)
                                                          : 0x7fc0beefu;
        CHECK(sa[k] != 0x7fc0beefu);
    }
}
/* A program of one read of sampler A at (pa0, pa1[, pa2]) with LOD pa3, its four channels the
 * varying after the position (pa0..3), expanded by FORM and linked. */
/* The read: SAMPLE (u, v, LOD), or OPCODE (SAMPLE_CUBE, SAMPLE_COMPARE) of u, v, pa2, LOD. */
static void grid_program(struct sgx535_vertex_nir_program *p, uint8_t opcode)
{
    texel_program(p, false);
    if (opcode != SGX535_VERTEX_SAMPLE) {
        p->instruction[0].opcode = opcode;
        p->instruction[0].source[2] = (struct sgx535_vertex_source)SPA(2);
        p->instruction[0].source[3] = (struct sgx535_vertex_source)SPA(3);
    } else
        p->instruction[0].source[2] = (struct sgx535_vertex_source)SPA(3);
}
/* The sim's run of FORM's read at the four pixels' COORD (u, v, r, LOD): GL's value of each
 * channel, within float rounding of the bilinear weights. */
static void grid_run(const struct sgx535_vertex_sampler *form, float coord[4][4])
{
    static struct sgx535_vertex_nir_program p, x;
    static const uint32_t nop_end[2] = {SGX535_VERTEX_NOP_END_LOW, SGX535_VERTEX_NOP_END_HIGH};
    const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    const struct sgx535_vertex_tc tc[1] = {{32, 4, 0, 0, 0}};
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
    struct sgx535_sim sim = {.sample = grid_sample};
    struct sgx535_vertex_code c;
    uint32_t words[2u * SGX535_VERTEX_MAX_CODE];
    forms[SAMPLER_A] = *form;
    grid_level = 0;
    grid_program(&p, form->target != SGX535_VERTEX_TARGET_2D ? SGX535_VERTEX_SAMPLE_CUBE
                     : form->compare                         ? SGX535_VERTEX_SAMPLE_COMPARE
                                                             : SGX535_VERTEX_SAMPLE);
    CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_OK);
    CHECK(sgx535_vertex_nir_link_forms(&x, full, tc, 1, 0, forms, &c) == SGX535_VERTEX_OK);
    memcpy(words, c.words, 8u * c.instruction_count);
    memcpy(words + 2u * (c.instruction_count - 1u), nop_end, sizeof(nop_end));
    sim.sample_data = &sim;
    grid_constants(&x, sim.sa);
    for (unsigned px = 0; px < 4; px++)
        for (unsigned r = 0; r < 4; r++)
            memcpy(&sim.pixel[px].pa[r], &coord[px][r], 4);
    grid.reads = 0;
    CHECK(sgx535_sim_run(&sim, words, c.instruction_count));
    /* NEVER and ALWAYS read nothing: their result is a constant */
    const bool constant = form->compare == 1u || form->compare == 8u;
    CHECK(form->levels || form->select || form->cube ||
          grid.reads == (constant ? 0u : 4u) * (form->linear ? 1u << (grid.d ? 3u : 2u) : 1u) *
                            (form->texel == SGX535_VERTEX_TEXEL_F32X4   ? 4u
                             : form->texel == SGX535_VERTEX_TEXEL_F16X4 ? 2u
                                                                        : 1u));
    for (unsigned px = 0; px < 4; px++)
        for (unsigned k = 0; k < 4; k++) {
            float got, want = gl_read(form, coord[px], k);
            memcpy(&got, &sim.pixel[px].o[4 + k], 4);
            const float tolerance = grid.decode ? 2e-5f : 1e-5f; /* sRGB: log2, exp2 */
            if (!(fabsf(got - want) <= tolerance * fmaxf(1.0f, fabsf(want)))) {
                fprintf(stderr,
                        "texel %u wrap %u/%u/%u linear %u pixel %u (%g %g %g) ch %u: %g, "
                        "GL %g\n",
                        form->texel, form->wrap[0], form->wrap[1], form->wrap[2], form->linear, px,
                        (double)coord[px][0], (double)coord[px][1], (double)coord[px][2], k,
                        (double)got, (double)want);
                CHECK(!"the expanded read differs from GL's");
            }
            memcpy(&got, &sim.pixel[px].o[k], 4);
            CHECK(got == coord[px][k]); /* the position */
        }
}
/* Coordinates across the wraps' cases: inside, on both sides of [0, 1], several periods out. */
static const float grid_coords[][4][4] = {
    {{0.1f, 0.3f, 0.2f, 1.5f},
     {0.45f, 0.8f, 0.7f, -2.0f},
     {0.62f, 0.1f, 0.4f, 0.6f},
     {0.9f, 0.6f, 0.9f, 2.9f}},
    {{-0.3f, 0.3f, -0.2f, 0.0f},
     {1.2f, -0.4f, 1.3f, 0.0f},
     {-1.3f, 1.7f, 2.6f, 0.0f},
     {2.7f, -2.2f, -1.1f, 0.0f}},
    {{-0.05f, 1.05f, 0.01f, 0.0f},
     {1.01f, -0.01f, 0.99f, 0.0f},
     {0.0625f, 0.9375f, 0.5f, 0.0f},
     {-0.6f, 0.4f, 1.6f, 0.0f}},
};
static void grid_sweep(const struct sgx535_vertex_sampler *form)
{
    for (unsigned k = 0; k < sizeof(grid_coords) / sizeof(*grid_coords); k++) {
        float coord[4][4];
        memcpy(coord, grid_coords[k], sizeof(coord));
        grid_run(form, coord);
    }
}
/* Every texel class, wrap and filter an expanded 2D read makes, against GL's rules on the USSE
 * model: one read per plane (RGBA16F two F1616 planes, RGBA32F four F32 planes), the wraps the
 * unit does not make, the border and GL_CLAMP, the bilinear filter over nearest taps. */
static void test_expanded_2d(void)
{
    static const uint8_t texels[] = {SGX535_VERTEX_TEXEL_U8X4, SGX535_VERTEX_TEXEL_F16X4,
                                     SGX535_VERTEX_TEXEL_F32X4, SGX535_VERTEX_TEXEL_F32};
    static const uint8_t wraps[] = {SGX535_VERTEX_WRAP_HW, SGX535_VERTEX_WRAP_REPEAT,
                                    SGX535_VERTEX_WRAP_MIRRORED, SGX535_VERTEX_WRAP_BORDER,
                                    SGX535_VERTEX_WRAP_CLAMP};
    grid = (__typeof__(grid)){.w = 4, .h = 2, .border = {0.125f, 0.375f, 0.625f, 0.875f}};
    for (unsigned t = 0; t < sizeof(texels); t++)
        for (unsigned linear = 0; linear < 2; linear++)
            for (unsigned s = 0; s < sizeof(wraps); s++)
                for (unsigned u = 0; u < sizeof(wraps); u++) {
                    struct sgx535_vertex_sampler form = {.texel = texels[t],
                                                         .expand = 1,
                                                         .target = SGX535_VERTEX_TARGET_2D,
                                                         .wrap = {wraps[s], wraps[u]},
                                                         .linear = (uint8_t)linear};
                    grid.texel = texels[t];
                    grid_sweep(&form);
                }
    /* sRGB (BGRA8 storage): R, G, B decoded per texel before the filter, alpha as stored */
    grid.texel = SGX535_VERTEX_TEXEL_U8X4;
    grid.decode = 1;
    for (unsigned linear = 0; linear < 2; linear++)
        grid_sweep(&(struct sgx535_vertex_sampler){
            .texel = SGX535_VERTEX_TEXEL_U8X4,
            .expand = 1,
            .wrap = {SGX535_VERTEX_WRAP_REPEAT, SGX535_VERTEX_WRAP_BORDER},
            .linear = (uint8_t)linear,
            .decode = 1});
    grid.decode = 0;
    /* a swizzle: B, G, R, 1 */
    grid.texel = SGX535_VERTEX_TEXEL_F16X4;
    grid_sweep(&(struct sgx535_vertex_sampler){
        .texel = SGX535_VERTEX_TEXEL_F16X4,
        .swizzle = {3, 2, 1, 6},
        .expand = 1,
        .wrap = {SGX535_VERTEX_WRAP_REPEAT, SGX535_VERTEX_WRAP_BORDER},
        .linear = 1});
}
/* A volume (SAMPLE_CUBE's three coordinates through CDIM 2 words): nearest and trilinear-free
 * bilinear (eight taps) over each wrap. */
static void test_expanded_3d(void)
{
    static const uint8_t wraps[] = {SGX535_VERTEX_WRAP_HW, SGX535_VERTEX_WRAP_REPEAT,
                                    SGX535_VERTEX_WRAP_MIRRORED, SGX535_VERTEX_WRAP_BORDER,
                                    SGX535_VERTEX_WRAP_CLAMP};
    grid = (__typeof__(grid)){.w = 4, .h = 2, .d = 2, .border = {0.125f, 0.375f, 0.625f, 0.875f}};
    for (unsigned linear = 0; linear < 2; linear++)
        for (unsigned s = 0; s < sizeof(wraps); s++) {
            const struct sgx535_vertex_sampler form = {
                .texel = SGX535_VERTEX_TEXEL_F16X4,
                .expand = 1,
                .target = SGX535_VERTEX_TARGET_3D,
                .wrap = {wraps[s], wraps[(s + 1u) % 5u], wraps[(s + 3u) % 5u]},
                .linear = (uint8_t)linear};
            grid.texel = form.texel;
            grid_sweep(&form);
        }
}
/* A depth compare (shadow2D): each tap's depth against the reference (pa2, clamped to [0, 1]) by
 * each GL function, 1.0 or 0.0 in R, a LINEAR read's results weighted; the depth modes as
 * swizzles; the wraps made in USE. */
static void test_expanded_compare(void)
{
    static const uint8_t modes[3][4] = {{1, 1, 1, 6}, {1, 1, 1, 1}, {5, 5, 5, 1}};
    static const float refs[4] = {0.3f, -0.5f, 1.7f, 0.21875f};
    grid = (__typeof__(grid)){.w = 4,
                              .h = 2,
                              .texel = SGX535_VERTEX_TEXEL_F32,
                              .compare = 1,
                              .border = {0.25f, 0.375f, 0.625f, 0.5f}};
    for (unsigned func = 1; func <= 8; func++)
        for (unsigned linear = 0; linear < 2; linear++)
            for (unsigned m = 0; m < 3; m++)
                for (unsigned k = 0; k < sizeof(grid_coords) / sizeof(*grid_coords); k++) {
                    const struct sgx535_vertex_sampler form = {
                        .texel = SGX535_VERTEX_TEXEL_F32,
                        .swizzle = {modes[m][0], modes[m][1], modes[m][2], modes[m][3]},
                        .expand = 1,
                        .wrap = {SGX535_VERTEX_WRAP_REPEAT, SGX535_VERTEX_WRAP_MIRRORED},
                        .linear = (uint8_t)linear,
                        .compare = (uint8_t)func};
                    float coord[4][4];
                    memcpy(coord, grid_coords[k], sizeof(coord));
                    for (unsigned px = 0; px < 4; px++)
                        coord[px][2] = refs[(px + k) % 4u];
                    grid_run(&form, coord);
                }
    /* a bordered compare: outside, the border's R is the depth (the BORDER constants are after
     * the view's swizzle: R where a channel reads it, the depth mode's 0 or 1 elsewhere) */
    for (unsigned func = 1; func <= 8; func++)
        for (unsigned linear = 0; linear < 2; linear++)
            for (unsigned m = 0; m < 3; m++)
                for (unsigned k = 0; k < sizeof(grid_coords) / sizeof(*grid_coords); k++) {
                    const struct sgx535_vertex_sampler form = {
                        .texel = SGX535_VERTEX_TEXEL_F32,
                        .swizzle = {modes[m][0], modes[m][1], modes[m][2], modes[m][3]},
                        .expand = 1,
                        .wrap = {SGX535_VERTEX_WRAP_BORDER,
                                 linear ? SGX535_VERTEX_WRAP_CLAMP : SGX535_VERTEX_WRAP_BORDER},
                        .linear = (uint8_t)linear,
                        .compare = (uint8_t)func};
                    float coord[4][4];
                    grid.border_depth = 0.40625f;
                    for (unsigned c = 0; c < 4u; c++)
                        grid.border[c] = modes[m][c] == SGX535_FS_SWIZZLE_ZERO  ? 0.0f
                                         : modes[m][c] == SGX535_FS_SWIZZLE_ONE ? 1.0f
                                                                                : grid.border_depth;
                    memcpy(coord, grid_coords[k], sizeof(coord));
                    for (unsigned px = 0; px < 4; px++) {
                        coord[px][0] = coord[px][0] * 1.5f - 0.25f;
                        coord[px][2] = refs[(px + k) % 4u];
                    }
                    grid_run(&form, coord);
                }
    grid.compare = 0;
    /* refused: a compared read of a volume, a compare without a reference, a read whose opcode
     * is not its form's target, and a shadow read the link would make as it is */
    {
        static struct sgx535_vertex_nir_program p, x;
        const uint8_t full[SGX535_VERTEX_INPUTS] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
        const struct sgx535_vertex_tc tc[1] = {{32, 4, 0, 0, 0}};
        struct sgx535_vertex_code c;
        struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
        forms[SAMPLER_A] = (struct sgx535_vertex_sampler){.texel = SGX535_VERTEX_TEXEL_F32,
                                                          .expand = 1,
                                                          .target = SGX535_VERTEX_TARGET_3D,
                                                          .compare = 4};
        grid_program(&p, SGX535_VERTEX_SAMPLE_COMPARE);
        CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
        grid_program(&p, SGX535_VERTEX_SAMPLE_CUBE);
        CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
        forms[SAMPLER_A].target = SGX535_VERTEX_TARGET_2D;
        CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
        grid_program(&p, SGX535_VERTEX_SAMPLE);
        CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
        grid_program(&p, SGX535_VERTEX_SAMPLE_COMPARE);
        CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_OK);
        forms[SAMPLER_A].expand = 0;
        CHECK(sgx535_vertex_nir_link_forms(&p, full, tc, 1, 0, forms, &c) ==
              SGX535_VERTEX_UNSUPPORTED);
    }
    grid.compare = 0;
}
/* Reads with GL's level and filter chosen in USE (sgx535_vertex_sampler.levels, select, cube)
 * on the USSE model against GL: a stride chain under each mip filter and filter pair (c = 0.5
 * for mag LINEAR under min NEAREST), a compared chain, a padded volume's one level and its mip
 * chain (each level mapped into its stored texels, whose padding is a poison), a decoded sRGB
 * chain's select, and a padded cube's REMAP, CHAIN and POT_BASE reads. */
static const float level_coords[][4][4] = {
    {{0.1f, 0.3f, 0.2f, 0.3f},
     {0.45f, 0.8f, 0.7f, 0.7f},
     {0.62f, 0.1f, 0.4f, 1.2f},
     {0.9f, 0.6f, 0.9f, 2.6f}},
    {{-0.3f, 0.3f, 0.6f, 0.45f},
     {1.2f, -0.4f, 0.3f, 1.55f},
     {0.33f, 0.71f, 0.15f, -0.5f},
     {0.77f, 0.25f, 0.85f, 3.4f}},
};
static void level_sweep(const struct sgx535_vertex_sampler *form)
{
    for (unsigned k = 0; k < sizeof(level_coords) / sizeof(*level_coords); k++) {
        float coord[4][4];
        memcpy(coord, level_coords[k], sizeof(coord));
        grid_run(form, coord);
    }
}
static void test_expanded_levels(void)
{
    /* mip, min LINEAR, mag LINEAR, the cutoff at 0.5; the last is one level under a mip filter */
    static const uint8_t filters[][4] = {{1, 0, 0}, {1, 0, 1, 1}, {1, 1, 1}, {2, 0, 0},   {2, 1, 1},
                                         {2, 1, 0}, {0, 1, 0},    {0, 0, 1}, {0, 0, 1, 1}};
    static const uint8_t texels[] = {SGX535_VERTEX_TEXEL_U8X4, SGX535_VERTEX_TEXEL_U8,
                                     SGX535_VERTEX_TEXEL_U88,  SGX535_VERTEX_TEXEL_F16X4,
                                     SGX535_VERTEX_TEXEL_F32,  SGX535_VERTEX_TEXEL_F32X4};
    for (unsigned t = 0; t < sizeof(texels); t++)
        for (unsigned n = 0; n < sizeof(filters) / sizeof(*filters); n++) {
            grid = (__typeof__(grid)){.w = 7,
                                      .h = 5,
                                      .texel = texels[t],
                                      .levels = 3,
                                      .lod = {0.25f, -1.0f, 2.75f, 16.0f}};
            level_sweep(&(struct sgx535_vertex_sampler){
                .texel = texels[t],
                .expand = 1,
                .wrap = {SGX535_VERTEX_WRAP_REPEAT, SGX535_VERTEX_WRAP_MIRRORED},
                .levels = filters[n][0] ? 3 : 1,
                .mip = filters[n][0],
                .min_linear = filters[n][1],
                .mag_linear = filters[n][2],
                .lod_cutoff = filters[n][3]});
        }
    /* a depth chain's compare per tap, then the levels' weights */
    grid = (__typeof__(grid)){.w = 7,
                              .h = 5,
                              .texel = SGX535_VERTEX_TEXEL_F32,
                              .compare = 1,
                              .levels = 3,
                              .lod = {0.0f, -1.0f, 8.0f, 16.0f}};
    for (unsigned func = 2; func <= 7; func += 5)
        level_sweep(&(struct sgx535_vertex_sampler){.texel = SGX535_VERTEX_TEXEL_F32,
                                                    .expand = 1,
                                                    .levels = 3,
                                                    .mip = 2,
                                                    .min_linear = 1,
                                                    .mag_linear = 1,
                                                    .compare = (uint8_t)func});
    /* a depth chain's bordered compare, and its GL_CLAMP under LINEAR filters: outside, a level's
     * taps take the border depth's pass (the BORDER constant of the channel that reads R) */
    grid.border_depth = 0.40625f;
    for (unsigned c = 0; c < 4u; c++)
        grid.border[c] = c == 3u ? 1.0f : grid.border_depth;
    for (unsigned func = 2; func <= 7; func += 5)
        for (unsigned clamp = 0; clamp < 2; clamp++)
            for (unsigned k = 0; k < sizeof(level_coords) / sizeof(*level_coords); k++) {
                float coord[4][4];
                memcpy(coord, level_coords[k], sizeof(coord));
                for (unsigned px = 0; px < 4; px++)
                    for (unsigned a = 0; a < 2; a++)
                        coord[px][a] = coord[px][a] * 1.5f - 0.25f;
                grid_run(
                    &(struct sgx535_vertex_sampler){
                        .texel = SGX535_VERTEX_TEXEL_F32,
                        .expand = 1,
                        .wrap = {SGX535_VERTEX_WRAP_BORDER,
                                 clamp ? SGX535_VERTEX_WRAP_CLAMP : SGX535_VERTEX_WRAP_BORDER},
                        .levels = 3,
                        .mip = 2,
                        .min_linear = 1,
                        .mag_linear = 1,
                        .compare = (uint8_t)func},
                    coord);
            }
    /* a colour chain's GL_CLAMP and border under each filter pair: a bilinear level read
     * borders GL_CLAMP by its own filter (the form's linear stays 0 on a chain), a nearest one
     * takes the edge */
    for (unsigned n = 0; n < sizeof(filters) / sizeof(*filters); n++)
        for (unsigned axis = 0; axis < 2u; axis++) {
            grid = (__typeof__(grid)){.w = 7,
                                      .h = 5,
                                      .texel = SGX535_VERTEX_TEXEL_U8X4,
                                      .levels = 3,
                                      .border = {0.25f, 0.5f, 0.75f, 1.0f},
                                      .lod = {0.25f, -1.0f, 2.75f, 16.0f}};
            level_sweep(&(struct sgx535_vertex_sampler){
                .texel = SGX535_VERTEX_TEXEL_U8X4,
                .expand = 1,
                .wrap = {axis ? SGX535_VERTEX_WRAP_BORDER : SGX535_VERTEX_WRAP_CLAMP,
                         axis ? SGX535_VERTEX_WRAP_CLAMP : SGX535_VERTEX_WRAP_BORDER},
                .levels = filters[n][0] ? 3 : 1,
                .mip = filters[n][0],
                .min_linear = filters[n][1],
                .mag_linear = filters[n][2],
                .lod_cutoff = filters[n][3]});
        }
    /* a padded volume's one level under LINEAR filters with GL_CLAMP on every axis */
    grid = (__typeof__(grid)){.w = 5,
                              .h = 3,
                              .d = 3,
                              .p = {8, 4, 4},
                              .texel = SGX535_VERTEX_TEXEL_U8X4,
                              .levels = 1,
                              .border = {0.25f, 0.5f, 0.75f, 1.0f},
                              .lod = {0.0f, -1.0f, 8.0f, 16.0f}};
    level_sweep(&(struct sgx535_vertex_sampler){
        .texel = SGX535_VERTEX_TEXEL_U8X4,
        .expand = 1,
        .target = SGX535_VERTEX_TARGET_3D,
        .wrap = {SGX535_VERTEX_WRAP_CLAMP, SGX535_VERTEX_WRAP_CLAMP, SGX535_VERTEX_WRAP_CLAMP},
        .levels = 1,
        .min_linear = 1,
        .mag_linear = 1,
        .volume = 1});
    /* a padded volume: logical 5 x 3 x 3 in stored 8 x 4 x 4 */
    for (unsigned n = 0; n < sizeof(filters) / sizeof(*filters); n++) {
        grid = (__typeof__(grid)){.w = 5,
                                  .h = 3,
                                  .d = 3,
                                  .p = {8, 4, 4},
                                  .texel = SGX535_VERTEX_TEXEL_U8X4,
                                  .levels = 3,
                                  .lod = {0.0f, -1.0f, 8.0f, 16.0f}};
        level_sweep(&(struct sgx535_vertex_sampler){
            .texel = SGX535_VERTEX_TEXEL_U8X4,
            .expand = 1,
            .target = SGX535_VERTEX_TARGET_3D,
            .wrap = {SGX535_VERTEX_WRAP_REPEAT, SGX535_VERTEX_WRAP_HW, SGX535_VERTEX_WRAP_MIRRORED},
            .levels = filters[n][0] ? 3 : 1,
            .mip = filters[n][0],
            .min_linear = filters[n][1],
            .mag_linear = filters[n][2],
            .lod_cutoff = filters[n][3],
            .volume = 1});
    }
    /* a decoded sRGB chain or level under every filter: each level's words without gamma (one
     * level's the decode words), each tap decoded before its weights */
    for (unsigned n = 0; n < sizeof(filters) / sizeof(*filters); n++) {
        grid = (__typeof__(grid)){.w = 8,
                                  .h = 4,
                                  .texel = SGX535_VERTEX_TEXEL_U8X4,
                                  .decode = 1,
                                  .levels = filters[n][0] ? 3 : 1,
                                  .lod = {0.0f, -1.0f, 8.0f, 16.0f}};
        level_sweep(&(struct sgx535_vertex_sampler){
            .texel = SGX535_VERTEX_TEXEL_U8X4,
            .expand = 1,
            .decode = 1,
            .wrap = {SGX535_VERTEX_WRAP_HW, SGX535_VERTEX_WRAP_REPEAT},
            .levels = filters[n][0] ? 3 : 1,
            .mip = filters[n][0],
            .min_linear = filters[n][1],
            .mag_linear = filters[n][2],
            .lod_cutoff = filters[n][3]});
    }
    /* a decoded sRGB chain: bilinear level 0 up to lambda 0.5, else the unit's nearest level */
    grid = (__typeof__(grid)){.w = 8,
                              .h = 4,
                              .texel = SGX535_VERTEX_TEXEL_U8X4,
                              .decode = 1,
                              .levels = 3,
                              .lod = {0.0f, -1.0f, 8.0f, 16.0f}};
    level_sweep(&(struct sgx535_vertex_sampler){
        .texel = SGX535_VERTEX_TEXEL_U8X4, .expand = 1, .decode = 1, .lod = 1, .select = 1});
    /* cubes: logical 5 in stored 8 (REMAP, CHAIN), a POT chain read from level 1, and one whose
     * level the unit picks at the read's LOD */
    static const float directions[][4][4] = {
        {{0.9f, 0.2f, -0.3f, 0.2f},
         {-0.8f, 0.5f, 0.1f, 0.8f},
         {0.3f, 0.95f, -0.4f, 1.7f},
         {0.2f, -0.85f, 0.6f, 2.4f}},
        {{0.1f, 0.3f, 0.9f, 0.6f},
         {-0.45f, -0.2f, -0.99f, 1.4f},
         {0.7f, -0.1f, 0.65f, -1.0f},
         {-0.3f, 0.6f, 0.5f, 0.4f}},
    };
    static const struct {
        unsigned n, p, levels;
        uint8_t cube, first, mip;
    } cubes[] = {{5, 8, 1, SGX535_FS_PADDED_REMAP, 0, 0},
                 {5, 8, 3, SGX535_FS_PADDED_CHAIN, 0, 1},
                 {8, 8, 4, SGX535_FS_PADDED_POT_BASE, 1, 1},
                 {8, 8, 4, SGX535_FS_PADDED_POT_BASE, 2, 0},
                 {8, 0, 4, 0, 0, 0}};
    /* MIN_LOD and MAX_LOD: none, one level left (inside, the last, past it), and MIN_LOD above
     * MAX_LOD, which wins */
    static const float clamps[][2] = {
        {-1.0f, 8.0f}, {1.0f, 1.0f}, {2.0f, 1000.0f}, {50.0f, 1000.0f}, {3.0f, 1.0f}};
    /* each also as an sRGB view: its storage's TEXTURE_DECODE words, decoded in USE */
    for (unsigned run = 0; run < 2u * sizeof(clamps) / sizeof(*clamps); run++)
        for (unsigned n = 0; n < sizeof(cubes) / sizeof(*cubes); n++)
            for (unsigned k = 0; k < sizeof(directions) / sizeof(*directions); k++) {
                const unsigned decode = run & 1u;
                const float *clamp = clamps[run >> 1];
                float coord[4][4];
                grid = (__typeof__(grid)){.w = cubes[n].n,
                                          .p = {cubes[n].p},
                                          .cube = true,
                                          .texel = SGX535_VERTEX_TEXEL_U8X4,
                                          .decode = (uint8_t)decode,
                                          .levels = cubes[n].levels,
                                          .lod = {0.0f, clamp[0], clamp[1], 16.0f}};
                memcpy(coord, directions[k], sizeof(coord));
                grid_run(&(struct sgx535_vertex_sampler){.texel = SGX535_VERTEX_TEXEL_U8X4,
                                                         .expand = 1,
                                                         .decode = (uint8_t)decode,
                                                         .target = SGX535_VERTEX_TARGET_CUBE,
                                                         .mip = cubes[n].mip,
                                                         .lod = run > 1u,
                                                         .cube = cubes[n].cube,
                                                         .cube_levels = (uint8_t)cubes[n].levels,
                                                         .cube_first = cubes[n].first},
                         coord);
            }
    grid = (__typeof__(grid)){0};
    /* the deepest chains a capture names: within the program's limits, or refused by name (a
     * read past them); a 2048-sided chain, trilinear and wrapped, fits */
    static const struct {
        struct sgx535_vertex_sampler form;
        bool fits;
    } deep[] = {
        {{.texel = SGX535_VERTEX_TEXEL_U8X4,
          .wrap = {1, 2},
          .levels = 12,
          .mip = 2,
          .min_linear = 1,
          .mag_linear = 1},
         true},
        {{.texel = SGX535_VERTEX_TEXEL_U8X4,
          .target = SGX535_VERTEX_TARGET_3D,
          .wrap = {1, 0, 2},
          .levels = 4,
          .mip = 2,
          .min_linear = 1,
          .mag_linear = 1,
          .volume = 1},
         true},
        {{.texel = SGX535_VERTEX_TEXEL_U8X4,
          .target = SGX535_VERTEX_TARGET_CUBE,
          .mip = 1,
          .cube = SGX535_FS_PADDED_CHAIN,
          .cube_levels = 11},
         true},
        {{.texel = SGX535_VERTEX_TEXEL_D24S8,
          .levels = 12,
          .mip = 2,
          .min_linear = 1,
          .mag_linear = 1},
         true},
        {{.texel = SGX535_VERTEX_TEXEL_U8X4,
          .target = SGX535_VERTEX_TARGET_3D,
          .wrap = {1, 0, 2},
          .levels = 8,
          .mip = 2,
          .min_linear = 1,
          .mag_linear = 1,
          .volume = 1},
         true},
        {{.texel = SGX535_VERTEX_TEXEL_F16X4,
          .wrap = {1, 2},
          .levels = 12,
          .mip = 2,
          .min_linear = 1,
          .mag_linear = 1},
         true},
        {{.texel = SGX535_VERTEX_TEXEL_F32X4,
          .wrap = {1, 2},
          .levels = 12,
          .mip = 2,
          .min_linear = 1,
          .mag_linear = 1},
         false},
    };
    for (unsigned n = 0; n < sizeof(deep) / sizeof(*deep); n++) {
        static struct sgx535_vertex_nir_program p, x;
        static const struct sgx535_vertex_tc tc[1] = {{32, 4, 0, 0, 0}};
        uint8_t full[SGX535_VERTEX_INPUTS];
        struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
        struct sgx535_vertex_code c;
        memset(full, 4, sizeof(full));
        forms[SAMPLER_A] = deep[n].form;
        forms[SAMPLER_A].expand = 1;
        grid_program(&p, deep[n].form.target != SGX535_VERTEX_TARGET_2D ? SGX535_VERTEX_SAMPLE_CUBE
                                                                        : SGX535_VERTEX_SAMPLE);
        const enum sgx535_vertex_status e = sgx535_vertex_nir_texture(&p, forms, &x);
        CHECK(deep[n].fits
                  ? e == SGX535_VERTEX_OK && sgx535_vertex_nir_link_forms(&x, full, tc, 1, 0, forms,
                                                                          &c) == SGX535_VERTEX_OK
                  : e != SGX535_VERTEX_OK);
    }
}
/* GL's lambda in USE: the LOD plus the sampler's bias within its limit, clamped to
 * [MIN_LOD, MAX_LOD], then the magnification cutoff (lambda <= 0.5 reads level 0 at -1); the
 * unit's words carry no bias. A bilinear read's taps read level 0 at LOD 0. */
static void test_expanded_lod(void)
{
    const float lods[4] = {1.5f, -2.0f, 0.6f, 2.9f};
    float coord[4][4];
    grid = (__typeof__(grid)){
        .w = 4, .h = 2, .texel = SGX535_VERTEX_TEXEL_F32X4, .lod = {4.0f, 0.25f, 3.0f, 1.0f}};
    for (unsigned px = 0; px < 4; px++) {
        memcpy(coord[px], grid_coords[0][px], sizeof(coord[px]));
        coord[px][3] = lods[px];
    }
    for (unsigned cutoff = 0; cutoff < 2; cutoff++) {
        const struct sgx535_vertex_sampler form = {.texel = SGX535_VERTEX_TEXEL_F32X4,
                                                   .lod_cutoff = (uint8_t)cutoff,
                                                   .expand = 1,
                                                   .lod = 1};
        grid_run(&form, coord);
        for (unsigned px = 0; px < 4; px++) {
            float lambda = fminf(fmaxf(lods[px] + 1.0f, 0.25f), 3.0f);
            if (cutoff && 2.0f * lambda - 1.0f <= 0.0f)
                lambda = -1.0f;
            CHECK(grid.seen_lod[px] == lambda);
        }
    }
    grid.lod[0] = -7.0f; /* a negative bias past its limit */
    grid_run(
        &(struct sgx535_vertex_sampler){.texel = SGX535_VERTEX_TEXEL_F32X4, .expand = 1, .lod = 1},
        coord);
    for (unsigned px = 0; px < 4; px++)
        CHECK(grid.seen_lod[px] == fminf(fmaxf(lods[px] - 1.0f, 0.25f), 3.0f));
    /* without LOD words the read takes the program's LOD as it is */
    grid_run(&(struct sgx535_vertex_sampler){.texel = SGX535_VERTEX_TEXEL_F32X4, .expand = 1},
             coord);
    for (unsigned px = 0; px < 4; px++)
        CHECK(grid.seen_lod[px] == lods[px]);
    grid_run(
        &(struct sgx535_vertex_sampler){
            .texel = SGX535_VERTEX_TEXEL_F32X4, .expand = 1, .linear = 1, .lod = 1},
        coord);
    for (unsigned px = 0; px < 4; px++)
        CHECK(grid.seen_lod[px] == 0.0f);
}
/* Member by member: a copy need not keep the padding between them. */
static bool same_instruction(const struct sgx535_vertex_instruction *a,
                             const struct sgx535_vertex_instruction *b)
{
    for (unsigned i = 0; i < 4; i++)
        if (a->source[i].kind != b->source[i].kind || a->source[i].negate != b->source[i].negate ||
            a->source[i].absolute != b->source[i].absolute ||
            a->source[i].index != b->source[i].index)
            return false;
    return a->opcode == b->opcode && a->output == b->output && a->reg == b->reg &&
           a->condition == b->condition && a->uniform == b->uniform && a->target == b->target;
}
/* A sampler without EXPAND keeps the link's own read: the expansion copies the program; a
 * program that does not fit is refused and a bad call is invalid. */
static void test_expanded_plain(void)
{
    static struct sgx535_vertex_nir_program p, x;
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
    texel_program(&p, true);
    forms[SAMPLER_B].expand = 1;
    forms[SAMPLER_B].texel = SGX535_VERTEX_TEXEL_F32X4;
    CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_OK);
    /* sampler A's read, CHANNELs and state words are as they were; B's are reads of four planes,
     * the first through the words' old place and three more triples */
    for (unsigned i = 0; i < 5; i++)
        CHECK(same_instruction(&x.instruction[i], &p.instruction[i]));
    unsigned reads = 0;
    for (uint32_t i = 0; i < x.count; i++)
        if (x.instruction[i].opcode == SGX535_VERTEX_SAMPLE && reads++)
            CHECK(x.instruction[i].target ==
                  (reads == 2u ? (uint32_t)STATE_B : p.constant_count + 3u * (reads - 3u)));
    CHECK(reads == 5u && x.constant_count == p.constant_count + 9u);
    CHECK(!memcmp(x.constant, p.constant, STATE_B * sizeof(*x.constant)));
    /* a read of one plane needs no more constants, so it fits a program that has them all */
    forms[SAMPLER_B].texel = SGX535_VERTEX_TEXEL_F32;
    p.constant_count = SGX535_VERTEX_CONSTANTS;
    CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_OK);
    CHECK(x.constant_count == SGX535_VERTEX_CONSTANTS);
    forms[SAMPLER_B].texel = SGX535_VERTEX_TEXEL_F32X4;
    CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
    p.constant_count = 11;
    forms[SAMPLER_B].expand = 0;
    forms[SAMPLER_B].texel = SGX535_VERTEX_TEXEL_U8X4;
    CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_OK && x.count == p.count);
    for (uint32_t i = 0; i < p.count; i++)
        CHECK(same_instruction(&x.instruction[i], &p.instruction[i]));
    CHECK(sgx535_vertex_nir_texture(&p, forms, &p) == SGX535_VERTEX_INVALID);
    CHECK(sgx535_vertex_nir_texture(NULL, forms, &x) == SGX535_VERTEX_INVALID);
    CHECK(sgx535_vertex_nir_texture(&p, NULL, &x) == SGX535_VERTEX_INVALID);
    /* a bilinear volume of RGBA32F past the instructions of a program */
    p.count = SGX535_VERTEX_MAX_INSTRUCTIONS - 8u;
    for (uint32_t i = 10; i < p.count; i++)
        p.instruction[i] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SPA(0)}};
    forms[SAMPLER_A] = (struct sgx535_vertex_sampler){
        .texel = SGX535_VERTEX_TEXEL_F32X4, .expand = 1, .linear = 1};
    CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
}

/* Each plane's read has all the state words of its core's reads in a row, in the order of their
 * numbers: of the first set in the place of the sampler's constants, of the others behind it. */
static void test_expanded_words(void)
{
    static struct sgx535_vertex_nir_program p, x;
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
    forms[SAMPLER_A].expand = 1;
    forms[SAMPLER_A].texel = SGX535_VERTEX_TEXEL_F32X4;
    for (uint8_t core = 0; core < SGX_USE_CORES; core++) {
        const uint32_t words = core == SGX_USE_SGX545 ? 4 : 3;
        uint32_t reads = 0;
        texel_program(&p, false);
        p.core = core;
        for (uint32_t w = 0; w < words; w++)
            p.constant[STATE_A + w] =
                (struct sgx535_vertex_constant){SGX535_VERTEX_TEXTURE, SAMPLER_A << 2 | w};
        CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_OK);
        for (uint32_t i = 0; i < x.count; i++) {
            const uint32_t at = x.instruction[i].target;
            if (x.instruction[i].opcode != SGX535_VERTEX_SAMPLE)
                continue;
            CHECK(at == (reads ? p.constant_count + words * (reads - 1u) : (uint32_t)STATE_A));
            for (uint32_t w = 0; w < words; w++)
                CHECK(at + w < x.constant_count && x.constant[at + w].kind == SGX535_VERTEX_STATE &&
                      x.constant[at + w].value == ((uint32_t)SGX535_FS_CONSTANT_TEXTURE << 16 |
                                                   SAMPLER_A << 4 | reads << 2 | w));
            reads++;
        }
        CHECK(reads == 4u && x.constant_count == p.constant_count + 3u * words);
    }
}

/* A program with every SA register taken has none for an RGBA32F read's further planes: whole vec4s
 * of CB0 are then read from the draw's copy, those read least outside loops, in each block of code
 * anew. Dwords that a task-uniform instruction reads or an output or the position copies stay. */
static void test_expanded_spill(void)
{
    enum { FIRST = 11, LIMIT = FIRST, COPIED = 15, LOOPED = 19, PLACED = 23, REST = 27, END = 127 };
    enum { MEMORY = 8, CB0 = 1 };
    static struct sgx535_vertex_nir_program p, x;
    static const uint32_t nop_end[2] = {SGX535_VERTEX_NOP_END_LOW, SGX535_VERTEX_NOP_END_HIGH};
    static const struct sgx535_vertex_tc tc[3] = {
        {32, 4, 0, 0, 0}, {33, 4, 0, 0, 0}, {34, 4, 0, 0, 0}};
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
    struct sgx535_sim sim = {.sample = grid_sample};
    struct sgx535_vertex_code c;
    uint32_t words[2u * SGX535_VERTEX_MAX_CODE], cb0[CB0 + 256 + 3], fetched = 0;
    float number[4 + END - FIRST];
    uint8_t full[SGX535_VERTEX_INPUTS];
    memset(full, 4, sizeof(full));
    grid = (__typeof__(grid)){.w = 4, .h = 2, .texel = SGX535_VERTEX_TEXEL_F32X4};
    forms[SAMPLER_A] =
        (struct sgx535_vertex_sampler){.texel = SGX535_VERTEX_TEXEL_F32X4, .expand = 1};
    grid_program(&p, SGX535_VERTEX_SAMPLE);
    p.memory_words = MEMORY;
    p.constant_count = SGX535_VERTEX_CONSTANTS;
    for (uint32_t k = FIRST; k < END; k++)
        p.constant[k] = (struct sgx535_vertex_constant){SGX535_VERTEX_WORD, 4u + k - FIRST};
    p.constant[END] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 0x3c010204u};
    p.snorm8 = p.snorm16 = END;
#define PUT(...)                                                                                   \
    (p.instruction[p.count] = (struct sgx535_vertex_instruction){__VA_ARGS__}, (uint16_t)p.count++)
#define REG(n) {SGX535_VERTEX_REGISTER, 0, 0, n}
    /* two rounds of a loop that adds up four words; a branch over a block that reads the others;
     * then all of those again. What the branches compare is computed from the uniforms. */
    PUT(.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SSA(1)}, .reg = 1, .uniform = 1);
    PUT(.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SSA(1)}, .reg = 2);
    const uint16_t top = (uint16_t)p.count;
    for (uint16_t k = LOOPED; k < PLACED; k++)
        PUT(.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {SSA(k), SPA(5), REG(1)},
            .reg = 2);
    PUT(.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {REG(0), SSA(2), SSA(2)}, .reg = 1,
        .uniform = 1);
    const uint16_t rounds = PUT(.opcode = SGX535_VERTEX_MAD, .output = -1,
                                .source = {SSA(LIMIT), SSA(2), SSA(1)}, .uniform = 1);
    PUT(.opcode = SGX535_VERTEX_TEST, .output = -1, .source = {REG(0), SV(rounds)},
        .condition = SGX535_VERTEX_LT, .uniform = 1);
    PUT(.opcode = SGX535_VERTEX_BR, .output = -1, .condition = SGX535_VERTEX_IF_P0, .target = top,
        .uniform = 1);
    const uint16_t less = PUT(.opcode = SGX535_VERTEX_MAD, .output = -1,
                              .source = {SSA(LIMIT + 1), SSA(2), SSA(1)}, .uniform = 1);
    PUT(.opcode = SGX535_VERTEX_TEST, .output = -1, .source = {SV(less), SSA(2)},
        .condition = SGX535_VERTEX_LT, .uniform = 1);
    const uint16_t over = PUT(.opcode = SGX535_VERTEX_BR, .output = -1,
                              .condition = SGX535_VERTEX_IF_P0, .uniform = 1);
    for (uint16_t k = REST; k < END; k++)
        PUT(.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {SSA(k), SPA(5), REG(1)},
            .reg = 2);
    p.instruction[over].target = (uint16_t)p.count;
    uint16_t sum = PUT(.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SSA(1)}), sums = sum;
    for (uint16_t k = REST; k < END; k++) {
        sum = PUT(.opcode = SGX535_VERTEX_MAD, .output = -1,
                  .source = {SPA(5), {SGX535_VERTEX_CONSTANT, k & 1u, k >> 1 & 1u, k}, SV(sum)});
        sums =
            PUT(.opcode = SGX535_VERTEX_MAD, .output = -1, .source = {SV(sum), SSA(2), SV(sums)});
    }
    const uint16_t looped = PUT(.opcode = SGX535_VERTEX_MOV, .output = -1, .source = {REG(1)});
    const uint16_t alike = PUT(.opcode = SGX535_VERTEX_MAD, .output = -1,
                               .source = {SSA(LIMIT + 3), SSA(2), SSA(1)}, .uniform = 1);
#undef PUT
#undef REG
    output(&p, 1, 33, 15, false);
    output(&p, 2, 34, 15, false);
    p.output[1].source[0] = (struct sgx535_vertex_source)SV(sum);
    p.output[1].source[1] = (struct sgx535_vertex_source)SV(sums);
    p.output[1].source[2] = (struct sgx535_vertex_source)SV(looped);
    p.output[1].source[3] = (struct sgx535_vertex_source)SV(alike);
    for (uint16_t k = 0; k < 4; k++)
        p.output[2].source[k] = (struct sgx535_vertex_source)SSA(COPIED + k),
        p.position[k] = (struct sgx535_vertex_source)SSA(PLACED + k);
    p.input_count = 2;
    /* the texture's words behind the uniforms, where fetched ones before them move them */
    for (uint16_t k = 0, from = p.instruction[0].target; k < 3; k++) {
        const uint16_t a = (uint16_t)(from + k), b = (uint16_t)(END - 3 + k);
        const struct sgx535_vertex_constant word = p.constant[b];
        p.constant[b] = p.constant[a], p.constant[a] = word;
        for (uint32_t i = 0; i < p.count; i++)
            for (unsigned n = 0; n < 3; n++)
                if (p.instruction[i].source[n].kind == SGX535_VERTEX_CONSTANT &&
                    p.instruction[i].source[n].index == b)
                    p.instruction[i].source[n].index = a;
    }
    p.instruction[0].target = END - 3;

    CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
    CHECK(sgx535_vertex_nir_texture_spill(&p, forms, &x) == SGX535_VERTEX_OK);
    /* nine words and the mask: three vec4s, which each of the two blocks loads once */
    for (uint32_t k = 0; k < x.count; k++) {
        const uint8_t opcode = x.instruction[k].opcode;
        fetched += opcode == SGX535_VERTEX_LOAD4;
        /* no load for an instance that is not there */
        CHECK((opcode != SGX535_VERTEX_LOAD4 && opcode != SGX535_VERTEX_LOAD_LANE) ||
              !x.instruction[k].uniform);
    }
    CHECK(fetched == 6u && x.constant_count == SGX535_VERTEX_CONSTANTS + 10u - 12u);
    CHECK(x.cb0_words == 4u + END - FIRST); /* the last vec4 is the first one taken */
    CHECK(!memcmp(&x.constant[x.snorm8], &p.constant[END], sizeof(*x.constant)) &&
          x.snorm16 == x.snorm8);
    for (uint32_t k = FIRST; k < REST; k++) {
        uint32_t at = 0;
        while (at < x.constant_count && (x.constant[at].kind != SGX535_VERTEX_WORD ||
                                         x.constant[at].value != p.constant[k].value))
            at++;
        CHECK(at < x.constant_count);
    }
    CHECK(sgx535_vertex_nir_link_forms(&x, full, tc, 3, 0, forms, &c) == SGX535_VERTEX_OK);
    memcpy(words, c.words, 8u * c.instruction_count);
    memcpy(words + 2u * (c.instruction_count - 1u), nop_end, sizeof(nop_end));

    /* the copy: a dword ahead, the memory words, then CB0, whose dword W is NUMBER[W]: 2 W + 1,
     * negative for every third W */
    for (uint32_t k = 0; k < sizeof(cb0) / sizeof(*cb0); k++)
        cb0[k] = 0x7fc0beefu;
    for (uint32_t w = 4; w < 4u + END - FIRST; w++)
        number[w] = (w % 3u ? 1.0f : -1.0f) * (float)(2u * w + 1u);
    number[4] = 2.0f; /* the loop's rounds */
    number[5] = 0.0f; /* less than 1: the block is skipped */
    memcpy(&cb0[CB0 + MEMORY + 4], &number[4], sizeof(number) - 4u * sizeof(*number));
    grid_constants(&x, sim.sa);
    sim.sa[0] = 0x12345000u;
    sim.memory = cb0, sim.memory_base = 0x12345000u;
    sim.memory_words = sizeof(cb0) / sizeof(*cb0);
    for (uint32_t k = 0; k < x.constant_count; k++)
        if (x.constant[k].kind == SGX535_VERTEX_WORD)
            sim.sa[k] = cb0[CB0 + MEMORY + x.constant[k].value];
        else if (x.constant[k].kind == SGX535_VERTEX_CB0_MASK)
            sim.sa[k] = 255u;
    for (unsigned px = 0; px < 4; px++)
        for (unsigned k = 0; k < 8; k++)
            sim.pixel[px].pa[k] = bits_of(&(float){k < 4 ? grid_coords[0][px][k] : (float)px});
    sim.sample_data = &sim;
    sim.invalid[2] = true; /* an instance that no fetch reaches still takes the task's branches */
    grid.reads = 0;
    CHECK(sgx535_sim_run(&sim, words, c.instruction_count) && grid.reads == 12u);
    for (unsigned px = 0; px < 4; px++) {
        float want[16] = {0}, got[16];
        if (sim.invalid[px])
            continue;
        for (unsigned k = 0; k < 4; k++) {
            want[k] = number[4 + PLACED - FIRST + k];
            want[4 + k] = gl_read(&forms[SAMPLER_A], grid_coords[0][px], k);
            want[12 + k] = number[4 + COPIED - FIRST + k];
        }
        for (uint32_t k = REST; k < END; k++) {
            const float read = number[4u + k - FIRST],
                        word = k >> 1 & 1u ? __builtin_fabsf(read) : read;
            want[8] += (k & 1u ? -word : word) * (float)px;
            want[9] += want[8];
        }
        for (uint32_t k = LOOPED; k < PLACED; k++)
            want[10] += 2.0f * number[4u + k - FIRST] * (float)px;
        want[11] = number[7];
        memcpy(got, sim.pixel[px].o, sizeof(got));
        for (unsigned k = 0; k < 16; k++)
            CHECK(got[k] == want[k]);
    }
    /* one plane fits: nothing to make room for */
    forms[SAMPLER_A].texel = SGX535_VERTEX_TEXEL_F32;
    CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_OK);
    CHECK(sgx535_vertex_nir_texture_spill(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
    forms[SAMPLER_A].texel = SGX535_VERTEX_TEXEL_F32X4;
    /* past the instructions once the constants fit: no try with more fetched follows */
    const uint32_t count = p.count;
    while (p.count < SGX535_VERTEX_MAX_INSTRUCTIONS)
        p.instruction[p.count++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SPA(0)}};
    CHECK(sgx535_vertex_nir_texture_spill(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
    CHECK(x.constant_count == SGX535_VERTEX_CONSTANTS + 10u - 12u);
    p.count = count;
    /* a program that has no uniform to give stays refused */
    for (uint32_t k = 0; k < END; k++)
        if (p.constant[k].kind == SGX535_VERTEX_WORD)
            p.constant[k].kind = SGX535_VERTEX_INTEGER;
    CHECK(sgx535_vertex_nir_texture_spill(&p, forms, &x) == SGX535_VERTEX_UNSUPPORTED);
}

/* The first thing without an SA register is not always a plane's word: it can be a literal of the read
 * or the mask of the fetches that made room. Programs that leave none to twenty registers, with a
 * read that mirrors a coordinate, which takes literals, and with one that does not: each that is
 * refused for its constants fits with uniforms fetched. */
static void test_expanded_last_register(void)
{
    static struct sgx535_vertex_nir_program p, x;
    static struct sgx535_vertex_code c;
    static const struct sgx535_vertex_tc tc[2] = {{32, 4, 0, 0, 0}, {33, 4, 0, 0, 0}};
    uint8_t full[SGX535_VERTEX_INPUTS];
    memset(full, 4, sizeof(full));
    for (unsigned n = 0; n < 42u; n++) {
        struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
        const uint32_t count = SGX535_VERTEX_CONSTANTS - n / 2u;
        forms[SAMPLER_A] =
            (struct sgx535_vertex_sampler){.texel = SGX535_VERTEX_TEXEL_F32X4, .expand = 1};
        if (n & 1u)
            forms[SAMPLER_A].wrap[0] = SGX535_VERTEX_WRAP_MIRRORED;
        grid_program(&p, SGX535_VERTEX_SAMPLE);
        const uint32_t first = p.constant_count;
        uint16_t sum = (uint16_t)p.count++;
        p.instruction[sum] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SSA(1)}};
        for (uint32_t k = first; k < count; k++) {
            p.constant[k] = (struct sgx535_vertex_constant){SGX535_VERTEX_WORD, k - first};
            p.instruction[p.count] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAD, .output = -1, .source = {SSA(k), SPA(5), SV(sum)}};
            sum = (uint16_t)p.count++;
        }
        p.constant_count = count;
        output(&p, 1, 33, 15, false);
        for (unsigned k = 0; k < 4; k++)
            p.output[1].source[k] = (struct sgx535_vertex_source)SV(sum);
        p.input_count = 2;
        const bool fits = sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_OK;
        CHECK(fits == (n / 2u >= (n & 1u ? 12u : 9u)));
        CHECK(sgx535_vertex_nir_texture_spill(&p, forms, &x) ==
              (fits ? SGX535_VERTEX_UNSUPPORTED : SGX535_VERTEX_OK));
        CHECK(fits || (x.cb0_words && sgx535_vertex_nir_link_forms(&x, full, tc, 2, 0, forms, &c) ==
                                          SGX535_VERTEX_OK));
    }
}

/* A read that is the same for all of a task's instances, coordinates and all, and after it uniforms
 * that are fetched to make room for its words. The read's own instructions stay the task's; the
 * fetches leave the invalid instances out, which have no address. */
static void test_expanded_uniform_read(void)
{
    static struct sgx535_vertex_nir_program p, x;
    static struct sgx535_vertex_code c;
    static const struct sgx535_vertex_tc tc[2] = {{32, 4, 0, 0, 0}, {33, 4, 0, 0, 0}};
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS] = {{0}};
    uint8_t full[SGX535_VERTEX_INPUTS];
    uint32_t fetches = 0, reads = 0;
    memset(full, 4, sizeof(full));
    forms[SAMPLER_A] =
        (struct sgx535_vertex_sampler){.texel = SGX535_VERTEX_TEXEL_F32X4, .expand = 1};
    grid_program(&p, SGX535_VERTEX_SAMPLE);
    for (unsigned k = 0; k < 3u; k++)
        p.instruction[0].source[k] = (struct sgx535_vertex_source)SSA(k & 1u);
    for (uint32_t i = 0; i < p.count; i++)
        p.instruction[i].uniform = 1;
    uint16_t sum = (uint16_t)p.count++;
    p.instruction[sum] = (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_MOV, .output = -1, .source = {SSA(1)}, .uniform = 1};
    for (uint32_t k = p.constant_count, first = k; k < SGX535_VERTEX_CONSTANTS; k++) {
        p.constant[k] = (struct sgx535_vertex_constant){SGX535_VERTEX_WORD, k - first};
        p.instruction[p.count] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD, .output = -1, .source = {SSA(k), SPA(5), SV(sum)}};
        sum = (uint16_t)p.count++;
    }
    p.constant_count = SGX535_VERTEX_CONSTANTS;
    output(&p, 1, 33, 15, false);
    for (unsigned k = 0; k < 4; k++)
        p.output[1].source[k] = (struct sgx535_vertex_source)SV(sum);
    p.input_count = 2;
    CHECK(sgx535_vertex_nir_texture_spill(&p, forms, &x) == SGX535_VERTEX_OK);
    for (uint32_t k = 0; k < x.count; k++) {
        const struct sgx535_vertex_instruction *in = &x.instruction[k];
        const bool fetch =
            in->opcode == SGX535_VERTEX_LOAD4 || in->opcode == SGX535_VERTEX_LOAD_LANE;
        fetches += fetch;
        reads += in->opcode == SGX535_VERTEX_SAMPLE;
        CHECK(!fetch || !in->uniform);
        CHECK(in->opcode != SGX535_VERTEX_SAMPLE || in->uniform);
    }
    CHECK(fetches && reads == 4u);
    CHECK(sgx535_vertex_nir_link_forms(&x, full, tc, 2, 0, forms, &c) == SGX535_VERTEX_OK);
}

int main(void)
{
    test_vertex_pds();
    test_secondary();
    test_link_scaled();
    test_link_half();
    test_link_unpack_again();
    test_link_unpack_random();
    test_link_fixed();
    test_link_word32();
    test_words();
    test_programs();
    test_branches();
    test_loop_release();
    test_loop_instructions();
    test_select();
    test_task_modes();
    test_link();
    test_link_one_factor();
    test_link_defaults();
    test_link_pressure();
    test_link_register_pressure();
    test_link_register_copies();
    test_link_unread_registers();
    test_code_cap_branch();
    test_page_of_code();
    test_link_select();
    test_link_varyings();
    test_link_unorm_color();
    test_link_from_z();
    test_position_matrix();
    test_position_input();
    test_link_point_size();
    test_indexed_load();
    test_indexed_integers();
    test_constants_overflow_memory();
    test_local_round_trip();
    test_local_fences();
    test_local_area_bounds();
    test_local_loop();
    test_local_target_group();
    test_local_load_groups();
    test_local_refusals();
    test_local_early_exit();
    test_local_temps();
    test_local_uniform();
    test_local_link();
    test_clip_encode();
    test_link_clip();
    test_clip_vertex_size();
    test_link_no_planes();
    test_passthrough();
    test_sample();
    test_sample_two();
    test_sample_unread();
    test_sample_lod_register();
    test_sample_branch();
    test_sample_loop();
    test_sample_target();
    test_sample_uniform();
    test_sample_refusals();
    test_clip_545();
    test_sample_temporaries();
    test_sample_cube();
    test_sample_cube_two();
    test_sample_cube_temporaries();
    test_sample_cube_uniform();
    test_sample_cube_refusals();
    test_sample_cutoff();
    test_sample_cube_cutoff();
    test_sample_cutoff_temporaries();
    test_sample_random();
    test_link_texel();
    test_link_texel_two();
    test_link_texel_refusals();
    test_expanded_plain();
    test_expanded_words();
    test_expanded_spill();
    test_expanded_last_register();
    test_expanded_uniform_read();
    test_expanded_2d();
    test_expanded_3d();
    test_expanded_lod();
    test_expanded_compare();
    test_expanded_levels();
    test_link_texel_cube();
    test_link_cutoff();
    test_tex_w_one_mask();
    printf("sgx535 vertex: %u checks\n", checks);
    return 0;
}
