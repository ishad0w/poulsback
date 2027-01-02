// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX545's iterate words, pixel PDS programs and pixel state (src/raster/sgx545/sgx545_pixel_pds.c)
 * against worked examples, and the refusals. CPU only. */
#include "sgx_fs.h"
#include "sgx545_pixel_pds.h"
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

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define LAST 0x20000000u
#define LINK 0x12340u

static void iterate_words(void)
{
    static const struct {
        struct sgx535_fs_iteration iteration;
        uint32_t word;
    } cases[] = {
        {{.source = SGX535_FS_FROM_TC, .components = 2}, 0x27400800u},
        {{.source = SGX535_FS_FROM_TC, .components = 3}, 0x27800800u},
        {{.source = SGX535_FS_FROM_TC, .components = 4}, 0x27c00800u},
        {{.source = SGX535_FS_FROM_TC, .components = 4, .interp = SGX535_FS_FLAT}, 0x25c00800u},
        {{.source = SGX535_FS_FROM_TC + 9, .components = 1}, 0x27005000u},
        {{.source = SGX535_FS_FROM_PACKED_V0, .components = 4}, 0x27c10000u},
        {{.source = SGX535_FS_FROM_PACKED_V1, .components = 4}, 0x27c10800u},
        {{.source = SGX535_FS_FROM_POSITION, .components = 4}, 0x27c00000u},
        {{.source = SGX535_FS_FROM_ZABS, .components = 3}, 0x27811000u},
        /* a texture read: the program takes nothing, and the other list's end is not set here */
        {{.source = SGX535_FS_FROM_TC, .texture = 1}, 0x06012201u},
        {{.source = SGX535_FS_FROM_TC + 3, .texture = 1, .sampler = 2}, 0x06012204u},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const uint32_t mark = cases[i].iteration.texture ? 0u : LAST;
        CHECK((sgx545_pixel_pds_iterate(&cases[i].iteration, false) | mark) ==
              (cases[i].word | mark));
        CHECK(sgx545_pixel_pds_iterate(&cases[i].iteration, true) ==
              sgx545_pixel_pds_iterate(&cases[i].iteration, false));
    }
}
static void program(uint32_t temps, uint32_t per_instance, uint32_t iterations,
                    const uint32_t *words, uint32_t data_words, uint32_t word_count)
{
    struct sgx535_pixel_pds_request r = {.link = LINK,
                                         .temps = temps,
                                         .phase2 = 2,
                                         .iteration_count = iterations,
                                         .per_instance = per_instance};
    struct sgx535_pixel_pds p;
    for (uint32_t i = 0; i < iterations; i++)
        r.iteration[i] = 0x07000000u | (i + 1u) << 11;
    CHECK(sgx545_pixel_pds_build(&r, &p));
    CHECK(p.data_words == data_words && p.word_count == word_count);
    CHECK(!memcmp(p.words, words, word_count * 4u));
}
static void programs(void)
{
    program(0, 0, 0, (const uint32_t[]){LINK, 4, 0, 0, 0x07000365, 0xaf000000}, 4, 6);
    program(5, 1, 1,
            (const uint32_t[]){LINK | 0x02000000, 0x01000006, 0, 0x27000800, 0, 0, 0, 0, 0x07000365,
                               0x070418a2, 0xaf000000},
            8, 11);
    program(4, 0, 2,
            (const uint32_t[]){LINK | 0x01000000, 0x01000004, 0, 0x07000800, 0, 0x27001000, 0, 0,
                               0x07000365, 0x070418a2, 0x07042de2, 0xaf000000},
            8, 12);
    program(96, 0, 4,
            (const uint32_t[]){LINK | 0x18000000, 0x01000004, 0, 0x07000800, 0, 0x07001000, 0,
                               0x07001800, 0, 0x27002000, 0, 0, 0x07000365, 0x070418a2, 0x07042de2,
                               0x070838a2, 0x07084de2, 0xaf000000},
            12, 18);
    /* the most, inside the 48 constants of each bank */
    struct sgx535_pixel_pds_request r = {.iteration_count = SGX535_PIXEL_PDS_MAX_ITERATIONS};
    struct sgx535_pixel_pds p;
    CHECK(sgx545_pixel_pds_build(&r, &p) && p.data_words == 28 && p.word_count == 42);
    r.iteration_count++;
    CHECK(!sgx545_pixel_pds_build(&r, &p));
    r.iteration_count = 1, r.texture_mask = 2;
    CHECK(!sgx545_pixel_pds_build(&r, &p));
    r.texture_mask = 0, r.temps = 97;
    CHECK(!sgx545_pixel_pds_build(&r, &p));
    r.temps = 0, r.per_instance = 2;
    CHECK(!sgx545_pixel_pds_build(&r, &p));
    CHECK(!sgx545_pixel_pds_build(NULL, &p) && !sgx545_pixel_pds_build(&r, NULL));
}
/* Reads that come before the program: the four words of each begin at an even dword behind its
 * coordinates, with the number of attributes that it fills. */
