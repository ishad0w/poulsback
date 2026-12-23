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

static enum poulsback_reg_status one(sgx535_u32 phase, sgx535_u32 offset, sgx535_u32 value,
                                     int has_va, sgx535_u64 va, sgx535_u32 *out)
{
    struct poulsback_reg_request r = {offset, value, (sgx535_u32)has_va, va};
    sgx535_u32 seen = 0;
    return poulsback_reg_resolve(phase, &r, &seen, out);
}

static void single_sample_controls(void)
{
    static const struct {
        sgx535_u32 phase, offset, slot;
    } controls[] = {{POULSBACK_REG_TA, 0x204, 0},
                    {POULSBACK_REG_RASTER, 0x404, 1},
                    {POULSBACK_REG_RASTER, 0x42c, 9}};
    for (unsigned i = 0; i < sizeof(controls) / sizeof(controls[0]); i++) {
        struct poulsback_reg_request r = {controls[i].offset, 0, 0, 0};
        sgx535_u32 seen = 0x80000000U, value = 0x13579bdfU;
        CHECK(poulsback_reg_resolve(controls[i].phase, &r, &seen, &value) == POULSBACK_REG_OK);
        CHECK(value == 0 && seen == (0x80000000U | (1U << controls[i].slot)));
        for (unsigned bit = 0; bit < 32; bit++) {
            r.value = 1U << bit;
            seen = 0x80000000U;
            value = 0x13579bdfU;
            CHECK(poulsback_reg_resolve(controls[i].phase, &r, &seen, &value) ==
                  POULSBACK_REG_BAD_VALUE);
            CHECK(seen == 0x80000000U && value == 0x13579bdfU);
        }
        r.value = 0xffffffffU;
        CHECK(poulsback_reg_resolve(controls[i].phase, &r, &seen, &value) ==
              POULSBACK_REG_BAD_VALUE);
        CHECK(seen == 0x80000000U && value == 0x13579bdfU);
    }
    /* The centre sample positions are nonzero; they remain the producer's 0x88. */
    sgx535_u32 value;
    CHECK(one(POULSBACK_REG_TA, 0x250, 0x88, 0, 0, &value) == POULSBACK_REG_OK && value == 0x88);
    CHECK(one(POULSBACK_REG_RASTER, 0x4c8, 0x88, 0, 0, &value) == POULSBACK_REG_OK &&
          value == 0x88);
}

/* The pixel event's data size and task word take the producer's value alone: each other
 * bit pattern one flip away, 0 and all ones are refused and leave the slot unset. */
static void pixel_event_words(void)
{
    static const struct {
        sgx535_u32 offset, value, slot;
    } words[] = {{0xa60, 4, 24}, {0xa64, 0x4fff, 25}};
    for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        struct poulsback_reg_request r = {words[i].offset, words[i].value, 0, 0};
        sgx535_u32 seen = 0, value = 0x13579bdfU;
        CHECK(poulsback_reg_resolve(POULSBACK_REG_RASTER, &r, &seen, &value) == POULSBACK_REG_OK);
        CHECK(value == words[i].value && seen == 1U << words[i].slot);
        seen = 0;
        value = 0x13579bdfU;
        for (unsigned bit = 0; bit < 34; bit++) {
            r.value = bit < 32 ? words[i].value ^ 1U << bit : bit == 32 ? 0 : 0xffffffffU;
            CHECK(poulsback_reg_resolve(POULSBACK_REG_RASTER, &r, &seen, &value) ==
                  POULSBACK_REG_BAD_VALUE);
            CHECK(!seen && value == 0x13579bdfU);
        }
        CHECK(one(POULSBACK_REG_RASTER, words[i].offset, words[i].value, 1, 0x20000000, &value) ==
              POULSBACK_REG_UNEXPECTED_BO);
    }
}

