// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Independent checks of the SUBMIT register table; literals, not the table. */
#include "../../kernel/engine/poulsback_regtable.h"

#include <stdio.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "regtable check %u line %d: %s\n", checks, __LINE__, #x);              \
        }                                                                                          \
    } while (0)

/* The tables under test, by phase. */
static const struct poulsback_reg_table *core = poulsback_registers_sgx535;

static enum poulsback_reg_status one(poulsback_u32 phase, poulsback_u32 offset, poulsback_u32 value,
                                     int has_va, poulsback_u64 va, poulsback_u32 *out)
{
    struct poulsback_reg_request r = {offset, value, (poulsback_u32)has_va, va, 0};
    poulsback_u32 seen = 0;
    return poulsback_reg_resolve(&core[phase], &r, &seen, out);
}

static poulsback_u32 planes(poulsback_u32 zlsctl, poulsback_u32 stencil_store)
{
    return poulsback_reg_planes(core[POULSBACK_REG_RASTER].depth, zlsctl, stencil_store, 64);
}

static poulsback_u64 plane_bytes(poulsback_u32 zlsctl, poulsback_u32 width, poulsback_u32 height)
{
    return poulsback_reg_zls_bytes(core[POULSBACK_REG_RASTER].depth, zlsctl, width, height);
}

static void single_sample_controls(void)
{
    static const struct {
        poulsback_u32 phase, offset, slot;
    } controls[] = {{POULSBACK_REG_TA, 0x204, 0},
                    {POULSBACK_REG_RASTER, 0x404, 1},
                    {POULSBACK_REG_RASTER, 0x42c, 9}};
    for (unsigned i = 0; i < sizeof(controls) / sizeof(controls[0]); i++) {
        struct poulsback_reg_request r = {controls[i].offset, 0, 0, 0, 0};
        poulsback_u32 seen = 0x80000000U, value = 0x13579bdfU;
        CHECK(poulsback_reg_resolve(&core[controls[i].phase], &r, &seen, &value) ==
              POULSBACK_REG_OK);
        CHECK(value == 0 && seen == (0x80000000U | (1U << controls[i].slot)));
        for (unsigned bit = 0; bit < 32; bit++) {
            r.value = 1U << bit;
            seen = 0x80000000U;
            value = 0x13579bdfU;
            CHECK(poulsback_reg_resolve(&core[controls[i].phase], &r, &seen, &value) ==
                  POULSBACK_REG_BAD_VALUE);
            CHECK(seen == 0x80000000U && value == 0x13579bdfU);
        }
        r.value = 0xffffffffU;
        CHECK(poulsback_reg_resolve(&core[controls[i].phase], &r, &seen, &value) ==
              POULSBACK_REG_BAD_VALUE);
        CHECK(seen == 0x80000000U && value == 0x13579bdfU);
    }
    /* The centre sample positions are nonzero; they remain the producer's 0x88. */
    poulsback_u32 value;
    CHECK(one(POULSBACK_REG_TA, 0x250, 0x88, 0, 0, &value) == POULSBACK_REG_OK && value == 0x88);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c8, 0x88, 0, 0, &value) == POULSBACK_REG_OK &&
          value == 0x88);
}

/* The pixel event's data size and task word take the producer's value alone: each other
 * bit pattern one flip away, 0 and all ones are refused and leave the slot unset. */
