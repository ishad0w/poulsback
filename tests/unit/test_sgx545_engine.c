// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX545's register programs (src/raster/sgx545/sgx545_engine.c): the words of three picture sizes and
 * both macrotile counts, worked out by hand, the order of every write and wait, the storage of any
 * two sizes in one layout, and that no register of the SGX535 alone is written. */
#include "sgx545_engine.h"

#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "sgx545 engine check %u line %d: %s\n", checks, __LINE__, #x);         \
        }                                                                                          \
    } while (0)
#define BASE 0x4c000000u

enum {
    W = SGX535_ENGINE121_WRITE,
    SET = SGX535_ENGINE121_WAIT_SET,
    CLR = SGX535_ENGINE121_WAIT_CLEAR
};

/* COUNT actions as wanted, and none past them. */
static void same(const struct sgx535_engine121_action *got, size_t n,
                 const struct sgx535_engine121_action *want, size_t count)
{
    size_t i;

    CHECK(n == count);
    for (i = 0; i < count && i < n; i++)
        if (memcmp(&got[i], &want[i], sizeof(*got))) {
            fprintf(stderr, "action %zu: %u 0x%03x 0x%08x 0x%08x\n", i, got[i].kind, got[i].offset,
                    got[i].value, got[i].mask);
            CHECK(!"the action");
        }
    CHECK(got[count].kind == 0xa5a5a5a5u);
}

static const struct {
    uint32_t width, height;
    uint32_t columns, rows, last_tile, macrotile, last_pixel, tails;
    uint32_t state, arrays[2], bytes; /* in the storage, laid out for this size */
} sizes[] = {
    {1, 1, 0x01004004, 0x01004004, 0, 0x10, 0, 0x100, 0x1000, {0x4000, 0x4300}, 0x4600},
    {256,
     256,
     0x01004004,
     0x02008008,
     0xf007,
     0x20,
     0x00ff00ff,
     0x400,
     0x1000,
     {0x4000, 0x4600},
     0x4c00},
    {640,
     448,
     0x0300c00c,
     0x04010010,
     0x1b013,
     0xc0,
     0x01bf027f,
     0x1000,
     0x1000,
     {0x4000, 0x6400},
     0x8800},
    /* from 640 x 480 pixels on, however they are spread: four macrotiles on an axis */
    {1024,
     600,
     0x82010018,
     0x03018024,
     0x2501f,
     0x60,
     0x025703ff,
     0x4000,
     0x4000,
     {0x7000, 0xb800},
     0x10000},
    {2048,
     2048,
     0x84020030,
     0x08040060,
     0x7f03f,
     0x200,
     0x07ff07ff,
     0x10000,
     0x10000,
     {0x13000, 0x2b000},
     0x43000},
};

static void test_scenes(void)
{
    struct sgx535_engine121_scene s, kept;
    size_t i;

    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        CHECK(!sgx545_engine_scene_build(sizes[i].width, sizes[i].height, &s));
        CHECK(sgx535_engine121_scene_bytes(&s, 2) == sizes[i].bytes);
        CHECK(s.allocation_bytes == sizes[i].arrays[1] && !s.clear_page_count);
    }
    CHECK(!sgx545_engine_scene_build(640, 479, &s) && !(s.words[2] >> 31));
    CHECK(!sgx545_engine_scene_build(640, 480, &s) && s.words[2] >> 31 && !(s.words[3] >> 31));
    kept = s;
    CHECK(sgx545_engine_scene_build(0, 1, &s) == SGX535_ENGINE121_INVALID &&
          sgx545_engine_scene_build(1, 0, &s) == SGX535_ENGINE121_INVALID &&
          sgx545_engine_scene_build(1, 1, NULL) == SGX535_ENGINE121_INVALID &&
          sgx545_engine_scene_build(2049, 1, &s) == SGX535_ENGINE121_UNSUPPORTED &&
          sgx545_engine_scene_build(1, 2049, &s) == SGX535_ENGINE121_UNSUPPORTED);
    CHECK(!memcmp(&s, &kept, sizeof(s)));
}