int main(void)
{
    /* Prefix registers and BO addresses, including a background object in a
     * PARAMETER BO (BGOBJTAG relocation, docs/internals/kernel/engine.md#registers). */
    static const struct {
        sgx535_u32 offset, value;
        int bo;
        sgx535_u64 va;
    } ta[] = {{0x204, 0, 0, 0},          {0x218, 0x400000, 0, 0},   {0x23c, 0x82, 0, 0},
              {0x240, 0x358637bd, 0, 0}, {0x244, 0x358637bd, 0, 0}, {0x250, 0x88, 0, 0},
              {0x238, 0, 1, 0x20001680}},
      raster[] = {
          {0x400, 0xffff80, 0, 0},   {0x404, 0, 0, 0},          {0x40c, 0, 0, 0},
          {0x410, 0x120012, 0, 0},   {0x414, 0xf0000, 0, 0},    {0x418, 1, 0, 0},
          {0x41c, 0x1e3ce508, 0, 0}, {0x420, 0x1e3ce508, 0, 0}, {0x424, 0xf1, 0, 0},
          {0x42c, 0, 0, 0},          {0x480, 0x4513d0, 0, 0},   {0xcb0, 0, 1, 0x50000000},
          {0x484, 0, 1, 0x50000000}, {0x488, 0, 0, 0},          {0x48c, 0, 0, 0},
          {0x490, 0, 0, 0},          {0x494, 0xff, 0, 0},       {0x4c4, 0x2000000, 1, 0x34200000},
          {0x4bc, 0x200, 0, 0},      {0x4b8, 0x3f800000, 0, 0}, {0x4c8, 0x88, 0, 0},
          {0x4dc, 0, 0, 0},          {0x800, 1, 0, 0},          {0xa5c, 0, 1, 0x200001a0},
          {0xa60, 4, 0, 0},          {0xa64, 0x4fff, 0, 0}};
    static const sgx535_u32
        forbidden[] = {0x200, 0x428, 0x080, 0x630, 0x620, 0x624, 0x694, 0xc78,
                       0xc84, 0xc70, 0xc00, 0xa0c, 0x130, 0x134, 0x69c, 0xab8,
                       0x220, 0x408, 0x208, 0x20c, 0x210, 0x214, 0x248}; /* + TE screen */
    sgx535_u32 v, seen, i;

    seen = 0;
    for (i = 0; i < sizeof(ta) / sizeof(ta[0]); i++) {
        struct poulsback_reg_request r = {ta[i].offset, ta[i].value, (sgx535_u32)ta[i].bo,
                                          ta[i].va};
        CHECK(poulsback_reg_resolve(POULSBACK_REG_TA, &r, &seen, &v) == POULSBACK_REG_OK);
        CHECK(v == (ta[i].bo ? (sgx535_u32)ta[i].va : ta[i].value));
    }
    CHECK(poulsback_reg_complete(POULSBACK_REG_TA, seen));
    seen = 0;
    for (i = 0; i < sizeof(raster) / sizeof(raster[0]); i++) {
        struct poulsback_reg_request r = {raster[i].offset, raster[i].value,
                                          (sgx535_u32)raster[i].bo, raster[i].va};
        CHECK(poulsback_reg_resolve(POULSBACK_REG_RASTER, &r, &seen, &v) == POULSBACK_REG_OK);
    }
    CHECK(poulsback_reg_complete(POULSBACK_REG_RASTER, seen));
    /* Only a complete phase submits: none of its registers, or any one left
     * out, is incomplete (the job would run on the last job's state). */
    CHECK(!poulsback_reg_complete(POULSBACK_REG_TA, 0));
    CHECK(!poulsback_reg_complete(POULSBACK_REG_RASTER, 0));
    CHECK(!poulsback_reg_complete(7, ~0U));
    for (sgx535_u32 skip = 0; skip < sizeof(ta) / sizeof(ta[0]); skip++) {
        seen = 0;
        for (i = 0; i < sizeof(ta) / sizeof(ta[0]); i++) {
            struct poulsback_reg_request r = {ta[i].offset, ta[i].value, (sgx535_u32)ta[i].bo,
                                              ta[i].va};
            if (i != skip)
                CHECK(poulsback_reg_resolve(POULSBACK_REG_TA, &r, &seen, &v) == POULSBACK_REG_OK);
        }
        CHECK(!poulsback_reg_complete(POULSBACK_REG_TA, seen));
    }
    for (sgx535_u32 skip = 0; skip < sizeof(raster) / sizeof(raster[0]); skip++) {
        seen = 0;
        for (i = 0; i < sizeof(raster) / sizeof(raster[0]); i++) {
            struct poulsback_reg_request r = {raster[i].offset, raster[i].value,
                                              (sgx535_u32)raster[i].bo, raster[i].va};
            if (i != skip)
                CHECK(poulsback_reg_resolve(POULSBACK_REG_RASTER, &r, &seen, &v) ==
                      POULSBACK_REG_OK);
        }
        CHECK(!poulsback_reg_complete(POULSBACK_REG_RASTER, seen));
    }
    /* They are the whole table: a phase sets at most its slot count. */
    CHECK(sizeof(ta) / sizeof(ta[0]) == POULSBACK_REG_TA_SLOTS);
    CHECK(sizeof(raster) / sizeof(raster[0]) == POULSBACK_REG_RASTER_SLOTS);
    {
        unsigned known[2] = {0, 0};
        for (sgx535_u32 offset = 0; offset < 0x2000; offset += 4)
            for (sgx535_u32 phase = POULSBACK_REG_TA; phase <= POULSBACK_REG_RASTER; phase++)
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
    CHECK(!one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x3fffeff0, &v) && v == 0x2fffeff);
    /* PARAMETER's last page is its guard: no background object there. */
    CHECK(one(POULSBACK_REG_RASTER, 0x4c4, 0x2000000, 1, 0x3ffff000, &v) ==
          POULSBACK_REG_BAD_ADDRESS);
    CHECK(!one(POULSBACK_REG_RASTER, 0x4c4, 0, 0, 0, &v) && v == 0);

    /* A register set twice in one phase. */
    {
        struct poulsback_reg_request r = {0x400, 1, 0, 0};
        seen = 0;
        CHECK(poulsback_reg_resolve(POULSBACK_REG_RASTER, &r, &seen, &v) == POULSBACK_REG_OK);
        CHECK(poulsback_reg_resolve(POULSBACK_REG_RASTER, &r, &seen, &v) ==
              POULSBACK_REG_DUPLICATE);
    }
    /* Kicks, resets, routing, DPM, enables, code banks, scene: never a job's. */
    for (i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
        CHECK(one(POULSBACK_REG_TA, forbidden[i], 0, 0, 0, &v) == POULSBACK_REG_UNKNOWN);
        CHECK(one(POULSBACK_REG_RASTER, forbidden[i], 0, 0, 0, &v) == POULSBACK_REG_UNKNOWN);
    }
    CHECK(one(POULSBACK_REG_TA, 0x400, 0, 0, 0, &v) == POULSBACK_REG_UNKNOWN);
    CHECK(one(POULSBACK_REG_RASTER, 0x238, 0, 1, 0x20000000, &v) == POULSBACK_REG_UNKNOWN);
    CHECK(one(7, 0x204, 0, 0, 0, &v) == POULSBACK_REG_UNKNOWN);

    /* Value rules. */
    single_sample_controls();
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
     * store (sgx535_depth_state.c), its D16 store, with the load added, a job that stores
     * nothing (its partial renders still store), and what has no plane to split with. */
    CHECK(poulsback_reg_planes(0x00450fd0, 0) ==
          (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(poulsback_reg_planes(0x006a0ff6, 0) == POULSBACK_REG_PLANE_DEPTH);
    CHECK(poulsback_reg_planes(0x00650fd6, 0) ==
          (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(poulsback_reg_planes(0x00000f00, 0) == POULSBACK_REG_PLANE_DEPTH); /* extent alone */
    CHECK(poulsback_reg_planes(0x00450fc0, 0) ==
          (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));        /* no store bit */
    CHECK(poulsback_reg_planes(0x000a0f00, 0) == POULSBACK_REG_PLANE_DEPTH); /* D16, no store */
    CHECK(poulsback_reg_planes(0x000f0010, 0) == 0);                         /* ZLOADFORMAT 3 */
    CHECK(poulsback_reg_planes(0x000c0010, 0) == 0);                         /* ZSTOREFORMAT 3 */
    /* F32Z (a split's scratch): depth, and stencil only when the stencil store base names a
     * separate plane (E: ENABLE in 0x490); X's chain job 1 (load D24S8 0x200026, store F32Z
     * 0x4000d0, ENABLE on the scratch's 0x490 only) and job n (load F32Z, store D24S8). */
    const sgx535_u32 E = 0x80000000U;
    CHECK(poulsback_reg_planes(0x00000010, 0) == POULSBACK_REG_PLANE_DEPTH);
    CHECK(poulsback_reg_planes(0x00000090, E) ==
          (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(poulsback_reg_planes(0x00000090, 0) == POULSBACK_REG_PLANE_DEPTH); /* no ENABLE */
    CHECK(poulsback_reg_planes(0x00000010, E) ==
          (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL)); /* ENABLE, no SSTOREEN */
    CHECK(poulsback_reg_planes(0x00610ff6, E) ==
          (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(poulsback_reg_planes(0x00640ff6, 0) ==
          (POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL));
    CHECK(poulsback_reg_planes(0x00000080, 0) == POULSBACK_REG_PLANE_DEPTH); /* SSTOREEN only */
    CHECK(poulsback_reg_planes(0x00030090, E) == 0); /* F32Z store, ZLOADFORMAT 3 */

    /* A ZLS base's span: the user driver's backing per base. */
    CHECK(poulsback_reg_zls_bytes(0x00052700, 640, 480) == 1228800ULL); /* D24S8, 40 tiles */
    CHECK(poulsback_reg_zls_bytes(0x00051300, 300, 300) == 409600ULL);  /* 320 x 320 x 4 */
    CHECK(poulsback_reg_zls_bytes(0x000a2700, 640, 480) == 614400ULL);  /* D16: 2 bytes */
    CHECK(poulsback_reg_zls_bytes(0x00062700, 640, 480) == 1228800ULL); /* mixed formats: 4 */
    CHECK(poulsback_reg_zls_bytes(0x00050000, 640, 480) == 1228800ULL); /* narrow extent: frame */
    CHECK(poulsback_reg_zls_bytes(0x00057f00, 640, 480) == 3932160ULL); /* wider pitch: 2048 */
    CHECK(poulsback_reg_zls_bytes(0x000f2700, 640, 480) == 1228800ULL); /* format 3: 4 bytes */
    CHECK(poulsback_reg_zls_bytes(0x0005ff00, 2048, 2048) == 33554432ULL); /* the largest */
    CHECK(poulsback_reg_zls_bytes(0, 1, 1) == 4096ULL);                    /* 32 x 32 x 4 */
    /* One sample per pixel (single_sample_controls; the TE screen words are refused
     * above), so an extent twice the frame wide is a 1x pitch, not 4x the plane. */
    CHECK(poulsback_reg_zls_bytes(0x00051f00, 256, 256) == 524288ULL); /* 512 x 256 x 4 */

    printf("regtable: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