static void pixel_event_words(void)
{
    static const struct {
        poulsback_u32 offset, value, slot;
    } words[] = {{0xa60, 4, 24}, {0xa64, 0x4fff, 25}};
    for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        struct poulsback_reg_request r = {words[i].offset, words[i].value, 0, 0, 0};
        poulsback_u32 seen = 0, value = 0x13579bdfU;
        CHECK(poulsback_reg_resolve(&core[POULSBACK_REG_RASTER], &r, &seen, &value) ==
              POULSBACK_REG_OK);
        CHECK(value == words[i].value && seen == 1U << words[i].slot);
        seen = 0;
        value = 0x13579bdfU;
        for (unsigned bit = 0; bit < 34; bit++) {
            r.value = bit < 32 ? words[i].value ^ 1U << bit : bit == 32 ? 0 : 0xffffffffU;
            CHECK(poulsback_reg_resolve(&core[POULSBACK_REG_RASTER], &r, &seen, &value) ==
                  POULSBACK_REG_BAD_VALUE);
            CHECK(!seen && value == 0x13579bdfU);
        }
        CHECK(one(POULSBACK_REG_RASTER, words[i].offset, words[i].value, 1, 0x20000000, &value) ==
              POULSBACK_REG_UNEXPECTED_BO);
    }
}

struct word {
    poulsback_u32 offset, value;
    int bo;
    poulsback_u64 va;
};

/* WORDS are taken and are the whole table of PHASE but for SPARE registers that a job may leave out;
 * with any one left out it is not complete. */
static void whole_phase(poulsback_u32 phase, const struct word *words, poulsback_u32 count,
                        poulsback_u32 spare)
{
    poulsback_u32 i, skip, seen, v;

    CHECK(core[phase].slots == count + spare);
    for (skip = 0; skip <= count; skip++) {
        seen = 0;
        for (i = 0; i < count; i++) {
            struct poulsback_reg_request r = {words[i].offset, words[i].value,
                                              (poulsback_u32)words[i].bo, words[i].va, 0};
            if (i != skip)
                CHECK(poulsback_reg_resolve(&core[phase], &r, &seen, &v) == POULSBACK_REG_OK);
        }
        CHECK(poulsback_reg_complete(&core[phase], seen) == (skip == count));
    }
}

/* The SGX545's own tables: a job of the triangle's words, and what each core refuses of the
 * other's. */