static void test_ta(void)
{
    struct sgx535_engine121_action a[SGX545_ENGINE_TA_ACTIONS + 1];
    size_t i, n;
    uint32_t array;

    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        for (array = 0; array < 2; array++) {
            const struct sgx535_engine121_scene_binding binding = {
                .storage = 1,
                .gpu_va_bytes = BASE,
                .allocation_bytes = sizes[i].bytes,
                .width = sizes[i].width,
                .height = sizes[i].height,
                .region_array = array,
            };
            const uint32_t state = BASE + sizes[i].state;
            const struct sgx535_engine121_action want[] = {
                {W, 0x208, sizes[i].columns, 0},
                {W, 0x20c, sizes[i].rows, 0},
                {W, 0x210, sizes[i].last_tile, 0},
                {W, 0x214, sizes[i].macrotile, 0},
                {W, 0x248, sizes[i].last_pixel, 0},
                {W, 0x2a8, sizes[i].tails, 0},
                {W, 0x21c, BASE + sizes[i].arrays[array], 0},
                {W, 0x220, BASE, 0},
                {W, 0xc90, 0x30000000, 0},
                {W, 0x804, 0x1000ffff, 0},
                {SET, 0x12c, 0x04000000, 0x04000000},
                {W, 0x134, 0x04000000, 0},
                {CLR, 0x12c, 0, 0x04000000},
                {W, 0xad0, 1, 0},
                {W, 0xae0, 1, 0},
                {SET, 0x138, 0x27, 0x27},
                {W, 0x140, 0x27, 0},
                {CLR, 0x138, 0, 0x27},
                {W, 0x62c, state, 0},
                {W, 0x634, state + 0x1000, 0},
                {W, 0x694, 2, 0},
                {W, 0x698, 2, 0},
                {SET, 0x12c, 0x240, 0x240},
                {W, 0x134, 0x240, 0},
                {CLR, 0x12c, 0, 0x240},
                {W, 0x234, state + 0x2000, 0},
                {W, 0x24c, 9, 0},
                {SET, 0x12c, 0x100000, 0x100000},
                {W, 0x134, 0x100000, 0},
                {CLR, 0x12c, 0, 0x100000},
                {SET, 0x118, 0x1000, 0x1000},
                {W, 0x114, 0x1000, 0},
                {CLR, 0x118, 0, 0x1000},
                {W, 0x274, 0, 0},
                {W, 0x200, 1, 0},
            };

            memset(a, 0xa5, sizeof(a));
            CHECK(!sgx545_engine_ta_build(&binding, a, SGX545_ENGINE_TA_ACTIONS, &n));
            same(a, n, want, sizeof(want) / sizeof(want[0]));
        }
}

/* Two jobs of one storage, of any sizes: neither the TA's places nor the region arrays of one lie
 * where the other's do, but for the tail pointers, which each TA starts anew. */
static void test_layout(void)
{
    static const uint32_t edge[] = {1, 32, 33, 479, 480, 640, 1280, 2047, 2048};
    const size_t count = sizeof(edge) / sizeof(edge[0]);
    struct sgx535_engine121_scene_binding binding = {
        .storage = 1,
        .gpu_va_bytes = BASE,
        .allocation_bytes = 0x43000,
        .layout_width = 2048,
        .layout_height = 2048,
    };
    struct sgx535_engine121_action a[SGX545_ENGINE_TA_ACTIONS + 1];
    struct sgx535_engine121_raster r = {.regions = 7, .next_regions = 7};
    struct sgx535_engine121_scene s;
    size_t i, n = 99;

    for (i = 0; i < count * count; i++) {
        binding.width = edge[i / count];
        binding.height = edge[i % count];
        binding.region_array = i & 1;
        CHECK(!sgx545_engine_scene_build(binding.width, binding.height, &s));
        CHECK(s.words[8] <= 0x10000 && s.words[9] - s.words[7] <= 0x18000);
        CHECK(!sgx545_engine_ta_build(&binding, a, SGX545_ENGINE_TA_ACTIONS, &n) &&
              a[18].value == BASE + 0x10000 && a[25].value == BASE + 0x12000);
        CHECK(!sgx535_engine121_regions(sgx545_engine_scene_build, &binding, &r) &&
              a[6].value == r.regions && r.regions == BASE + (i & 1 ? 0x2b000 : 0x13000) &&
              r.next_regions == BASE + (i & 1 ? 0x13000 : 0x2b000));
    }
    n = 99;
    r.regions = 7;
    binding.layout_width = 2047;
    CHECK(sgx545_engine_ta_build(&binding, a, SGX545_ENGINE_TA_ACTIONS, &n) ==
              SGX535_ENGINE121_RANGE &&
          sgx535_engine121_regions(sgx545_engine_scene_build, &binding, &r) ==
              SGX535_ENGINE121_RANGE &&
          r.regions == 7);
    binding.layout_width = 2048;
    CHECK(sgx545_engine_ta_build(&binding, a, SGX545_ENGINE_TA_ACTIONS - 1, &n) ==
              SGX535_ENGINE121_NO_SPACE &&
          sgx545_engine_ta_build(&binding, NULL, SGX545_ENGINE_TA_ACTIONS, &n) ==
              SGX535_ENGINE121_INVALID &&
          sgx535_engine121_regions(sgx545_engine_scene_build, &binding, NULL) ==
              SGX535_ENGINE121_INVALID);
    binding.gpu_va_bytes += 16;
    CHECK(sgx545_engine_ta_build(&binding, a, SGX545_ENGINE_TA_ACTIONS, &n) ==
              SGX535_ENGINE121_ALIGNMENT &&
          n == 99);
}

