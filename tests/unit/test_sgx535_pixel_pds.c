// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The pixel PDS program builder (src/raster/sgx535/sgx535_pixel_pds.c) against
 * EMGD-form program vectors (docs/hardware/3d.md#pixel-pds-and-isp-words): a small PDS
 * interpreter runs both, and the outputs must agree: DOUTU's first three
 * dwords, each DOUTI's iteration word (the other dwords of an iteration that
 * issues to the USE are not read). Then the refusals. CPU only. */
#include "sgx_fs.h"
#include "sgx_pixel_pds.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define MAX_OUTPUTS SGX535_PIXEL_PDS_MAX_OUTPUTS
struct output {
    uint32_t kind; /* 5 DOUTU, 2 DOUTI */
    uint32_t dword[4];
};

/* Run WORDS (DATA_WORDS of data, then code to HALT): the outputs, or -1 for
 * an instruction this interpreter does not know. MOVS: SRC1 22:18 names DS0
 * dwords 2n and 2n + 1, SRC2 17:13 DS1's; selects 12:11, 10:9, 8:7, 6:5 pick
 * one of the four; the output is 3:0. */
static int run(const uint32_t *words, uint32_t word_count, uint32_t data_words,
               struct output out[MAX_OUTPUTS])
{
    int n = 0;
    for (uint32_t pc = data_words; pc < word_count; pc++) {
        uint32_t w = words[pc], src[4];
        if (w == 0xaf000000u)
            return n;
        if ((w >> 24) != 0x07u || (w >> 23 & 1u) || n == (int)MAX_OUTPUTS)
            return -1;
        for (unsigned b = 0; b < 2; b++)
            for (unsigned j = 0; j < 2; j++) {
                uint32_t i = 2u * (w >> (b ? 13 : 18) & 31u) + j;
                src[2u * b + j] = words[(2u * (i / 8u) + b) * 8u + i % 8u];
            }
        out[n].kind = w & 15u;
        for (unsigned d = 0; d < 4; d++)
            out[n].dword[d] = src[w >> (11 - 2 * d) & 3u];
        n++;
    }
    return -1;
}

static const struct {
    const char *name;
    uint32_t link, temps, phase2, iteration_count, iteration[2];
    uint32_t emgd[16]; /* 12 data words, then code */
    uint32_t emgd_words;
} cases[] = {
    {"blend draw 2, a constant colour",
     0x710,
     1,
     0,
     0,
     {0},
     {0x00000710, 0x08000000, 0xff102030, 0xff102030, 0xff102030, 0xff102030, 0xff102030,
      0xff102030, 0x00000020, 0xff102030, 0xff102030, 0xff102030, 0x07000365, 0xaf000000},
     14},
    {"blend draw 1, a flat colour",
     0x510,
     1,
     0,
     1,
     {0x09c0a00f}, /* the backend's word: the builder marks the last issue */
     {0x00080510, 0x08000000, 0xff102030, 0xff102030, 0xff102030, 0xff102030, 0xff102030,
      0xff102030, 0x00000020, 0x0bc0a00f, 0xff102030, 0xff102030, 0x07000365, 0x070418a2,
      0xaf000000},
     15},
    {"alpha draw 3, punch-through",
     0x910,
     1,
     4,
     2,
     {0x0dc0a00f, 0x0d80e00f},
     {0x00080910, 0x09000017, 0x0f80e00f, 0, 0, 0, 0, 0, 0x00000020, 0x0dc0a00f, 0, 0, 0x07000365,
      0x070418a2, 0x07042362, 0xaf000000},
     16},
};

