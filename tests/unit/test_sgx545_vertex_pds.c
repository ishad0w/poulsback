// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX545's vertex PDS and constants programs (src/compiler/sgx535_vertex_pds.c) against worked
 * examples. CPU only. */
#include "sgx535_vertex_pds.h"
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

static void descriptors(void)
{
    static const struct {
        uint32_t dwords, word, rest, offset;
    } cases[] = {{4, 0x3, 0, 0},          {16, 0xf, 0, 0},
                 {24, 0x02c0001b, 0, 0},  {64, 0x03c0003f, 0, 0},
                 {100, 0x02400099, 0, 0}, {128, 0x03c0007f, 0, 0},
                 {20, 0x02400019, 0, 0},  {200, 0x03c000bf, 0xc007, 768}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct sgx535_vertex_dma_plan plan;
        CHECK(sgx535_vertex_dma_build(SGX_USE_SGX545, cases[i].dwords, SGX535_VERTEX_DMA_DRAW,
                                      &plan) == SGX535_VERTEX_DMA_OK);
        CHECK(plan.transfers[0].descriptor_word == cases[i].word);
        CHECK(plan.transfers[1].descriptor_word == cases[i].rest);
        CHECK(plan.transfers[1].source_byte_offset == cases[i].offset);
        CHECK(plan.transfer_count == (cases[i].rest ? 2u : 1u));
    }
}
static void tasks(void)
{
    uint32_t task[3];
    /* the program at 0x8000 of the first vertex bank */
    sgx545_vertex_task(0x0001000a, 0, false, task);
    CHECK(task[0] == 0x0001000a && !task[1] && !task[2]);
    /* temporaries in fours */
    sgx545_vertex_task(0x0001000a, 9, true, task);
    CHECK(task[0] == 0x0301000a && task[1] == 2 && !task[2]);
}
static void vertex_programs(void)
{
    static const struct {
        struct sgx535_vertex_pds_layout in;
        uint32_t data_words, word_count, words[24];
    } cases[] = {
        /* three elements of one stride: position, two words, four bytes */
        {{3, {{0, 4, 40}, {4, 4, 40}, {8, 2, 40}}, {0x30a}},
         16,
         22,
         {0,          3,          40,         0,          0,          0x403,     0, 0,
          0,          0x801,      0,          0,          0x30a,      0,         0, 0,
          0x67800072, 0x2f032343, 0x2f072343, 0x2f0b2343, 0x030c03e5, 0xaf000000}},
        {{1, {{0, 4, 16}}, {0x0001000a}},
         8,
         12,
         {0, 3, 16, 0, 0x0001000a, 0, 0, 0, 0x67800072, 0x2f032343, 0x030403e5, 0xaf000000}},
        /* an element that does not move: no offset, and the task's third word comes first */
        {{1, {{0, 4, 0}}, {0x0001000a, 2}},
         8,
         11,
         {0, 3, 0, 0, 0x0001000a, 2, 0, 0, 0x07030223, 0x03040345, 0xaf000000}},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct sgx535_vertex_pds p;
        CHECK(sgx535_vertex_pds_build(SGX_USE_SGX545, &cases[i].in, &p) == SGX535_VERTEX_OK);
        CHECK(p.data_words == cases[i].data_words && p.word_count == cases[i].word_count);
        CHECK(!memcmp(p.words, cases[i].words, 4u * p.word_count));
        for (uint32_t e = 0; e < cases[i].in.element_count; e++)
            CHECK(p.source_word[e] == 4u * e);
    }
    /* the most a program can have fits */
    struct sgx535_vertex_pds_layout most = {.element_count = SGX535_VERTEX_PDS_ELEMENTS};
    struct sgx535_vertex_pds p;
    for (uint32_t e = 0; e < SGX535_VERTEX_PDS_ELEMENTS; e++)
        most.element[e] = (struct sgx535_vertex_pds_element){4u * e, 4, 16u * (e % 4u + 1u)};
    CHECK(sgx535_vertex_pds_build(SGX_USE_SGX545, &most, &p) == SGX535_VERTEX_OK);
    CHECK(p.data_words == 36 && p.word_count == 50 && p.words[2] == 16 && p.words[3] == 32 &&
          p.words[6] == 48 && p.words[7] == 64);
}
static void constants_programs(void)
{
    static const struct {
        uint32_t dwords, data_words, word_count, words[16];
    } cases[] = {
        {0, 4, 6, {0x00010000, 0, 0, 0, 0x07000345, 0xaf000000}},
        {16, 8, 11, {0, 0xf, 0, 0, 0x00010000, 0, 0, 0, 0x07030223, 0x07040345, 0xaf000000}},
        {127,
         12,
         16,
         {0, 0x03c0006f, 0, 0, 0, 0x700e, 0, 0, 0x00010000, 0, 0, 0, 0x07030223, 0x07070223,
          0x07080345, 0xaf000000}},
    };
    static const uint32_t task[3] = {0x00010000};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct sgx535_vertex_secondary p;
        CHECK(sgx535_vertex_secondary_build(SGX_USE_SGX545, cases[i].dwords, task, &p) ==
              SGX535_VERTEX_OK);
        CHECK(p.data_words == cases[i].data_words && p.word_count == cases[i].word_count);
        CHECK(!memcmp(p.words, cases[i].words, 4u * p.word_count));
        for (uint32_t t = 0; t < p.transfer_count; t++)
            CHECK(p.source_word[t] == 4u * t);
    }
}
int main(void)
{
    descriptors();
    tasks();
    vertex_programs();
    constants_programs();
    printf("PASS %lu checks\n", checks);
    return 0;
}
