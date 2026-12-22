// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_pixel_event_reference.h"
#include "sgx535_background_object.h"
#include "sgx535_task_packet_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "line %d: %s\n", __LINE__, #x);                                        \
            abort();                                                                               \
        }                                                                                          \
    } while (0)
static void put(uint8_t *p, uint32_t x)
{
    p[0] = (uint8_t)x;
    p[1] = (uint8_t)(x >> 8);
    p[2] = (uint8_t)(x >> 16);
    p[3] = (uint8_t)(x >> 24);
}
static uint32_t get(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static const struct sgx535_task_packet_section sections[16] = {
    {1, 0, 160, 3, 0, 16},     {2, 160, 24, 3, 160, 2},   {3, 192, 16, 1, 0, 32},
    {4, 208, 8, 2, 0, 32},     {5, 224, 48, 1, 32, 32},   {6, 272, 32, 2, 32, 32},
    {7, 304, 64, 0, 0, 32},    {8, 368, 56, 0, 64, 32},   {14, 432, 4, 0, 128, 32},
    {9, 448, 124, 0, 160, 32}, {15, 576, 60, 0, 288, 32}, {10, 640, 148, 0, 352, 32},
    {11, 800, 92, 0, 512, 16}, {16, 896, 8, 0, 608, 16},  {12, 912, 16, 0, 624, 16},
    {13, 928, 68, 0, 672, 16}};
/* Literal producer relocation rows; none is obtained from the builder. */
#define A(s, o, r, t, n, a, m, x, y) {1, s, o, r, t, n, a, m, x, y}
#define U(s, o, r, t, n)                                                                           \
    {2, s, o, r, t, n, 16, 15, 0, 0}, {3, s, o, r, t, n, 16, 240, 15, 4},                          \
        {3, s, o, r, t, n, 16, 0x7ff00, 4, 8}
static const struct sgx535_task_packet_reloc relocs[36] = {
    A(6, 0, 3, 0, 160, 16, 0xffffffffu, 0, 0),
    U(6, 16, 1, 0, 16),
    U(7, 0, 2, 0, 8),
    A(9, 0, 0, 560, 44, 16, 0xffffffffu, 0, 0),
    U(9, 8, 1, 32, 16),
    A(9, 64, 0, 512, 40, 16, 0xffffffffu, 0, 0),
    U(9, 72, 1, 48, 16),
    A(10, 0, 0, 608, 8, 16, 0xffffffffu, 0, 0),
    U(10, 8, 1, 64, 16),
    A(12, 8, 0, 128, 4, 32, 0xffffff, 4, 0),
    A(12, 16, 0, 64, 56, 32, 0xffffff, 4, 0),
    A(11, 8, 0, 624, 16, 16, 0xffffffffu, 0, 0),
    U(11, 0, 2, 32, 8),
    U(11, 16, 2, 48, 16),
    A(14, 4, 5, 0, 2048, 4, 0xfffffffcu, 2, 2),
    A(15, 0, 0, 160, 60, 32, 0xfffffff, 4, 0),
    A(15, 12, 3, 160, 12, 2, 0xffffffffu, 0, 0),
    A(15, 20, 0, 0, 64, 32, 0xfffffff, 4, 0),
    A(15, 28, 0, 224, 60, 32, 0xfffffff, 4, 0),
    A(15, 40, 3, 172, 12, 2, 0xffffffffu, 0, 0),
    A(15, 48, 0, 0, 64, 32, 0xfffffff, 4, 0),
    A(15, 56, 0, 288, 60, 32, 0xfffffff, 4, 0)};
#undef A
#undef U
static struct sgx535_task_pair_request request(void)
{
    struct sgx535_task_pair_request r = {.version = 8,
                                         .profile = 7,
                                         .core_id = 0x01130000,
                                         .revision = 0x00010201,
                                         .packed_argb = 0xff37a9d5};
    return r;
}
static void words(uint8_t *bytes, unsigned section, const uint32_t *w, size_t n)
{
    CHECK(n * 4 == sections[section].byte_count);
    for (size_t i = 0; i < n; i++)
        put(bytes + sections[section].byte_offset + i * 4, w[i]);
}
static void literal(uint8_t bytes[2048], uint32_t color)
{
    /* Six zero ordinary records (the mesh places its own), then the mask quad. */
    static const uint32_t v[40] = {[24] = 0,   0,          0x3f800000, 0x3f800000,
                                   0x41800000, 0,          0x3f800000, 0x3f800000,
                                   0,          0x41800000, 0x3f800000, 0x3f800000,
                                   0x41800000, 0x41800000, 0x3f800000, 0x3f800000};
    static const uint32_t index[6] = {0x00070006, 0x00090008, 0x00070008,
                                      0x00010000, 0x00030002, 0x00050004};
    static const uint32_t vu[4] = {0xa0000000, 0x28a13001, 0xa0200000, 0xfb275000};
    uint32_t fs[2] = {color & 0x1fffff,
                      0xfca40001u | ((color >> 21) & 31u) << 4 | ((color >> 26) & 63u) << 12};
    static const uint32_t su[12] = {0xa0000000, 0x28a1a001, 0xa0200580, 0xfb274000,
                                    0xa0000000, 0x28a19001, 0xa0200500, 0xfb274000,
                                    0xa0000000, 0x28a11001, 0xa0200100, 0xfb274000};
    uint32_t vp[16] = {0,  0x80600003, 0, 0, 0x00200000, 0,          0,          0,
                       16, 0,          0, 0, 0x67800070, 0x2f030343, 0x030803e5, 0xaf000000};
    uint32_t fp[14] = {0, 0, 0, 0, 0, 0, 0, 0, 0x20, 0, 0, 0, 0x07000345, 0xaf000000};
    const uint32_t secondary[1] = {0xaf000000};
    uint32_t sp[31] = {
        0, 0x8140000a, 0x00200000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x07030223, 0x07042345, 0xaf000000, 0,
        0, 0x81200009, 0x00200000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x07030223, 0x07042345, 0xaf000000};
    uint32_t tp[15] = {0, 0x80200001, 0x00200000, 0, 0,          0,          0,         0,
                       0, 0,          0,          0, 0x07030223, 0x07042345, 0xaf000000};
    uint32_t mte[23] = {
        0x54c1,     0x01d00000, 0, 0x30000, 0xc000000, 0, 0, 0x04001000, 0x10000, 0, 0, 0, 0x54c5,
        0x07f00100, 0x02000000, 0, 0,       0,         0, 0, 0x04001000, 0x10000, 0};
    const uint32_t term[2] = {0x2000, 0x10001};
    uint32_t pbe[4] = {0xf8000, 0, 0, 0xf00f};
    uint32_t ta[17] = {0x40000000, 0x0c02a203, 0x81400006, 0,          0,         0,
                       0x02000103, 0x40000000, 0x0c02a203, 0x81400006, 0,         0,
                       0,          0x02000103, 0x60000000, 0x0c02a201, 0xc0000000};
    memset(bytes, 0, 2048);
    words(bytes, 0, v, 40);
    words(bytes, 1, index, 6);
    words(bytes, 2, vu, 4);
    words(bytes, 3, fs, 2);
    words(bytes, 4, su, 12);
    words(bytes, 6, vp, 16);
    words(bytes, 7, fp, 14);
    words(bytes, 8, secondary, 1);
    words(bytes, 9, sp, 31);
    words(bytes, 10, tp, 15);
    words(bytes, 12, mte, 23);
    words(bytes, 13, term, 2);
    words(bytes, 14, pbe, 4);
    words(bytes, 15, ta, 17);
}
static int pair_mask_packet_equal(const uint8_t *actual, const uint8_t *expected)
{
    return sgx535_pixel_event_reference_packet(actual, expected, 2048, sections[11].byte_offset,
                                               sections[5].byte_offset, 1, 0, 0, 0x00200000u);
}

int main(void)
{
    struct sgx535_task_pair_request r = request(), bad;
    struct sgx535_task_packet *p = calloc(1, sizeof(*p)), *scratch = calloc(1, sizeof(*p)),
                              *tamper = calloc(1, sizeof(*p));
    struct sgx535_task_packet_word_workspace *words = calloc(1, sizeof(*words));
    uint8_t expected[2048];
    static const uint32_t colors[4] = {0xff37a9d5, 0x10234567, 0, 0xffffffff};
    CHECK(p && scratch && tamper && words);
    for (unsigned c = 0; c < 4; c++) {
        r = request();
        r.packed_argb = colors[c];
        CHECK(sgx535_task_pair_mask_set_packet_build_words(&r, p, scratch, words) ==
              SGX535_TASK_OK);
        CHECK(p->profile == 7 && p->version == 8 && p->section_count == 16 &&
              p->relocation_count == 36 && p->byte_count == 996);
        CHECK(!memcmp(p->sections, sections, sizeof(sections)) &&
              !memcmp(p->relocations, relocs, sizeof(relocs)));
        literal(expected, r.packed_argb);
        CHECK(pair_mask_packet_equal(p->bytes, expected));
        CHECK(sgx535_task_pair_mask_set_packet_build_words(&r, tamper, scratch, words) ==
                  SGX535_TASK_OK &&
              !memcmp(p, tamper, sizeof(*p)));
        unsigned population = 0;
        for (unsigned i = 0; i < 16; i++) {
            population += p->sections[i].byte_count;
            CHECK(p->sections[i].resource_byte_offset + p->sections[i].byte_count <= 4096);
            for (unsigned j = 0; j < i; j++)
                if (p->sections[i].role == p->sections[j].role)
                    CHECK(p->sections[i].resource_byte_offset >=
                              p->sections[j].resource_byte_offset + p->sections[j].byte_count ||
                          p->sections[j].resource_byte_offset >=
                              p->sections[i].resource_byte_offset + p->sections[i].byte_count);
        }
        CHECK(population == 928);
    }
    r = request();
    CHECK(sgx535_task_pair_mask_set_packet_build_words(&r, p, scratch, words) == SGX535_TASK_OK);
    for (unsigned mode = 0; mode < 5; mode++) {
        bad = r;
        if (mode == 0)
            bad.profile = 6;
        if (mode == 1)
            bad.version = 3;
        if (mode == 2)
            bad.core_id++;
        if (mode == 3)
            bad.revision++;
        if (mode == 4)
            bad.reserved[1] = 1;
        *tamper = *p;
        CHECK(sgx535_task_pair_mask_set_packet_build_words(&bad, tamper, scratch, words) < 0 &&
              !memcmp(tamper, p, sizeof(*p)));
    }
    CHECK(sgx535_task_pair_mask_set_packet_build_words(&r, p, p, words) == SGX535_TASK_INVALID);
    CHECK(sgx535_task_pair_mask_set_packet_build_words(&r, (struct sgx535_task_packet *)&r, scratch,
                                                       words) == SGX535_TASK_INVALID);
    /* The mask-set entry refuses the plain pair profile. */
    bad = r;
    bad.profile = 5;
    CHECK(sgx535_task_pair_mask_set_packet_build_words(&bad, tamper, scratch, words) ==
          SGX535_TASK_UNSUPPORTED);
    CHECK(get(p->bytes + 800) == 0x54c1 && get(p->bytes + 848) == 0x54c5);
    printf("mask-set packet: %u checks; source/CPU only, all physical contracts retained\n",
           checks);
    free(words);
    free(tamper);
    free(scratch);
    free(p);
    return 0;
}