static void sgx545(void)
{
    static const struct word ta[] = {{0x218, 0x01400000, 0, 0},
                                     {0x238, 0, 1, 0x34100000},
                                     {0x23c, 0xa2, 0, 0},
                                     {0x240, 0x358637bd, 0, 0},
                                     {0x244, 0x358637bd, 0, 0}},
                             raster[] = {
                                 {0x400, 0x80, 0, 0},       {0x414, 0xf0100, 0, 0},
                                 {0x41c, 0, 0, 0},          {0x420, 0, 0, 0},
                                 {0x424, 0, 0, 0},          {0x480, 0, 0, 0},
                                 {0xcb0, 0, 1, 0x50000000}, {0x484, 0, 0, 0},
                                 {0x488, 0, 0, 0},          {0x48c, 0, 0, 0},
                                 {0x490, 0, 0, 0},          {0x4b8, 0x3f800000, 0, 0},
                                 {0x4bc, 0x300, 0, 0},      {0x4c4, 0, 1, 0x34200000},
                                 {0x4dc, 0, 0, 0},          {0xa5c, 0, 1, 0x200001a0},
                                 {0xa60, 4, 0, 0},          {0xa64, 1, 0, 0},
                             };
    /* The core's clocks, samples, tiles, scene, kicks, code bases and events; 0x250 is the sample
     * position of the SGX535 alone. */
    static const poulsback_u32 kernel_only[] = {
        0x000, 0x004, 0x080, 0x110, 0x130, 0x200, 0x204, 0x208, 0x20c, 0x210, 0x214,
        0x21c, 0x220, 0x224, 0x230, 0x234, 0x248, 0x24c, 0x250, 0x274, 0x2a8, 0x408,
        0x40c, 0x410, 0x418, 0x428, 0x42c, 0x494, 0x4c8, 0x4e8, 0x50c, 0x520, 0x62c,
        0x630, 0x634, 0x63c, 0x658, 0x694, 0x698, 0x73c, 0x74c, 0x800, 0x804, 0xa08,
        0xa0c, 0xa34, 0xa74, 0xab8, 0xac8, 0xc00, 0xc70, 0xc74, 0xc78, 0xc84, 0xcac};
    /* one value of each register that takes few, and its neighbours */
    static const struct {
        poulsback_u32 phase, offset, value, allowed;
    } values[] = {
        {POULSBACK_REG_TA, 0x23c, 0xa2, 1},           {POULSBACK_REG_TA, 0x23c, 0x82, 0},
        {POULSBACK_REG_TA, 0x240, 0x358637bd, 1},     {POULSBACK_REG_TA, 0x240, 0, 0},
        {POULSBACK_REG_TA, 0x244, 0x358637bd, 1},     {POULSBACK_REG_TA, 0x244, 0x358637bc, 0},
        {POULSBACK_REG_RASTER, 0x400, 0x80, 1},       {POULSBACK_REG_RASTER, 0x400, 0xffff80, 0},
        {POULSBACK_REG_RASTER, 0x414, 0xf0000, 1},    {POULSBACK_REG_RASTER, 0x414, 0xf0100, 1},
        {POULSBACK_REG_RASTER, 0x414, 0x100, 1},      {POULSBACK_REG_RASTER, 0x414, 0, 0},
        {POULSBACK_REG_RASTER, 0x414, 0x70000, 0},    {POULSBACK_REG_RASTER, 0x414, 0xf0200, 0},
        {POULSBACK_REG_RASTER, 0x41c, 0xffffffff, 1}, {POULSBACK_REG_RASTER, 0x420, 0x7fc00000, 1},
        {POULSBACK_REG_RASTER, 0x424, 0xff800000, 1}, {POULSBACK_REG_RASTER, 0x4b8, 0, 1},
        {POULSBACK_REG_RASTER, 0x4b8, 0x3f000000, 1}, {POULSBACK_REG_RASTER, 0x4b8, 0x3f800000, 1},
        {POULSBACK_REG_RASTER, 0x4b8, 0x3f800001, 0}, {POULSBACK_REG_RASTER, 0x4b8, 0xbf000000, 0},
        {POULSBACK_REG_RASTER, 0x4bc, 0x300, 1},      {POULSBACK_REG_RASTER, 0x4bc, 0x200, 0},
        {POULSBACK_REG_RASTER, 0x4bc, 0x301, 0},      {POULSBACK_REG_RASTER, 0x4dc, 0, 1},
        {POULSBACK_REG_RASTER, 0x4dc, 2, 0},          {POULSBACK_REG_RASTER, 0x480, 0, 1},
        {POULSBACK_REG_RASTER, 0x480, 0x1ffffe, 1},   {POULSBACK_REG_RASTER, 0x480, 0x200000, 0},
        {POULSBACK_REG_RASTER, 0x480, 1, 0},
    };
    poulsback_u32 i, v = 0, known = 0, offset;

    core = poulsback_registers_sgx545;
    whole_phase(POULSBACK_REG_TA, ta, sizeof(ta) / sizeof(ta[0]), 0);
    whole_phase(POULSBACK_REG_RASTER, raster, sizeof(raster) / sizeof(raster[0]), 1);
    for (i = 0; i < sizeof(kernel_only) / sizeof(kernel_only[0]); i++) {
        CHECK(one(POULSBACK_REG_TA, kernel_only[i], 0, 0, 0, &v) == POULSBACK_REG_UNKNOWN);
        CHECK(one(POULSBACK_REG_RASTER, kernel_only[i], 0, 0, 0, &v) == POULSBACK_REG_UNKNOWN);
    }
    for (offset = 0; offset < 0x2000; offset += 4)
        for (i = 0; i < POULSBACK_REG_PHASES; i++)
            known += one(i, offset, 0, 0, 0, &v) != POULSBACK_REG_UNKNOWN;
    CHECK(known == (sizeof(ta) + sizeof(raster)) / sizeof(ta[0]) + 1U);
    CHECK(!one(POULSBACK_REG_TA, 0x238, 0, 1, 0x34100000, &v) && v == 0x34100000);
    CHECK(!one(POULSBACK_REG_RASTER, 0x4c4, 0, 1, 0x34200000, &v) && v == 0x420000);
    for (i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        CHECK(one(values[i].phase, values[i].offset, values[i].value, 0, 0, &v) ==
              (values[i].allowed ? POULSBACK_REG_OK : POULSBACK_REG_BAD_VALUE));
        CHECK(one(values[i].phase, values[i].offset, values[i].value, 1, 0x50000000, &v) ==
              POULSBACK_REG_UNEXPECTED_BO);
    }
    /* a raster without a TA starts with another word, and only that */
    for (i = 0; i < 2; i++) {
        const struct poulsback_reg_request r = {0x4bc, i ? 0x200 : 0x300, 0, 0, 1};
        poulsback_u32 seen = 0;
        CHECK(poulsback_reg_resolve(&core[POULSBACK_REG_RASTER], &r, &seen, &v) ==
              (i ? POULSBACK_REG_OK : POULSBACK_REG_BAD_VALUE));
    }
    /* the order of the tiles: a raster without a TA alone may name it, and leave it out */
    for (i = 0; i < 0x200; i++) {
        struct poulsback_reg_request r = {0x404, i, 0, 0, 1};
        poulsback_u32 seen = 0;
        CHECK(poulsback_reg_resolve(&core[POULSBACK_REG_RASTER], &r, &seen, &v) ==
              (i == 3 || i == 0x13 || i == 0x23 || i == 0x33 ? POULSBACK_REG_OK
                                                             : POULSBACK_REG_BAD_VALUE));
        r.raster_only = 0;
        CHECK(poulsback_reg_resolve(&core[POULSBACK_REG_RASTER], &r, &seen, &v) !=
              POULSBACK_REG_OK);
    }
    /* the background's object: up to two coordinate sets and nothing else beside its address */
    for (i = 0; i < 8; i++)
        CHECK(one(POULSBACK_REG_RASTER, 0x4c4, i << 24, 1, 0x34000000, &v) ==
              (i == 0 || i == 2 || i == 4 ? POULSBACK_REG_OK : POULSBACK_REG_BAD_VALUE));
    CHECK(!one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x34000000, &v) && v == 0x2400000);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x8000000, 1, 0x34000000, &v) ==
          POULSBACK_REG_BAD_VALUE);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 0, 0, &v) == POULSBACK_REG_NEEDS_BO);
    /* four bits of the depth base, and none from the client */
    CHECK(!one(POULSBACK_REG_RASTER, 0xcb0, 0, 1, 0x5ffff000, &v) && v == 0x50000000);
    CHECK(one(POULSBACK_REG_RASTER, 0xcb0, 0x100000, 1, 0x50000000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    /* the SGX535's words: a scene without bit 24, a pixel task's word, a depth buffer */
    CHECK(one(POULSBACK_REG_TA, 0x218, 0x400000, 0, 0, &v) == POULSBACK_REG_BAD_VALUE);
    CHECK(one(POULSBACK_REG_RASTER, 0xa64, 0x4fff, 0, 0, &v) == POULSBACK_REG_BAD_VALUE);
    CHECK(one(POULSBACK_REG_RASTER, 0x480, 0x4513d0, 0, 0, &v) == POULSBACK_REG_BAD_VALUE);
    /* the planes: 16-byte steps from the base, and only a stencil has bit 31, always */
    for (i = 0; i < 4; i++) {
        const poulsback_u32 plane = 0x484 + 4 * i, apart = i < 2 ? 0 : 0x80000000U;

        CHECK(!one(POULSBACK_REG_RASTER, plane, 0, 0, 0, &v) && v == 0);
        CHECK(!one(POULSBACK_REG_RASTER, plane, apart, 1, 0x5fff0010, &v) &&
              v == (0x0fff0010U | apart));
        CHECK(one(POULSBACK_REG_RASTER, plane, apart, 1, 0x50000008, &v) ==
              POULSBACK_REG_BAD_ADDRESS);
        CHECK(one(POULSBACK_REG_RASTER, plane, apart ^ 0x80000000U, 1, 0x50000000, &v) ==
              POULSBACK_REG_BAD_ADDRESS);
        CHECK(one(POULSBACK_REG_RASTER, plane, apart | 0x10, 1, 0x50000000, &v) ==
              POULSBACK_REG_BAD_ADDRESS);
        CHECK(one(POULSBACK_REG_RASTER, plane, 0x80000000U, 0, 0, &v) == POULSBACK_REG_NEEDS_BO);
    }
    {
        const struct poulsback_reg_depth_word *const word = core[POULSBACK_REG_RASTER].depth;

        /* the stencil is a plane of its own */
        CHECK(poulsback_reg_planes(word, 0x00140014, 0, 64) == POULSBACK_REG_PLANE_DEPTH);
        CHECK(poulsback_reg_planes(word, 0x00160014, 0x80000000U, 64) ==
              (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
        /* none without the bit that gives them, nor in rows shorter than the frame */
        CHECK(poulsback_reg_planes(word, 0, 0x80000000U, 32) == 0);
        CHECK(poulsback_reg_planes(word, 0x0004000c, 0, 64) == 0);
        CHECK(poulsback_reg_planes(word, 0x0014000c, 0, 64) == POULSBACK_REG_PLANE_DEPTH);
        CHECK(poulsback_reg_planes(word, 0x0014000c, 0, 65) == 0);
        /* a stencil that is loaded and has nowhere to be stored */
        CHECK(poulsback_reg_planes(word, 0x0014600e, 0, 64) == 0);
        CHECK(poulsback_reg_planes(word, 0x0014600e, 0x80000000U, 64) ==
              (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
        /* rows of 96, then of 64 for 33 pixels, each in 32 bits */
        CHECK(poulsback_reg_zls_bytes(word, 0x00140014, 96, 64) == 96 * 64 * 4);
        CHECK(poulsback_reg_zls_bytes(word, 0x0014000c, 33, 33) == 64 * 64 * 4);
    }
    core = poulsback_registers_sgx535;
    CHECK(one(POULSBACK_REG_TA, 0x218, 0x01400000, 0, 0, &v) == POULSBACK_REG_BAD_VALUE);
    CHECK(one(POULSBACK_REG_RASTER, 0xa64, 1, 0, 0, &v) == POULSBACK_REG_BAD_VALUE);
}

int main(void)
{
    /* Prefix registers and BO addresses, including a background object in a
     * PARAMETER BO (BGOBJTAG relocation, docs/internals/kernel/engine.md#registers). */
    static const struct word ta[] = {{0x204, 0, 0, 0},          {0x218, 0x400000, 0, 0},
                                     {0x23c, 0x82, 0, 0},       {0x240, 0x358637bd, 0, 0},
                                     {0x244, 0x358637bd, 0, 0}, {0x250, 0x88, 0, 0},
                                     {0x238, 0, 1, 0x20001680}},
                             raster[] = {
                                 {0x400, 0xffff80, 0, 0},   {0x404, 0, 0, 0},
                                 {0x40c, 0, 0, 0},          {0x410, 0x120012, 0, 0},
                                 {0x414, 0xf0000, 0, 0},    {0x418, 1, 0, 0},
                                 {0x41c, 0x1e3ce508, 0, 0}, {0x420, 0x1e3ce508, 0, 0},
                                 {0x424, 0xef, 0, 0},       {0x42c, 0, 0, 0},
                                 {0x480, 0x4513d0, 0, 0},   {0xcb0, 0, 1, 0x50000000},
                                 {0x484, 0, 1, 0x50000000}, {0x488, 0, 0, 0},
                                 {0x48c, 0, 0, 0},          {0x490, 0, 0, 0},
                                 {0x494, 0xff, 0, 0},       {0x4c4, 0x2000000, 1, 0x34200000},
                                 {0x4bc, 0x200, 0, 0},      {0x4b8, 0x3f800000, 0, 0},
                                 {0x4c8, 0x88, 0, 0},       {0x4dc, 0, 0, 0},
                                 {0x800, 1, 0, 0},          {0xa5c, 0, 1, 0x200001a0},
                                 {0xa60, 4, 0, 0},          {0xa64, 0x4fff, 0, 0}};
    static const poulsback_u32 forbidden[] = {0x200, 0x428, 0x080, 0x630, 0x620, 0x624,
                                              0x694, 0xc78, 0xc84, 0xc70, 0xc00, 0xa0c,
                                              0x130, 0x134, 0x69c, 0xab8, 0x220, 0x408,
                                              0x208, 0x20c, 0x210, 0x214, 0x248}; /* + TE screen */
    poulsback_u32 v, seen, i;

    seen = 0;
    for (i = 0; i < sizeof(ta) / sizeof(ta[0]); i++) {
        struct poulsback_reg_request r = {ta[i].offset, ta[i].value, (poulsback_u32)ta[i].bo,
                                          ta[i].va, 0};
        CHECK(poulsback_reg_resolve(&core[POULSBACK_REG_TA], &r, &seen, &v) == POULSBACK_REG_OK);
        CHECK(v == (ta[i].bo ? (poulsback_u32)ta[i].va : ta[i].value));
    }
    CHECK(poulsback_reg_complete(&core[POULSBACK_REG_TA], seen));
    CHECK(!poulsback_reg_complete(&core[POULSBACK_REG_TA], 0));
    CHECK(!poulsback_reg_complete(&core[POULSBACK_REG_RASTER], 0));
    /* Only a complete phase submits: with any register left out the job would run on the last job's
     * state. */
    whole_phase(POULSBACK_REG_TA, ta, sizeof(ta) / sizeof(ta[0]), 0);
    whole_phase(POULSBACK_REG_RASTER, raster, sizeof(raster) / sizeof(raster[0]), 0);
    /* They are the whole table: a phase sets at most its slot count. */
    CHECK(sizeof(ta) / sizeof(ta[0]) == POULSBACK_REG_TA_SLOTS);
    CHECK(sizeof(raster) / sizeof(raster[0]) == POULSBACK_REG_RASTER_SLOTS);
    {
        unsigned known[2] = {0, 0};
        for (poulsback_u32 offset = 0; offset < 0x2000; offset += 4)
            for (poulsback_u32 phase = POULSBACK_REG_TA; phase <= POULSBACK_REG_RASTER; phase++)
                known[phase] += one(phase, offset, 0, 0, 0, &v) != POULSBACK_REG_UNKNOWN;
        CHECK(known[POULSBACK_REG_TA] == POULSBACK_REG_TA_SLOTS &&
              known[POULSBACK_REG_RASTER] == POULSBACK_REG_RASTER_SLOTS);
    }
    /* What the dump prints for these registers. */
    CHECK(!one(POULSBACK_REG_RASTER, 0xcb0, 0, 1, 0x50000000, &v) && v == 0x50000000);
    CHECK(!one(POULSBACK_REG_RASTER, 0x484, 0, 1, 0x50000000, &v) && v == 0);
    CHECK(!one(POULSBACK_REG_RASTER, 0x484, 0, 1, 0x50001000, &v) && v == 0x1000);
    CHECK(!one(POULSBACK_REG_RASTER, 0xa5c, 0, 1, 0x200001a0, &v) && v == 0x200001a0);
    /* BGOBJTAG: TSPDATASIZE kept, the vertex pointer in 16-byte units from the
     * 3D request base 0x30000000 (EMGD: 0x02061d00 over base 0xd8000000). */
    CHECK(!one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x34200000, &v) && v == 0x2420000);
    CHECK(!one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x3feffff0, &v) && v == 0x2feffff);
    /* PARAMETER ends a megabyte below the shader code: no background object there. */
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x3ff00000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(!one(POULSBACK_REG_RASTER, 0x4c4, 0, 0, 0, &v) && v == 0);

    /* A register set twice in one phase. */
    {
        struct poulsback_reg_request r = {0x400, 1, 0, 0, 0};
        seen = 0;
        CHECK(poulsback_reg_resolve(&core[POULSBACK_REG_RASTER], &r, &seen, &v) ==
              POULSBACK_REG_OK);
        CHECK(poulsback_reg_resolve(&core[POULSBACK_REG_RASTER], &r, &seen, &v) ==
              POULSBACK_REG_DUPLICATE);
    }
    /* Kicks, resets, routing, DPM, enables, code banks, scene: never a job's. */
    for (i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
        CHECK(one(POULSBACK_REG_TA, forbidden[i], 0, 0, 0, &v) == POULSBACK_REG_UNKNOWN);
        CHECK(one(POULSBACK_REG_RASTER, forbidden[i], 0, 0, 0, &v) == POULSBACK_REG_UNKNOWN);
    }
    CHECK(one(POULSBACK_REG_TA, 0x400, 0, 0, 0, &v) == POULSBACK_REG_UNKNOWN);
    CHECK(one(POULSBACK_REG_RASTER, 0x238, 0, 1, 0x20000000, &v) == POULSBACK_REG_UNKNOWN);

    /* Value rules. */
    single_sample_controls();
    sgx545();
    pixel_event_words();
    CHECK(one(POULSBACK_REG_TA, 0x218, 0x01400000, 0, 0, &v) == POULSBACK_REG_BAD_VALUE);
    CHECK(one(POULSBACK_REG_TA, 0x204, 5, 1, 0x60000000, &v) == POULSBACK_REG_UNEXPECTED_BO);
    CHECK(one(POULSBACK_REG_TA, 0x238, 0x20001680, 0, 0, &v) == POULSBACK_REG_NEEDS_BO);
    CHECK(one(POULSBACK_REG_TA, 0x238, 4, 1, 0x20001680, &v) == POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_TA, 0x238, 0, 1, 0x20001682, &v) == POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_TA, 0x238, 0, 1, 0x100000000ULL, &v) == POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0xa5c, 0, 1, 0x200001a8, &v) == POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0x410, 0, 0, 0, &v) == POULSBACK_REG_OK && v == 0);
    CHECK(one(POULSBACK_REG_RASTER, 0x410, 0x120012, 1, 0x60000000, &v) ==
          POULSBACK_REG_UNEXPECTED_BO);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2200000, 0, 0, &v) == POULSBACK_REG_BAD_VALUE);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 0, 0, &v) == POULSBACK_REG_NEEDS_BO);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2000010, 1, 0x34200000, &v) ==
          POULSBACK_REG_BAD_VALUE);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x32000000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x40000000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x34200008, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x60000000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0x484, 0x1000, 0, 0, &v) == POULSBACK_REG_NEEDS_BO);
    CHECK(one(POULSBACK_REG_RASTER, 0x484, 0, 0, 0, &v) == POULSBACK_REG_OK && v == 0);
    CHECK(one(POULSBACK_REG_RASTER, 0xcb0, 1, 1, 0x50000000, &v) == POULSBACK_REG_BAD_ADDRESS);
    /* The stencil bases take their ENABLE (bit 31, separate stencil planes) over a BO address;
     * no other bit, no enable without a plane, and the depth bases and 0xcb0 take none. */
    CHECK(!one(POULSBACK_REG_RASTER, 0x48c, 0x80000000U, 1, 0x50001000, &v) && v == 0x80001000U);
    CHECK(!one(POULSBACK_REG_RASTER, 0x490, 0x80000000U, 1, 0x5fff0000, &v) && v == 0x8fff0000U);
    CHECK(!one(POULSBACK_REG_RASTER, 0x490, 0, 1, 0x5fff0000, &v) && v == 0x0fff0000U);
    CHECK(one(POULSBACK_REG_RASTER, 0x490, 0x40000000, 1, 0x50001000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0x48c, 0x8000000fU, 1, 0x50001000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0x48c, 0x80000000U, 0, 0, &v) == POULSBACK_REG_NEEDS_BO);
    CHECK(one(POULSBACK_REG_RASTER, 0x484, 0x80000000U, 1, 0x50000000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0x488, 0x80000000U, 1, 0x50000000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(one(POULSBACK_REG_RASTER, 0xcb0, 0x80000000U, 1, 0x50000000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);

    /* Planes from ZLSCTL's store format, with or without its store bits: Mesa's D24S8
     * store (sgx535_frame_core's registers), a D16 store, with the load added, a job that stores
     * nothing (its partial renders still store), and what has no plane to split with. */
    CHECK(planes(0x00450fd0, 0) == (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(planes(0x006a0ff6, 0) == POULSBACK_REG_PLANE_DEPTH);
    CHECK(planes(0x00650fd6, 0) == (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(planes(0x00000f00, 0) == POULSBACK_REG_PLANE_DEPTH); /* extent alone */
    CHECK(planes(0x00450fc0, 0) ==
          (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL)); /* no store bit */
    CHECK(planes(0x000a0f00, 0) == POULSBACK_REG_PLANE_DEPTH);        /* D16, no store */
    CHECK(planes(0x000f0010, 0) == 0);                                /* ZLOADFORMAT 3 */
    CHECK(planes(0x000c0010, 0) == 0);                                /* ZSTOREFORMAT 3 */
    /* F32Z (a split's scratch): depth, and stencil only when the stencil store base names a
     * separate plane (E: ENABLE in 0x490); X's chain job 1 (load D24S8 0x200026, store F32Z
     * 0x4000d0, ENABLE on the scratch's 0x490 only) and job n (load F32Z, store D24S8). */
    const poulsback_u32 E = 0x80000000U;
    CHECK(planes(0x00000010, 0) == POULSBACK_REG_PLANE_DEPTH);
    CHECK(planes(0x00000090, E) == (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(planes(0x00000090, 0) == POULSBACK_REG_PLANE_DEPTH); /* no ENABLE */
    CHECK(planes(0x00000010, E) ==
          (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL)); /* ENABLE, no SSTOREEN */
    CHECK(planes(0x00610ff6, E) == (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(planes(0x00640ff6, 0) == (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(planes(0x00000080, 0) == POULSBACK_REG_PLANE_DEPTH); /* SSTOREEN only */
    CHECK(planes(0x00030090, E) == 0);                         /* F32Z store, ZLOADFORMAT 3 */

    /* A ZLS base's span: the user driver's backing per base. */
    CHECK(plane_bytes(0x00052700, 640, 480) == 1228800ULL);    /* D24S8, 40 tiles */
    CHECK(plane_bytes(0x00051300, 300, 300) == 409600ULL);     /* 320 x 320 x 4 */
    CHECK(plane_bytes(0x000a2700, 640, 480) == 614400ULL);     /* D16: 2 bytes */
    CHECK(plane_bytes(0x00062700, 640, 480) == 1228800ULL);    /* mixed formats: 4 */
    CHECK(plane_bytes(0x00050000, 640, 480) == 1228800ULL);    /* narrow extent: frame */
    CHECK(plane_bytes(0x00057f00, 640, 480) == 3932160ULL);    /* wider pitch: 2048 */
    CHECK(plane_bytes(0x000f2700, 640, 480) == 1228800ULL);    /* format 3: 4 bytes */
    CHECK(plane_bytes(0x0005ff00, 2048, 2048) == 33554432ULL); /* the largest */
    CHECK(plane_bytes(0, 1, 1) == 4096ULL);                    /* 32 x 32 x 4 */
    /* One sample per pixel (single_sample_controls; the TE screen words are refused
     * above), so an extent twice the frame wide is a 1x pitch, not 4x the plane. */
    CHECK(plane_bytes(0x00051f00, 256, 256) == 524288ULL); /* 512 x 256 x 4 */

    printf("regtable: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
