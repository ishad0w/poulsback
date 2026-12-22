// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_firmware.h"
#include "../../kernel/video/poulsback_msvdx_fw_image.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        assert(x);                                                                                 \
        ++checks;                                                                                  \
    } while (0)
static uint8_t blob[16u + 2u * MSVDX_FW_MAX_REGION_BYTES + 1u];
static void put(uint8_t *p, uint32_t x)
{
    unsigned i;
    for (i = 0; i < 4; ++i)
        p[i] = (uint8_t)(x >> (i * 8u));
}
static size_t make(uint32_t text, uint32_t data, uint32_t offset)
{
    size_t i, n = 16u + (size_t)(text + data) * 4u;
    memset(blob, 0, sizeof(blob));
    put(blob, MSVDX_OURS_FW_VER);
    put(blob + 4, text);
    put(blob + 8, data);
    put(blob + 12, MSVDX_FW_DATA_BASE + offset);
    for (i = 16; i < n; ++i)
        blob[i] = (uint8_t)(i * 71u + 3u);
    return n;
}
static void plans(void)
{
    uint32_t bank;
    for (bank = 4; bank <= 4096; bank *= 2u) {
        struct msvdx_fw_geometry g = {bank, bank * 8u, bank * 8u};
        uint32_t t, d, offset;
        for (t = 1; t <= 17 && t * 4u <= g.code_bytes; ++t)
            for (d = 1; d <= 9 && d * 4u <= g.data_bytes; ++d)
                for (offset = 0; offset + d * 4u <= g.data_bytes && offset <= 36; offset += 4u) {
                    struct msvdx_fw_plan p;
                    unsigned char occupied[2][MSVDX_FW_MAX_REGION_BYTES / 4u] = {{0}};
                    size_t n = make(t, d, offset), source = 16;
                    uint32_t i, j, totals[2] = {0, 0};
                    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_OK);
                    CHECK(p.count && p.count <= MSVDX_FW_MAX_CHUNKS);
                    for (i = 0; i < p.count; ++i) {
                        const struct msvdx_fw_chunk *c = &p.chunks[i];
                        CHECK(c->space == MSVDX_FW_CODE || c->space == MSVDX_FW_DATA);
                        CHECK(c->source_offset == source);
                        CHECK(c->region_byte_offset == c->word_address * 4u);
                        CHECK(c->words);
                        for (j = 0; j < c->words; ++j) {
                            uint32_t address = c->region_byte_offset + 4u * j;
                            uint32_t id = c->space == MSVDX_FW_CODE ? 0x10u : 0x18u;
                            /* Independent per-word bank/coverage oracle. */
                            while (address >= bank) {
                                address -= bank;
                                ++id;
                            }
                            CHECK(id == c->bank);
                            CHECK(!occupied[c->space][c->word_address + j]);
                            occupied[c->space][c->word_address + j] = 1;
                            ++totals[c->space];
                        }
                        source += (size_t)c->words * 4u;
                    }
                    CHECK(source == n && totals[0] == t && totals[1] == d);
                    for (j = 0; j < g.code_bytes / 4u; ++j)
                        CHECK(occupied[0][j] == (j < t));
                    for (j = 0; j < g.data_bytes / 4u; ++j)
                        CHECK(occupied[1][j] == (j >= offset / 4u && j < offset / 4u + d));
                }
    }
}
static void invalid(void)
{
    struct msvdx_fw_view v, before;
    struct msvdx_fw_plan p, saved;
    struct msvdx_fw_geometry g = {4096, 32768, 32768};
    size_t n = make(4, 3, 8), i;
    memset(&v, 0xa5, sizeof(v));
    before = v;
    memset(&p, 0xa5, sizeof(p));
    saved = p;
    CHECK(msvdx_fw_parse_ours(NULL, n, &v) == MSVDX_FW_ARGUMENT);
    CHECK(msvdx_fw_parse_ours(blob, n, NULL) == MSVDX_FW_ARGUMENT);
    for (i = 0; i <= n + 1; ++i)
        if (i != n) {
            CHECK(msvdx_fw_parse_ours(blob, i, &v) == MSVDX_FW_LENGTH);
            CHECK(!memcmp(&v, &before, sizeof(v)));
        }
    for (i = 0; i < 256; ++i) {
        put(blob, (uint32_t)i);
        CHECK(msvdx_fw_parse_ours(blob, n, &v) == MSVDX_FW_VERSION);
        CHECK(!memcmp(&v, &before, sizeof(v)));
    }
    put(blob, MSVDX_OURS_FW_VER + 1u);
    CHECK(msvdx_fw_parse_ours(blob, n, &v) == MSVDX_FW_VERSION);
    CHECK(!memcmp(&v, &before, sizeof(v)));
    n = make(1, 1, 0);
    put(blob + 4, UINT32_MAX);
    put(blob + 8, UINT32_MAX);
    CHECK(msvdx_fw_parse_ours(blob, n, &v) == MSVDX_FW_LENGTH);
    n = make(0, 1, 0);
    CHECK(msvdx_fw_parse_ours(blob, n, &v) == MSVDX_FW_RANGE);
    n = make(1, 1, 0);
    put(blob + 12, MSVDX_FW_DATA_BASE - 4u);
    CHECK(msvdx_fw_parse_ours(blob, n, &v) == MSVDX_FW_RANGE);
    put(blob + 12, MSVDX_FW_DATA_BASE + 1u);
    CHECK(msvdx_fw_parse_ours(blob, n, &v) == MSVDX_FW_RANGE);
    n = make(1, 1, MSVDX_FW_MAX_REGION_BYTES);
    CHECK(msvdx_fw_parse_ours(blob, n, &v) == MSVDX_FW_RANGE);
    n = make(8192, 1, 0);
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_OK);
    n = make(8193, 1, 0);
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_RANGE);
    p = saved;
    n = make(3, 1, 0);
    g.code_bytes = 8;
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_RANGE);
    CHECK(!memcmp(&p, &saved, sizeof(p)));
    g.code_bytes = 32768;
    g.bank_bytes = 3;
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_GEOMETRY);
    g.bank_bytes = 4;
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_GEOMETRY);
    CHECK(!memcmp(&p, &saved, sizeof(p)));
    {
        union {
            struct msvdx_fw_plan plan;
            uint8_t bytes[sizeof(struct msvdx_fw_plan)];
        } alias;
        memcpy(alias.bytes, blob, n);
        g.bank_bytes = 4096;
        CHECK(msvdx_fw_plan_ours(alias.bytes, n, &g, &alias.plan) == MSVDX_FW_ALIAS);
        CHECK(msvdx_fw_plan_ours(blob, n, &alias.plan.geometry, &alias.plan) == MSVDX_FW_ALIAS);
    }
    {
        uint8_t unaligned[64];
        n = make(2, 2, 0);
        memcpy(unaligned + 1, blob, n);
        CHECK(msvdx_fw_parse_ours(unaligned + 1, n, &v) == MSVDX_FW_OK);
        CHECK(v.text_words == 2 && v.data_offset == 24 && v.bytes == n);
    }
}
static void profile(void)
{
    const struct msvdx_fw_profile *plb = msvdx_fw_profile(MSVDX_FW_CHIP_POULSBO);
    const struct msvdx_fw_profile *lnc = msvdx_fw_profile(MSVDX_FW_CHIP_LINCROFT);

    CHECK(plb && lnc && plb == lnc && plb->comms_area_addr == 0x02fe0u);
    CHECK(msvdx_fw_profile((enum msvdx_fw_chip)2) == NULL);
}