static void test_raster(void)
{
    static const struct sgx535_engine121_action tail[] = {
        {W, 0x804, 0x1000ffff, 0}, {SET, 0x12c, 0x04000000, 0x04000000},
        {W, 0x134, 0x04000000, 0}, {CLR, 0x12c, 0, 0x04000000},
        {W, 0xad4, 1, 0},          {W, 0xae0, 1, 0},
        {SET, 0x138, 0x4b, 0x4b},  {W, 0x140, 0x4b, 0},
        {CLR, 0x138, 0, 0x4b},     {W, 0xa08, 1, 0},
        {W, 0x43c, 1, 0},          {W, 0x428, 1, 0},
    };
    static const struct sgx535_engine121_action render[] = {
        {W, 0x404, 0, 0},          {W, 0x40c, 0, 0},          {W, 0x658, 0, 0}, {W, 0x410, 0, 0},
        {W, 0x408, 0x4c013000, 0}, {W, 0x50c, 0x4c02b000, 0}, {W, 0x63c, 3, 0},
    };
    static const struct sgx535_engine121_action alone[] = {{W, 0x404, 3, 0},
                                                           {W, 0x40c, 0, 0},
                                                           {W, 0x658, 0, 0},
                                                           {W, 0x410, 0x00270031, 0},
                                                           {W, 0x63c, 0, 0}};
    struct sgx535_engine121_action a[SGX545_ENGINE_RASTER_ACTIONS + 1], want[32];
    struct sgx535_engine121_raster r = {.regions = 0x4c013000, .next_regions = 0x4c02b000};
    size_t n;

    memset(a, 0xa5, sizeof(a));
    memcpy(want, render, sizeof(render));
    memcpy(want + 7, tail, sizeof(tail));
    n = sgx545_engine_raster_build(&r, a);
    same(a, n, want, 19);
    memset(a, 0xa5, sizeof(a));
    memcpy(want, alone, sizeof(alone));
    memcpy(want + 5, tail, sizeof(tail));
    r = (struct sgx535_engine121_raster){.no_ta = true, .width = 1280, .height = 800};
    n = sgx545_engine_raster_build(&r, a);
    same(a, n, want, 17);
}

/* Each once, and no register that this core lacks or that starts a unit. */
static void test_start_up(void)
{
    size_t i, j;

    for (i = 0; i < SGX545_ENGINE_START_UP_ACTIONS; i++) {
        const struct sgx535_engine121_action *a = &sgx545_engine_start_up[i];

        CHECK(a->kind == W && !a->mask && a->offset && a->offset != 0x008 && a->offset != 0xca0 &&
              a->offset != 0x200 && a->offset != 0x428 && a->offset != 0xac8);
        for (j = 0; j < i; j++)
            CHECK(sgx545_engine_start_up[j].offset != a->offset);
    }
}

int main(void)
{
    test_scenes();
    test_ta();
    test_layout();
    test_raster();
    test_start_up();
    printf("sgx545 engine: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