static void reads(void)
{
    enum { TEXTURE = 0x06012201, VALUE = 0x07401000, WORD = 0x00000803, ONE = 0x00800000 };
    struct sgx535_pixel_pds_request r = {.link = LINK,
                                         .iteration_count = 1,
                                         .iteration = {TEXTURE},
                                         .texture_mask = 1,
                                         .texture = {{{1, 2, 3, WORD}}, {{4, 5, 6, WORD}}}};
    struct sgx535_pixel_pds p;
    static const uint32_t alone[] = {
        LINK,       0x02000004, 0, TEXTURE | 0x40000000, 0,          0,          1,         2, 3,
        WORD | ONE, 0,          0, 0x07000365,           0x070418a2, 0x07083624, 0xaf000000};
    CHECK(sgx545_pixel_pds_build(&r, &p) && p.data_words == 12 && p.word_count == COUNT(alone) &&
          !memcmp(p.words, alone, sizeof(alone)));
    /* two reads around a value: the marks are the last of each list's */
    r.iteration_count = 3, r.iteration[1] = VALUE, r.iteration[2] = TEXTURE + 1u;
    r.texture_mask = 5, r.texture[2] = r.texture[1];
    static const uint32_t mixed[] = {
        LINK,       0x03000004, 0,          TEXTURE,      0,          0,          1,
        2,          3,          WORD | ONE, VALUE | LAST, 0,          0x46012202, 0,
        4,          5,          6,          WORD | ONE,   0,          0,          0x07000365,
        0x070418a2, 0x07083624, 0x070c5622, 0x070c6362,   0x07107624, 0xaf000000};
    CHECK(sgx545_pixel_pds_build(&r, &p) && p.data_words == 20 && p.word_count == COUNT(mixed));
    CHECK(!memcmp(p.words, mixed, sizeof(mixed)));
    /* the most, inside the 48 constants of each bank */
    r.iteration_count = SGX535_PIXEL_PDS_MAX_ITERATIONS, r.texture_mask = 0x7ff;
    CHECK(sgx545_pixel_pds_build(&r, &p) && p.data_words <= 96 &&
          p.word_count == p.data_words + 25u);
    r.texture_mask = 0xfff;
    CHECK(!sgx545_pixel_pds_build(&r, &p));
}
/* The place in a point: the second word of its iteration alone, wherever it stands. */
static void point_places(void)
{
    struct sgx535_pixel_pds_request r = {.link = LINK,
                                         .iteration_count = 1,
                                         .iteration = {0x07400800u | SGX545_PIXEL_PDS_POINT_PLACE}};
    struct sgx535_pixel_pds p;
    static const uint32_t alone[] = {LINK, 0x01000004, 0,          0x27400800, 0x10,      0,
                                     0,    0,          0x07000365, 0x070418a2, 0xaf000000};
    CHECK(sgx545_pixel_pds_build(&r, &p) && p.data_words == 8 && p.word_count == COUNT(alone));
    CHECK(!memcmp(p.words, alone, sizeof(alone)));
    r.iteration_count = 2, r.iteration[1] = r.iteration[0], r.iteration[0] = 0x07c01000;
    CHECK(sgx545_pixel_pds_build(&r, &p) && p.words[3] == 0x07c01000 && !p.words[4] &&
          p.words[5] == 0x27400800 && p.words[6] == 0x10);
    r.texture_mask = 1;
    CHECK(sgx545_pixel_pds_build(&r, &p));
    r.texture_mask = 2;
    CHECK(!sgx545_pixel_pds_build(&r, &p));
}
/* What a pixel program takes against what the vertex has. */
static void inputs(void)
{
    enum {
        COLOUR = 0x27c10000,
        FLAT_COLOUR = 0x25c10000,
        SECOND = 0x27c10800,
        FLAT_SECOND = 0x25c10800,
        POSITION = 0x27c00000
    };
    enum { DEPTH = 0x27811000, ONE = 0x27400800, TWO = 0x27c01000, FLAT_ONE = 0x25400800 };
    enum { SAMPLE_ONE = 0x06012201, SAMPLE_TWO = 0x06012202, TEN = 0x27005000 };
    static const struct {
        uint32_t iteration, selection, sizes, control;
        bool fits;
    } cases[] = {
        /* a position alone has itself and its depth */
        {POSITION, 0x43000, 0, 0x220, true},
        {DEPTH, 0x43000, 0, 0x220, true},
        {ONE, 0x43000, 0, 0x220, false},
        {SAMPLE_ONE, 0x43000, 0, 0x220, false},
        {COLOUR, 0x43000, 0, 0x220, false},
        /* two components of the first set, then a second set of four */
        {ONE, 0x63000, 2, 0x620, true},
        {ONE, 0x53000, 1, 0x620, false},
        {TWO, 0x63000, 2, 0x620, false},
        {TWO, 0xa3000, 2 | 5 << 3, 0x1620, true},
        {TWO, 0x93000, 2 | 3 << 3, 0x1620, false},
        {SAMPLE_ONE, 0x63000, 2, 0x620, true},
        {SAMPLE_ONE, 0x53000, 1, 0x620, false},
        {SAMPLE_TWO, 0x63000, 2, 0x620, false},
        {TEN, 0xd3000, 1u << 27, 0x10000220, true},
        /* a colour is the first of the sizes, no coordinate */
        {COLOUR, 0x83800, 5, 0x620, true},
        {SECOND, 0x83800, 5, 0x620, false},
        {ONE, 0x83800, 5, 0x620, false},
        {ONE, 0xa3800, 5 | 2 << 3, 0x1620, true},
        {TEN, 0xa3800, 5 | 2 << 3, 0x1620, false},
        /* flat on both sides or on none */
        {FLAT_COLOUR, 0x83800, 5, 0x3a0, true},
        {FLAT_COLOUR, 0x83800, 5, 0x620, false},
        {COLOUR, 0x83800, 5, 0x3a0, false},
        /* no coordinate is flat, whatever the control word says */
        {FLAT_ONE, 0x63000, 2, 0x620, false},
        /* a second colour has the second of the sizes, the sets follow */
        {FLAT_COLOUR, 0xe3c00, 0xad, 0x43a0, true},
        {FLAT_SECOND, 0xe3c00, 0xad, 0x43a0, true},
        {ONE, 0xe3c00, 0xad, 0x43a0, true},
        {TWO, 0xe3c00, 0xad, 0x43a0, false},
        {SECOND, 0xe3c00, 0xad, 0x43a0, false},
        {SECOND, 0xe3c00, 0xad, 0x5620, true},
        {FLAT_SECOND, 0xe3c00, 0xad, 0x5620, false},
        {FLAT_SECOND, 0x83800, 5, 0x3a0, false},
        {FLAT_ONE, 0x63000, 2, 0x3a0, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const uint32_t two[2] = {POSITION, cases[i].iteration};
        for (uint32_t count = 1; count < 3; count++)
            CHECK(sgx545_pixel_pds_inputs(two + 2 - count, count, cases[i].selection,
                                          cases[i].sizes, cases[i].control) == cases[i].fits);
    }
    CHECK(sgx545_pixel_pds_inputs(NULL, 0, 0x43000, 0, 0x220));
}
static void states(void)
{
    static const uint32_t secondary[5] = {0, 4, 8, 64, 128};
    static const struct {
        uint32_t primary, word[5]; /* 0: refused */
    } rows[] = {
        {1, {0x18030001, 0x16070001, 0x160b0001, 0x16430001, 0x14830001}},
        {4, {0x18030001, 0x16070001, 0x160b0001, 0x16430001, 0x14830001}},
        {5, {0x0c030002, 0x0a070002, 0x0a0b0002, 0x0a430002, 0x0a830002}},
        {8, {0x0c030002, 0x0a070002, 0x0a0b0002, 0x0a430002, 0x0a830002}},
        {12, {0x08030003, 0x06070003, 0x060b0003, 0x06430003, 0x06830003}},
        {16, {0x06030004, 0x04070004, 0x040b0004, 0x04430004, 0x04830004}},
        {24, {0x04030006, 0x02070006, 0x020b0006, 0x02430006, 0x02820006}},
        {32, {0x02020008, 0x02060008, 0x020a0008, 0x02420008, 0x02810008}},
        {64, {0x02000010, 0x02040010, 0x02080010, 0x02400010, 0x02800010}},
        {80, {0x02000014, 0x02040014, 0x02080014, 0x02400014, 0x02800014}},
        {81, {0x02000015, 0x02040015, 0x02080015, 0x02400015, 0}},
        {96, {0x02000018, 0x02040018, 0x02080018, 0x02400018, 0}},
        {97, {0}},
        {127, {0}},
        {128, {0}},
    };
    uint32_t word;
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
        for (unsigned k = 0; k < 5; k++) {
            const bool fits = sgx545_pixel_pds_state(rows[i].primary, 0, secondary[k], &word);
            CHECK(fits == (rows[i].word[k] != 0) && (!fits || word == rows[i].word[k]));
        }
    /* 65 constants need a part more than 64 */
    CHECK(sgx545_pixel_pds_state(4, 0, 65, &word) && word == 0x14470001u);
    CHECK(!sgx545_pixel_pds_state(96, 0, 65, &word));
    CHECK(sgx545_pixel_pds_state(0, 0, 0, &word) && word == 0x00030000u);
    /* temporaries: 384 for the instances of a task, in steps of 16, and eight blocks each */
    CHECK(sgx545_pixel_pds_state(4, 16, 0, &word) && word == 0x18030001u);
    CHECK(sgx545_pixel_pds_state(4, 25, 0, &word) && word == 0x18020001u);
    CHECK(sgx545_pixel_pds_state(0, 40, 0, &word) && word == 0x20010000u);
    CHECK(sgx545_pixel_pds_state(0, 96, 0, &word) && word == 0x10000000u);
    CHECK(!sgx545_pixel_pds_state(4, 97, 0, &word) && !sgx545_pixel_pds_state(4, 0, 129, &word) &&
          !sgx545_pixel_pds_state(4, 0, 0, NULL));
}
/* Only a colour counts, not a coordinate. */
static void flat_colour(void)
{
    static const uint32_t iteration[] = {0x05401000, 0x07c10000, 0x05c10000};
    CHECK(!sgx545_pixel_pds_flat(iteration, 0) && !sgx545_pixel_pds_flat(iteration, 2));
    CHECK(sgx545_pixel_pds_flat(iteration, 3));
    CHECK(sgx545_pixel_pds_flat((const uint32_t[]){0x05c10800}, 1));
    /* the depth is behind the colours */
    CHECK(!sgx545_pixel_pds_flat((const uint32_t[]){0x05c11000}, 1));
}
int main(void)
{
    iterate_words();
    programs();
    reads();
    point_places();
    inputs();
    flat_colour();
    states();
    printf("PASS %lu checks\n", checks);
    return 0;
}