static void resolve_rings(void)
{
    const struct msvdx_fw_profile *prof = msvdx_fw_profile(MSVDX_FW_CHIP_POULSBO);
    struct msvdx_fw_profile bad_prof = *prof;
    struct msvdx_fw_rings r, saved;

    memset(&r, 0xa5, sizeof(r));
    saved = r;

    /* Boot ring counts on core_id 0x0303807f (bit 10 == 0). */
    CHECK(msvdx_fw_resolve_rings(prof, 194u, 97u, &r) == MSVDX_FW_OK);
    CHECK(r.to_mtx_words == 194u && r.to_mtx_off == 0x2cc8u);
    CHECK(r.to_host_words == 97u && r.to_host_off == 0x2b44u);

    /* Alternate boot ring counts (core_id bit 10 == 1). */
    CHECK(msvdx_fw_resolve_rings(prof, 130u, 65u, &r) == MSVDX_FW_OK);
    CHECK(r.to_mtx_words == 130u && r.to_mtx_off == 0x2dc8u);
    CHECK(r.to_host_words == 65u && r.to_host_off == 0x2cc4u);

    /* Minimum and maximum legal ring counts stay strictly above 0x2440. */
    CHECK(msvdx_fw_resolve_rings(prof, 16u, 16u, &r) == MSVDX_FW_OK);
    CHECK(r.to_mtx_off == 0x2f90u && r.to_host_off == 0x2f50u);
    CHECK(msvdx_fw_resolve_rings(prof, 256u, 256u, &r) == MSVDX_FW_OK);
    CHECK(r.to_mtx_off == 0x2bd0u && r.to_host_off == 0x27d0u &&
          r.to_host_off >= MSVDX_FW_VLR_RING_FLOOR);

    /* Exact VLR ring-floor edge (to_host_off == 0x2440 passes; 0x243c fails). */
    bad_prof.comms_area_addr = 0x2550u; /* top = 0x2540; top - floor = 0x100 = 64 words */
    CHECK(msvdx_fw_resolve_rings(&bad_prof, 32u, 32u, &r) == MSVDX_FW_OK);
    CHECK(r.to_mtx_off == 0x24c0u && r.to_host_off == MSVDX_FW_VLR_RING_FLOOR);

    /* Error cases leave output untouched. */
    r = saved;
    CHECK(msvdx_fw_resolve_rings(NULL, 194u, 97u, &r) == MSVDX_FW_ARGUMENT);
    CHECK(msvdx_fw_resolve_rings(prof, 194u, 97u, NULL) == MSVDX_FW_ARGUMENT);
    {
        union {
            struct msvdx_fw_profile p;
            struct msvdx_fw_rings out;
        } alias;
        alias.p = *prof;
        CHECK(msvdx_fw_resolve_rings(&alias.p, 194u, 97u, &alias.out) == MSVDX_FW_ALIAS);
    }
    CHECK(msvdx_fw_resolve_rings(prof, 15u, 97u, &r) == MSVDX_FW_RANGE);
    CHECK(msvdx_fw_resolve_rings(prof, 194u, 15u, &r) == MSVDX_FW_RANGE);
    CHECK(msvdx_fw_resolve_rings(prof, 257u, 97u, &r) == MSVDX_FW_RANGE);
    CHECK(msvdx_fw_resolve_rings(prof, 194u, 257u, &r) == MSVDX_FW_RANGE);
    /* Packed (off<<16)|words registers from Android 944 are rejected. */
    CHECK(msvdx_fw_resolve_rings(prof, 0x058800c2u, 0x04040061u, &r) == MSVDX_FW_RANGE);
    /* comms_area_addr below minimum, above 0x2fe0 aligned, and unaligned in-range. */
    bad_prof.comms_area_addr = 0x2440u;
    CHECK(msvdx_fw_resolve_rings(&bad_prof, 194u, 97u, &r) == MSVDX_FW_RANGE);
    bad_prof.comms_area_addr = 0x2fe4u;
    CHECK(msvdx_fw_resolve_rings(&bad_prof, 194u, 97u, &r) == MSVDX_FW_RANGE);
    bad_prof.comms_area_addr = 0x2fd2u;
    CHECK(msvdx_fw_resolve_rings(&bad_prof, 194u, 97u, &r) == MSVDX_FW_RANGE);
    /* to_mtx alone exceeds floor; then to_mtx fits but to_host crosses floor by 4 B. */
    bad_prof.comms_area_addr = 0x2600u;
    CHECK(msvdx_fw_resolve_rings(&bad_prof, 194u, 97u, &r) == MSVDX_FW_RANGE);
    bad_prof.comms_area_addr = 0x2550u;
    CHECK(msvdx_fw_resolve_rings(&bad_prof, 32u, 33u, &r) == MSVDX_FW_RANGE);
    CHECK(!memcmp(&r, &saved, sizeof(r)));
}
/* No hash: any payload with a valid header plans; another version word is refused. */
static void ours(void)
{
    struct msvdx_fw_geometry g = {4096, 32768, 32768};
    struct msvdx_fw_plan p, saved;
    size_t n = make(5, 3, 8);
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_OK);
    blob[20] ^= 0xffu;
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_OK);
    memset(&p, 0xa5, sizeof(p));
    saved = p;
    put(blob, 0x0001u);
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_VERSION);
    put(blob, MSVDX_OURS_FW_VER);
    CHECK(msvdx_fw_plan_ours(NULL, n, &g, &p) == MSVDX_FW_ARGUMENT);
    CHECK(msvdx_fw_plan_ours(blob, n, NULL, &p) == MSVDX_FW_ARGUMENT);
    CHECK(msvdx_fw_plan_ours(blob, n - 1u, &g, &p) == MSVDX_FW_LENGTH);
    put(blob + 12, MSVDX_FW_DATA_BASE + 2u);
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_RANGE);
    put(blob + 12, MSVDX_FW_DATA_BASE + 8u);
    g.bank_bytes = 3;
    CHECK(msvdx_fw_plan_ours(blob, n, &g, &p) == MSVDX_FW_GEOMETRY);
    CHECK(!memcmp(&p, &saved, sizeof(p)));
}
/* The real built-in image (the generated header) plans at the banks the devices report. */
static void built_in(void)
{
    static uint8_t bytes[sizeof(poulsback_msvdx_fw_image)];
    struct msvdx_fw_view v;
    struct msvdx_fw_plan p;
    uint32_t bank;
    size_t i, n = sizeof(bytes);
    for (i = 0; i < n / 4u; ++i)
        put(bytes + 4u * i, poulsback_msvdx_fw_image[i]);
    CHECK(msvdx_fw_parse_ours(bytes, n, &v) == MSVDX_FW_OK);
    CHECK(v.bytes == n && v.data_location >= MSVDX_FW_DATA_BASE);
    CHECK(msvdx_fw_parse_ours(NULL, n, &v) == MSVDX_FW_ARGUMENT);
    for (bank = 2048; bank <= 8192; bank *= 2u) {
        uint32_t region =
            8u * bank < MSVDX_FW_MAX_REGION_BYTES ? 8u * bank : MSVDX_FW_MAX_REGION_BYTES;
        struct msvdx_fw_geometry g = {bank, region, region};
        CHECK(msvdx_fw_plan_ours(bytes, n, &g, &p) == MSVDX_FW_OK);
        CHECK(p.image.text_words == v.text_words && p.image.data_words == v.data_words);
    }
}
int main(void)
{
    plans();
    invalid();
    profile();
    resolve_rings();
    ours();
    built_in();
    printf("PASS firmware v2 CPU parser/bank plan: %u checks; no firmware execution\n", checks);
    return 0;
}