int main(void)
{
    struct sgx535_pixel_pds p;
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        struct sgx535_pixel_pds_request r = {cases[c].link,
                                             cases[c].temps,
                                             cases[c].phase2,
                                             cases[c].iteration_count,
                                             {0},
                                             0,
                                             {{{0}}},
                                             0};
        struct output ours[MAX_OUTPUTS], emgd[MAX_OUTPUTS];
        int n, m;
        memcpy(r.iteration, cases[c].iteration, sizeof(cases[c].iteration));
        CHECK(sgx535_pixel_pds_build(&r, &p));
        CHECK(p.data_words % 4u == 0 && p.word_count <= SGX535_PIXEL_PDS_MAX_WORDS);
        n = run(p.words, p.word_count, p.data_words, ours);
        m = run(cases[c].emgd, cases[c].emgd_words, 12, emgd);
        CHECK(n == (int)cases[c].iteration_count + 1 && m == n);
        for (int k = 0; k < n; k++) {
            unsigned compared = ours[k].kind == 5u ? 3u : 1u;
            CHECK(ours[k].kind == emgd[k].kind);
            for (unsigned d = 0; d < compared; d++)
                if (ours[k].dword[d] != emgd[k].dword[d]) {
                    fprintf(stderr, "%s: output %d dword %u: %08x, EMGD %08x\n", cases[c].name, k,
                            d, ours[k].dword[d], emgd[k].dword[d]);
                    return 1;
                }
        }
    }
    /* EMGD's c3 texture draw 3: a non-dependent read, its DOUTI (no USE
     * issue, TEXLASTISSUE added) and DOUTT; DOUTU0 waits for the texture */
    {
        static const uint32_t emgd_words[16] = {0x00100710, 0x10000000, 0x03fe0090, 0x0c050005,
                                                0,          0,          0,          0,
                                                0x00000020, 0x0c00f900, 0x60345000, 0,
                                                0x07000365, 0x070418a2, 0x07042364, 0xaf000000};
        struct sgx535_pixel_pds_request r = {0x710, 2, 0, 1, {0x0c00f100}, 1u, {{{0}}}, 0};
        struct output ours[MAX_OUTPUTS], emgd[MAX_OUTPUTS];
        int n, m;
        r.texture[0].word[0] = 0x03fe0090u, r.texture[0].word[1] = 0x0c050005u,
        r.texture[0].word[2] = 0x60345000u;
        CHECK(sgx535_pixel_pds_build(&r, &p));
        n = run(p.words, p.word_count, p.data_words, ours);
        m = run(emgd_words, 16, 12, emgd);
        CHECK(n == 3 && m == 3);
        for (int k = 0; k < n; k++) {
            CHECK(ours[k].kind == emgd[k].kind);
            for (unsigned d = 0; d < (ours[k].kind == 2u ? 1u : 3u); d++)
                CHECK(ours[k].dword[d] == emgd[k].dword[d]);
        }
        CHECK(ours[1].kind == 2u && ours[1].dword[0] == 0x0c00f900u);
        /* DOUTT has no place for a fourth texture word */
        r.texture[0].word[3] = 1u;
        CHECK(!sgx535_pixel_pds_build(&r, &p));
        r.texture[0].word[3] = 0;
        /* a texture mask past the iterations is refused */
        r.texture_mask = 2u;
        CHECK(!sgx535_pixel_pds_build(&r, &p));
    }
    /* EMGD's own one-output program is twelve data words; ours the same */
    CHECK(sgx535_pixel_pds_build(
              &(struct sgx535_pixel_pds_request){0x710, 1, 0, 0, {0}, 0, {{{0}}}, 0}, &p) &&
          p.data_words == 12 && p.word_count == 14);
    /* a temporary count past 31 continues in DOUTU2 3:0 */
    CHECK(sgx535_pixel_pds_build(
              &(struct sgx535_pixel_pds_request){0x710, 40, 0, 0, {0}, 0, {{{0}}}, 0}, &p) &&
          p.words[1] == 8u << 27 && p.words[8] == 0x21u);
    /* an iteration's DOUTI word: the V0 and texture forms, and each field */
    {
        static const struct {
            struct sgx535_fs_iteration iteration;
            bool color;
            uint32_t word;
        } douti[] = {
            {{.source = SGX535_FS_FROM_TC, .components = 4}, false, 0x0dc0000fu},
            {{.source = SGX535_FS_FROM_TC, .components = 4}, true, 0x0dd0000fu},
            {{.source = SGX535_FS_FROM_TC + 9, .components = 1}, false, 0x0d00900fu},
            {{.source = SGX535_FS_FROM_TC + 3, .components = 4, .interp = SGX535_FS_FLAT},
             false,
             0x09c0300fu},
            {{.source = SGX535_FS_FROM_TC + 3, .components = 2, .interp = SGX535_FS_FLAT},
             true,
             0x0950300fu},
            {{.source = SGX535_FS_FROM_PACKED_V0, .components = 4}, false, 0x0dc0a00fu},
            {{.source = SGX535_FS_FROM_PACKED_V1, .components = 4}, false, 0x0dc0b00fu},
            {{.source = SGX535_FS_FROM_POSITION, .components = 4}, false, 0x0dc0d00fu},
            {{.source = SGX535_FS_FROM_ZABS, .components = 3}, false, 0x0d80e00fu},
            {{.source = SGX535_FS_FROM_TC, .texture = 1}, false, 0x0c00f100u},
            {{.source = SGX535_FS_FROM_TC + 9, .texture = 1, .sampler = 2}, true, 0x0c00f109u},
        };
        for (size_t c = 0; c < sizeof(douti) / sizeof(douti[0]); c++)
            CHECK(sgx535_pixel_pds_douti(&douti[c].iteration, douti[c].color) == douti[c].word);
    }
    /* twelve iterations fit */
    {
        struct sgx535_pixel_pds_request r = {.link = 0x710, .temps = 6, .per_instance = 1};
        struct output out[MAX_OUTPUTS];
        CHECK(sgx535_pixel_pds_build(&r, &p));
        CHECK(run(p.words, p.word_count, p.data_words, out) == 1);
        CHECK(out[0].dword[0] == 0x710u && out[0].dword[1] == 0x34000000u &&
              out[0].dword[2] == 0x20u);
        r.per_instance = 0;
        CHECK(sgx535_pixel_pds_build(&r, &p) && p.words[1] == 0x30000000u);
        r.per_instance = 2;
        CHECK(!sgx535_pixel_pds_build(&r, &p));
        r.per_instance = 1;
        r.phase2 = 4;
        CHECK(sgx535_pixel_pds_build(&r, &p) &&
              p.words[1] == (0x35000000u | ((0x710u >> 8) + 2u) << 1 | 1u));
    }
    {
        struct sgx535_pixel_pds_request r = {0x10, 2, 0,       SGX535_PIXEL_PDS_MAX_ITERATIONS,
                                             {0},  0, {{{0}}}, 0};
        struct output out[MAX_OUTPUTS];
        for (unsigned i = 0; i < SGX535_PIXEL_PDS_MAX_ITERATIONS; i++)
            r.iteration[i] = 0x0d00000fu | i << 12;
        CHECK(sgx535_pixel_pds_build(&r, &p));
        CHECK(run(p.words, p.word_count, p.data_words, out) == 13);
        for (unsigned i = 0; i < SGX535_PIXEL_PDS_MAX_ITERATIONS; i++)
            CHECK(
                out[i + 1u].kind == 2u &&
                out[i + 1u].dword[0] ==
                    (r.iteration[i] | (i == SGX535_PIXEL_PDS_MAX_ITERATIONS - 1u ? 1u << 25 : 0)));
    }
    /* the data store's 24 constant registers: the task, eleven texture reads (a DOUTI and a DOUTT
     * each) and one USE iteration are 24 outputs, the last one's data in DS0 and DS1 dwords 46
     * and 47; a twelfth texture read would be a 25th, whose data dwords 48 and 49 are the
     * data store's temporaries */
    {
        struct sgx535_pixel_pds_request r = {.link = 0x10,
                                             .temps = 2,
                                             .iteration_count = SGX535_PIXEL_PDS_MAX_ITERATIONS,
                                             .texture_mask = 0x7ffu};
        struct output out[MAX_OUTPUTS];
        unsigned k = 1;
        for (unsigned i = 0; i < SGX535_PIXEL_PDS_MAX_ITERATIONS; i++) {
            r.iteration[i] = i < 11u ? 0x0c00f100u | i : 0x0d00000fu | i << 12;
            r.texture[i].word[0] = 0x03fe0090u + i;
            r.texture[i].word[1] = 0x0c050005u + i;
            r.texture[i].word[2] = 0x60345000u + i;
        }
        CHECK(sgx535_pixel_pds_build(&r, &p));
        CHECK(p.data_words == 96 && p.word_count == 121 &&
              p.word_count <= SGX535_PIXEL_PDS_MAX_WORDS);
        CHECK(run(p.words, p.word_count, p.data_words, out) == 24);
        CHECK(out[0].kind == 5u);
        for (unsigned i = 0; i < SGX535_PIXEL_PDS_MAX_ITERATIONS; i++) {
            CHECK(out[k].kind == 2u);
            CHECK(out[k].dword[0] ==
                  (r.iteration[i] | (i == 11u ? 1u << 25 : 0) | (i == 10u ? 1u << 11 : 0)));
            k++;
            if (i < 11u) {
                CHECK(out[k].kind == 4u);
                for (unsigned d = 0; d < 3; d++)
                    CHECK(out[k].dword[d] == r.texture[i].word[d]);
                k++;
            }
        }
        CHECK(k == 24);
        r.texture_mask = 0xfffu;
        CHECK(!sgx535_pixel_pds_build(&r, &p));
    }
    /* the count the gates ahead of the builder use: the task, each iteration, each texture read */
    {
        const uint32_t max = SGX535_PIXEL_PDS_MAX_OUTPUTS;
        CHECK(sgx535_pixel_pds_outputs(0, 0) == 1u);
        /* iterations alone: 23 are 24 outputs, 24 are 25 */
        CHECK(sgx535_pixel_pds_outputs(23, 0) == max);
        CHECK(sgx535_pixel_pds_outputs(24, 0) == max + 1u);
        /* texture reads: the builder's largest request (11 reads and a plain iteration) is 24;
         * twelve reads in twelve iterations are 25 */
        CHECK(sgx535_pixel_pds_outputs(12, 0x7ffu) == max);
        CHECK(sgx535_pixel_pds_outputs(12, 0xffeu) == max);
        CHECK(sgx535_pixel_pds_outputs(12, 0xfffu) == max + 1u);
        CHECK(sgx535_pixel_pds_outputs(11, 0x7ffu) == max - 1u);
        CHECK(sgx535_pixel_pds_outputs(12, 0) == 13u);
        CHECK(sgx535_pixel_pds_outputs(6, 0x2au) == 10u);
        /* a mask bit past the iterations names no iteration: not counted, at any width */
        CHECK(sgx535_pixel_pds_outputs(0, 0xffffffffu) == 1u);
        CHECK(sgx535_pixel_pds_outputs(3, 0xfffffff9u) == 5u);
        CHECK(sgx535_pixel_pds_outputs(12, 0xfffff000u) == 13u);
        CHECK(sgx535_pixel_pds_outputs(31, 0xffffffffu) == 1u + 31u + 31u);
        CHECK(sgx535_pixel_pds_outputs(32, 0xffffffffu) == 1u + 32u + 32u);
        /* the builder takes exactly the requests the count admits: every iteration count and
         * texture mask it can be given */
        for (uint32_t n = 0; n <= SGX535_PIXEL_PDS_MAX_ITERATIONS; n++)
            for (uint32_t mask = 0; mask < 1u << n; mask++) {
                struct sgx535_pixel_pds_request r = {
                    .link = 0x10, .temps = 2, .iteration_count = n, .texture_mask = mask};
                for (uint32_t i = 0; i < n; i++)
                    r.iteration[i] = mask >> i & 1u ? 0x0c00f100u : 0x0d00000fu;
                CHECK(sgx535_pixel_pds_build(&r, &p) == (sgx535_pixel_pds_outputs(n, mask) <= max));
            }
    }
    /* a texture-only iteration (USEISSUE none) does not wait for the iterators */
    CHECK(
        sgx535_pixel_pds_build(
            &(struct sgx535_pixel_pds_request){0x310, 1, 0, 1, {0x0c00f900}, 0, {{{0}}}, 0}, &p) &&
        p.words[0] == 0x310u);
    CHECK(!sgx535_pixel_pds_build(
        &(struct sgx535_pixel_pds_request){0x710, 128, 0, 0, {0}, 0, {{{0}}}, 0}, &p));
    CHECK(!sgx535_pixel_pds_build(
        &(struct sgx535_pixel_pds_request){0x710, 1, 3, 0, {0}, 0, {{{0}}}, 0}, &p));
    CHECK(!sgx535_pixel_pds_build(
        &(struct sgx535_pixel_pds_request){0x7ff00, 1, 4, 0, {0}, 0, {{{0}}}, 0}, &p));
    CHECK(!sgx535_pixel_pds_build(
        &(struct sgx535_pixel_pds_request){
            0x710, 1, 0, SGX535_PIXEL_PDS_MAX_ITERATIONS + 1u, {0}, 0, {{{0}}}, 0},
        &p));
    CHECK(!sgx535_pixel_pds_build(NULL, &p));
    /* DMS info: EMGD's constant-colour draws (sa0-6, one temporary), the
     * window programs' (a colour, one and nine temporaries) */
    {
        uint32_t dms;
        CHECK(sgx535_pixel_pds_dms(0, 1, 7, &dms) && dms == 0x00078000u);
        CHECK(sgx535_pixel_pds_dms(4, 1, 0, &dms) && dms == (4u | 3u << 16 | 24u << 25));
        CHECK(sgx535_pixel_pds_dms(0, 9, 0, &dms) && dms == (4u | 3u << 16 | 24u << 25));
        CHECK(sgx535_pixel_pds_dms(4, 20, 0, &dms) && dms == (4u | 1u << 16 | 13u << 25));
        CHECK(!sgx535_pixel_pds_dms(4, 129, 0, &dms));
        /* EMGD's bound without SA: PDS task size 96 / rounded primary, clamped 1..32 */
        CHECK(sgx535_pixel_pds_dms(8, 1, 0, &dms) && dms == (8u | 3u << 16 | 12u << 25));
        CHECK(sgx535_pixel_pds_dms(16, 1, 0, &dms) && dms == (16u | 3u << 16 | 6u << 25));
        CHECK(sgx535_pixel_pds_dms(32, 1, 0, &dms) && dms == (32u | 2u << 16 | 3u << 25));
        CHECK(sgx535_pixel_pds_dms(64, 1, 0, &dms) && dms == (64u | 0u << 16 | 1u << 25));
        CHECK(sgx535_pixel_pds_dms(127, 96, 0, &dms) && dms == (127u | 0u << 16 | 1u << 25));
        CHECK(sgx535_pixel_pds_dms(32, 48, 0, &dms) && dms == (32u | 0u << 16 | 3u << 25));
        CHECK(sgx535_pixel_pds_dms(16, 48, 0, &dms) && dms == (16u | 0u << 16 | 5u << 25));
        /* 128 primary overflows PIXELSIZE (6:0), measured */
        CHECK(sgx535_pixel_pds_dms(127, 96, 0, &dms) && (dms & 0xffu) == 127u);
        CHECK(!sgx535_pixel_pds_dms(4, 97, 0, &dms)); /* 100 lost the GPU */
        CHECK(!sgx535_pixel_pds_dms(4, 97, 7, &dms));
        CHECK(!sgx535_pixel_pds_dms(128, 96, 0, &dms));
        CHECK(!sgx535_pixel_pds_dms(128, 1, 7, &dms));
    }
    printf("PASS: sgx535 pixel PDS (%lu checks, %zu EMGD programs)\n", checks,
           sizeof(cases) / sizeof(cases[0]));
    return 0;
}
