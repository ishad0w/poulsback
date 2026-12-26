// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_vlc.h"
#include "msvdx_vlc_vc1.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        assert(x);                                                                                 \
        ++checks;                                                                                  \
    } while (0)

/* A host model of the VEC's decode. bits_msb holds the first bit at bit 31. */
static bool sim_decode(const uint16_t *ram, uint16_t ram_words, const struct msvdx_vlc_slot *slot,
                       uint32_t bits_msb, uint8_t avail_bits, uint16_t *symbol_out,
                       uint8_t *consumed_out)
{
    uint32_t addr, op, w, consumed = 0, guard;
    if (!ram || !slot || !symbol_out || !consumed_out || avail_bits > 32u || slot->init_op > 2u ||
        slot->init_width > 7u)
        return false;
    addr = slot->addr;
    op = slot->init_op;
    w = slot->init_width;
    for (guard = 0; guard < 32u; ++guard) {
        uint32_t idx = 0, step_bits = 0, entry_addr, entry, eop, ew, eval;
        if (op == MSVDX_VLC_OP_DIRECT) {
            uint32_t n = w + 1u;
            uint32_t shift_rem = avail_bits > consumed ? avail_bits - consumed : 0u;
            if (!shift_rem)
                return false;
            step_bits = n;
            idx = (bits_msb << consumed) >> (32u - n);
        } else {
            uint32_t lead = (op == MSVDX_VLC_OP_CL1) ? 1u : 0u;
            uint32_t k;
            for (k = 0; k <= w; ++k) {
                uint32_t bit;
                if (consumed + k >= avail_bits)
                    return false;
                bit = (bits_msb >> (31u - (consumed + k))) & 1u;
                if (bit != lead)
                    break;
            }
            idx = k;
            step_bits = (k <= w) ? (k + 1u) : (w + 1u);
        }
        entry_addr = addr + idx;
        if (entry_addr >= ram_words)
            return false;
        entry = ram[entry_addr];
        eop = (entry >> 12) & 7u;
        ew = (entry >> 9) & 7u;
        eval = entry & 0x1ffu;
        if (eop <= MSVDX_VLC_OP_CL0) {
            if (consumed + step_bits > avail_bits)
                return false;
            consumed += step_bits;
            addr = entry_addr + eval;
            op = eop;
            w = ew;
        } else if (eop == MSVDX_VLC_OP_SYMBOL) {
            uint32_t used = ew + 1u;
            if (consumed + used > avail_bits)
                return false;
            *symbol_out = (uint16_t)eval;
            *consumed_out = (uint8_t)(consumed + used);
            return true;
        } else if (eop == MSVDX_VLC_OP_PACK_EVEN || eop == MSVDX_VLC_OP_PACK_ODD ||
                   eop == MSVDX_VLC_OP_PACK_EVEN_HI) {
            uint32_t extra = ew + 1u, suffix, base;
            if (consumed + step_bits + extra > avail_bits)
                return false;
            consumed += step_bits;
            suffix = (bits_msb << consumed) >> (32u - extra);
            consumed += extra;
            if (eop == MSVDX_VLC_OP_PACK_EVEN_HI)
                base = 0x400u + (eval << 1);
            else
                base = (eval << 1) + (eop == MSVDX_VLC_OP_PACK_ODD ? 1u : 0u);
            *symbol_out = (uint16_t)(base + suffix);
            *consumed_out = (uint8_t)consumed;
            return true;
        } else {
            return false;
        }
    }
    return false;
}

static void verify_hw_limits(const struct msvdx_vlc_table_set *ts)
{
    uint16_t i;
    CHECK(ts->word_count > 0u && ts->word_count <= MSVDX_VLC_RAM_MAX_WORDS);
    for (i = 0; i < ts->slot_count; ++i) {
        uint8_t op = ts->slots[i].init_op;
        uint8_t w = ts->slots[i].init_width;
        CHECK(op <= MSVDX_VLC_OP_CL0);
        if (op == MSVDX_VLC_OP_DIRECT)
            CHECK(w <= 3u);
        else
            CHECK(w >= 1u && w <= 5u);
    }
    for (i = 0; i < ts->word_count; ++i) {
        uint8_t op = (uint8_t)((ts->ram[i] >> 12) & 7u);
        uint8_t w = (uint8_t)((ts->ram[i] >> 9) & 7u);
        if (op == MSVDX_VLC_OP_DIRECT)
            CHECK(w <= 3u);
        else if (op == MSVDX_VLC_OP_CL1 || op == MSVDX_VLC_OP_CL0)
            CHECK(w >= 1u && w <= 5u);
        else if (op == MSVDX_VLC_OP_SYMBOL)
            CHECK(w <= 5u);
        else if (op >= MSVDX_VLC_OP_PACK_EVEN)
            CHECK(w <= 2u);
    }
}

static void verify_code(const struct msvdx_vlc_table_set *ts, uint8_t slot_idx, uint32_t code,
                        uint8_t len, uint16_t expected_sym)
{
    uint16_t sym = 0xffffu;
    uint8_t consumed = 0;
    /* Left-justify codeword into MSB of a 32-bit word with trailing 1/0 guards. */
    uint32_t msb0 = code << (32u - len);
    uint32_t msb1 = msb0 | ((len < 32u) ? ((UINT32_C(1) << (32u - len)) - 1u) : 0u);
    CHECK(sim_decode(ts->ram, ts->word_count, &ts->slots[slot_idx], msb0, 32u, &sym, &consumed));
    CHECK(sym == expected_sym && consumed == len);
    CHECK(sim_decode(ts->ram, ts->word_count, &ts->slots[slot_idx], msb1, 32u, &sym, &consumed));
    CHECK(sym == expected_sym && consumed == len);
}

static void test_compiler_refusals(void)
{
    uint16_t ram[64];
    uint16_t used = 0;
    struct msvdx_vlc_slot slot;
    /* Prefix conflict: "0" and "01" cannot coexist. */
    static const struct msvdx_vlc_code prefix_bad[2] = {{0x0u, 1, 1}, {0x1u, 2, 2}};
    /* Duplicate codeword. */
    static const struct msvdx_vlc_code dup_bad[2] = {{0x2u, 2, 1}, {0x2u, 2, 3}};
    /* Unpackable standalone symbol >= 512. */
    static const struct msvdx_vlc_code hi_bad[2] = {{0x0u, 1, 700}, {0x1u, 1, 3}};
    /* Valid small table using odd packed range (op=6) + direct symbol (op=4). */
    static const struct msvdx_vlc_code good_small[4] = {
        {0x0u, 2, 1}, {0x1u, 2, 2}, {0x2u, 2, 7}, {0x3u, 2, 8}};

    CHECK(!msvdx_vlc_compile_table(prefix_bad, 2, ram, 64, &used, &slot));
    CHECK(!msvdx_vlc_compile_table(dup_bad, 2, ram, 64, &used, &slot));
    CHECK(!msvdx_vlc_compile_table(hi_bad, 2, ram, 64, &used, &slot));
    CHECK(!msvdx_vlc_compile_table(good_small, 4, ram, 1, &used, &slot)); /* RAM overflow */
    CHECK(used == 0u);

    CHECK(msvdx_vlc_compile_table(good_small, 4, ram, 64, &used, &slot));
    CHECK(used > 0u && used <= 64u);
    {
        struct msvdx_vlc_regs regs;
        CHECK(msvdx_vlc_pack_regs(&slot, 1u, &regs));
        CHECK(regs.addr_count == 1u && regs.width_count == 1u && regs.opcode_count == 1u);
        CHECK((regs.addr[0] & 0x7ffu) == slot.addr);
        CHECK(!msvdx_vlc_pack_regs(&slot, 0u, &regs));
    }
    {
        unsigned i;
        for (i = 0; i < 4u; ++i) {
            uint16_t sym = 0;
            uint8_t len = 0;
            uint32_t msb = good_small[i].bits << (32u - good_small[i].len);
            CHECK(sim_decode(ram, used, &slot, msb, 32u, &sym, &len));
            CHECK(sym == good_small[i].symbol && len == good_small[i].len);
        }
    }
}

static void test_mpeg2_full_roundtrip(void)
{
    struct msvdx_vlc_table_set ts;
    uint16_t sym = 0;
    uint8_t consumed = 0;

    CHECK(msvdx_vlc_build_mpeg2(&ts));
    verify_hw_limits(&ts);
    CHECK(ts.slot_count == 7u);
    CHECK(ts.word_count > 0u && ts.word_count <= MSVDX_VLC_RAM_MAX_WORDS);
    CHECK(ts.regs.addr_count == 4u && ts.regs.width_count == 1u && ts.regs.opcode_count == 1u);

    /* Slot 0: ISO 13818-2 Table B.12 (Luma DC size 0..11). */
    verify_code(&ts, 0, 0x4u, 3, 0);
    verify_code(&ts, 0, 0x0u, 2, 1);
    verify_code(&ts, 0, 0x1u, 2, 2);
    verify_code(&ts, 0, 0x5u, 3, 3);
    verify_code(&ts, 0, 0x6u, 3, 4);
    verify_code(&ts, 0, 0x0eu, 4, 5);
    verify_code(&ts, 0, 0x1eu, 5, 6);
    verify_code(&ts, 0, 0x3eu, 6, 7);
    verify_code(&ts, 0, 0x7eu, 7, 8);
    verify_code(&ts, 0, 0xfeu, 8, 9);
    verify_code(&ts, 0, 0x1feu, 9, 10);
    verify_code(&ts, 0, 0x1ffu, 9, 11);

    /* Slot 1: ISO 13818-2 Table B.13 (Chroma DC size 0..11). */
    verify_code(&ts, 1, 0x0u, 2, 0);
    verify_code(&ts, 1, 0x1u, 2, 1);
    verify_code(&ts, 1, 0x2u, 2, 2);
    verify_code(&ts, 1, 0x6u, 3, 3);
    verify_code(&ts, 1, 0x3feu, 10, 10);
    verify_code(&ts, 1, 0x3ffu, 10, 11);

    /* Slot 2 & 3: ISO 13818-2 Table B.14 First vs Next (including 10-bit symbols >= 512). */
    verify_code(&ts, 2, 0x2u, 2, 0x1fcu);     /* 10 -> r=0,l=+1 */
    verify_code(&ts, 2, 0x3u, 2, 0x1fdu);     /* 11 -> r=0,l=-1 */
    verify_code(&ts, 2, 0x0au, 5, 0x2dcu);    /* 01010 -> r=2,l=+1 (732 >= 512) */
    verify_code(&ts, 2, 0x0bu, 5, 0x2ddu);    /* 01011 -> r=2,l=-1 (733 >= 512) */
    verify_code(&ts, 2, 0x01u, 6, 0x0ffu);    /* ESCAPE */
    verify_code(&ts, 3, 0x2u, 2, 0x0feu);     /* EOB */
    verify_code(&ts, 3, 0x6u, 3, 0x1fcu);     /* 110 -> r=0,l=+1 */
    verify_code(&ts, 3, 0x7u, 3, 0x1fdu);     /* 111 -> r=0,l=-1 */
    verify_code(&ts, 3, 0x0036u, 17, 0x380u); /* 00000000000110110 -> r=31,l=+1 */

    /* Slot 4: ISO 13818-2 Table B.15 Intra AC (EOB 0110; entries shared with B.14). */
    verify_code(&ts, 4, 0x06u, 4, 0x0feu);    /* B.15 EOB */
    verify_code(&ts, 4, 0x04u, 3, 0x1fcu);    /* 100 -> r=0,l=+1 */
    verify_code(&ts, 4, 0x0022u, 14, 0x36cu); /* 00000000100010 -> r=9,l=+2 */
    verify_code(&ts, 4, 0x0023u, 14, 0x36du); /* 00000000100011 -> r=9,l=-2 */
    verify_code(&ts, 4, 0x003eu, 13, 0x39cu); /* 0000000111110 -> r=17,l=+1 */
    verify_code(&ts, 4, 0x003fu, 13, 0x39du); /* 0000000111111 -> r=17,l=-1 */
    verify_code(&ts, 4, 0x003eu, 17, 0x388u); /* 00000000000111110 -> r=27,l=+1 */
    verify_code(&ts, 4, 0x003fu, 17, 0x389u); /* 00000000000111111 -> r=27,l=-1 */
    /* 0000 0001 0100 is no B.15 code; r=7,l=3 has no code in B.14 or B.15. */
    CHECK(!sim_decode(ts.ram, ts.word_count, &ts.slots[4], UINT32_C(0x0028) << 19, 32u, &sym,
                      &consumed));
    CHECK(!sim_decode(ts.ram, ts.word_count, &ts.slots[4], (UINT32_C(0x0029) << 19) | 0x7ffffu, 32u,
                      &sym, &consumed));

    /* Slot 5: Table B.1 MBAI (1..33 + escape 0xE2 + invalid prefix rejection). */
    verify_code(&ts, 5, 0x1u, 1, 30u);
    verify_code(&ts, 5, 0x18u, 11, 62u);
    verify_code(&ts, 5, 0x08u, 11, 0x0e2u); /* escape */
    CHECK(!sim_decode(ts.ram, ts.word_count, &ts.slots[5], 0u, 32u, &sym, &consumed));

    /* Slot 6: Table B.10 Motion Code (0, +-1..+-16). */
    verify_code(&ts, 6, 0x1u, 1, 62u);
    verify_code(&ts, 6, 0x2u, 3, 60u);
    verify_code(&ts, 6, 0x3u, 3, 61u);
    verify_code(&ts, 6, 0x18u, 11, 30u);
    verify_code(&ts, 6, 0x19u, 11, 31u);
}

static void test_h264_full_roundtrip(void)
{
    struct msvdx_vlc_table_set ts;
    uint16_t sym = 0;
    uint8_t consumed = 0;

    CHECK(msvdx_vlc_build_h264(&ts));
    verify_hw_limits(&ts);
    CHECK(ts.slot_count == 31u);
    CHECK(ts.word_count > 0u && ts.word_count <= 1024u);
    CHECK(ts.regs.addr_count == 16u && ts.regs.width_count == 4u && ts.regs.opcode_count == 2u);

    /* Slots 0..3: ITU-T H.264 Table 9-5 coeff_token 4x4 (sym = (TC << 2) | T1). */
    verify_code(&ts, 0, 0x1u, 1, 0u);   /* nC=0..1: (0,0) */
    verify_code(&ts, 0, 0x1u, 2, 5u);   /* (1,1) */
    verify_code(&ts, 0, 0x4u, 16, 64u); /* (16,0) */
    verify_code(&ts, 0, 0x8u, 16, 67u); /* (16,3) */
    verify_code(&ts, 1, 0x3u, 2, 0u);   /* nC=2..3: (0,0) */
    verify_code(&ts, 1, 0x2u, 2, 5u);   /* (1,1) */
    verify_code(&ts, 1, 0x7u, 14, 64u); /* (16,0) */
    verify_code(&ts, 1, 0x4u, 14, 67u); /* (16,3) */
    verify_code(&ts, 2, 0xfu, 4, 0u);   /* nC=4..7: (0,0) */
    verify_code(&ts, 2, 0x1u, 10, 64u); /* (16,0) */
    verify_code(&ts, 2, 0x2u, 10, 67u); /* (16,3) */
    verify_code(&ts, 3, 0x3u, 6, 0u);   /* nC>=8: (0,0) */
    verify_code(&ts, 3, 0x0u, 6, 4u);   /* (1,0) */
    verify_code(&ts, 3, 0x3fu, 6, 67u); /* (16,3) */
    /* Unused fixed-length 6-bit code 000010 must fail decode. */
    CHECK(!sim_decode(ts.ram, ts.word_count, &ts.slots[3], 0x2u << 26, 32u, &sym, &consumed));

    /* Slots 4..5: Table 9-5 Chroma DC 2x2 and 2x4. */
    verify_code(&ts, 4, 0x1u, 2, 0u);
    verify_code(&ts, 4, 0x1u, 1, 5u);
    verify_code(&ts, 4, 0x0u, 7, 19u);
    verify_code(&ts, 5, 0x1u, 1, 0u);
    verify_code(&ts, 5, 0x1u, 6, 19u);
    verify_code(&ts, 5, 0x4u, 11, 35u);

    /* Slots 6..20: Tables 9-7 & 9-8 total_zeros 4x4 (TC=1..15). */
    verify_code(&ts, 6, 0x1u, 1, 0u);
    verify_code(&ts, 6, 0x1u, 9, 15u);
    verify_code(&ts, 9, 0x1u, 5, 11u);
    verify_code(&ts, 9, 0x0u, 5, 12u);
    verify_code(&ts, 10, 0x1u, 4, 10u);
    verify_code(&ts, 10, 0x0u, 5, 11u);
    verify_code(&ts, 20, 0x0u, 1, 0u);
    verify_code(&ts, 20, 0x1u, 1, 1u);

    /* Slots 21..23: Table 9-9a total_zeros Chroma DC 2x2. */
    verify_code(&ts, 21, 0x1u, 1, 0u);
    verify_code(&ts, 21, 0x0u, 3, 3u);
    verify_code(&ts, 23, 0x1u, 1, 0u);
    verify_code(&ts, 23, 0x0u, 1, 1u);

    /* Slots 24..30: Table 9-10 run_before (zerosLeft=1..6 and >=7). */
    verify_code(&ts, 24, 0x1u, 1, 0u);
    verify_code(&ts, 24, 0x0u, 1, 1u);
    verify_code(&ts, 29, 0x3u, 2, 0u);
    verify_code(&ts, 29, 0x4u, 3, 6u);
    verify_code(&ts, 30, 0x7u, 3, 0u);
    verify_code(&ts, 30, 0x1u, 4, 7u);
    verify_code(&ts, 30, 0x1u, 11, 14u);
}

static void test_mpeg4_full_roundtrip(void)
{
    struct msvdx_vlc_table_set ts;
    uint16_t sym = 0;
    uint8_t consumed = 0;

    CHECK(msvdx_vlc_build_mpeg4(&ts));
    verify_hw_limits(&ts);
    CHECK(ts.slot_count == 17u && ts.word_count == 439u);
    CHECK(ts.regs.addr_count == 9u && ts.regs.width_count == 2u && ts.regs.opcode_count == 2u);

    /* Slots 0..1: MCBPC I-VOP & P-VOP (Tables B-6, B-7). */
    verify_code(&ts, 0, 0x1u, 1, 0x0cu);
    verify_code(&ts, 0, 0x1u, 9, 0x24u);
    verify_code(&ts, 1, 0x1u, 1, 0x00u);
    verify_code(&ts, 1, 0x1u, 9, 0x24u);

    /* Slots 2..3: CBPY Intra & Inter (Table B-8). */
    verify_code(&ts, 2, 0x3u, 2, 15u);
    verify_code(&ts, 3, 0x3u, 2, 0u);
    verify_code(&ts, 2, 0x2u, 6, 6u);
    verify_code(&ts, 3, 0x2u, 6, 9u);

    /* Slots 4..6: MODB, MBTYPE B, DBQUANT. */
    verify_code(&ts, 4, 0x1u, 1, 0u);
    verify_code(&ts, 5, 0x1u, 4, 3u);
    verify_code(&ts, 6, 0x2u, 2, 4u);

    /* Slot 7: MVD Table B-12. */
    verify_code(&ts, 7, 0x1u, 1, 0u);
    verify_code(&ts, 7, 0x2u, 3, 2u);
    verify_code(&ts, 7, 0x3u, 3, 3u);
    verify_code(&ts, 7, 0x5u, 13, 65u);

    /* Slots 8..9: DC size luma & chroma (Tables B-13, B-14). */
    verify_code(&ts, 8, 0x3u, 3, 0u);
    verify_code(&ts, 8, 0x1u, 11, 12u);
    verify_code(&ts, 9, 0x3u, 2, 0u);
    verify_code(&ts, 9, 0x1u, 12, 12u);

    /* Slots 10..11: TCOEF Intra & Inter (Tables B-16, B-17) incl. 11-bit LAST=1 (OP_PACK_EVEN_HI). */
    verify_code(&ts, 10, 0x4u, 3, 0x1fcu);
    verify_code(&ts, 10, 0x5u, 3, 0x1fdu);
    verify_code(&ts, 10, 0xfu, 5, 0x5fdu);
    verify_code(&ts, 10, 0x3u, 7, 0x0ffu);
    verify_code(&ts, 11, 0x4u, 3, 0x1fcu);
    verify_code(&ts, 11, 0xeu, 5, 0x5fcu);
    verify_code(&ts, 11, 0xbeu, 13, 0x72eu); /* last=1, run=40, level=1, sign=0 */
    verify_code(&ts, 11, 0x3u, 7, 0x0ffu);

    /* Slots 12..13: a refused stream's reversible tables repeat slots 10 and 11. */
    for (uint32_t i = 12u; i < 14u; ++i)
        CHECK(ts.slots[i].addr == ts.slots[i - 2u].addr &&
              ts.slots[i].init_op == ts.slots[i - 2u].init_op &&
              ts.slots[i].init_width == ts.slots[i - 2u].init_width);

    /* Slots 14..16: DMV unary & helper codes. */
    verify_code(&ts, 14, 0x0u, 1, 0u);
    verify_code(&ts, 14, 0x3ffffu, 18, 35u);
    verify_code(&ts, 15, 0x0u, 2, 2u);
    verify_code(&ts, 15, 0x1ffffu, 17, 35u);
    verify_code(&ts, 16, 0x3u, 2, 4u);
    CHECK(!sim_decode(ts.ram, ts.word_count, &ts.slots[0], 0u, 32u, &sym, &consumed));
}

/* VC-1: every codeword of every codebook decodes from its library copy, the
 * entries stay inside the hardware opcode and width limits, and the largest
 * table selection of any picture fits the VLC RAM. */
static struct msvdx_vc1_vlc_lib vc1_lib;

static uint16_t vc1_plan_words(const struct msvdx_vc1_vlc_pic *pic, bool *ok)
{
    uint8_t cb[MSVDX_VC1_VLC_SLOTS];
    struct msvdx_vc1_vlc_plan plan;
    *ok = msvdx_vlc_vc1_select(pic, cb);
    if (!*ok)
        return 0u;
    CHECK(msvdx_vlc_vc1_plan(&vc1_lib, cb, &plan));
    CHECK(plan.copy_count >= 1u && plan.copy_count <= MSVDX_VC1_VLC_SLOTS);
    CHECK(plan.regs.addr_count == 6u && plan.regs.width_count == 2u &&
          plan.regs.opcode_count == 1u);
    return plan.ram_words;
}

/* Raises one table index to the value with the largest layout; each index
 * selects the codebook of its own slot, so the per-index maxima add up. */
static void vc1_widen(struct msvdx_vc1_vlc_pic *pic, uint8_t *field)
{
    uint8_t best = 0u, v;
    uint16_t best_words = 0u;
    for (v = 0u; v < 8u; ++v) {
        bool ok;
        uint16_t w;
        *field = v;
        w = vc1_plan_words(pic, &ok);
        if (ok && w > best_words) {
            best_words = w;
            best = v;
        }
    }
    *field = best;
}

static void test_vc1_library(void)
{
    unsigned i, j;
    CHECK(msvdx_vlc_vc1_build(&vc1_lib));
    CHECK(vc1_lib.word_count > 0u && vc1_lib.word_count <= MSVDX_VC1_VLC_LIB_WORDS);
    for (i = 0; i < MSVDX_VC1_CB_COUNT; ++i) {
        const struct msvdx_vc1_span *cb = &msvdx_vc1_codebooks[i];
        const struct msvdx_vc1_vlc_entry *e = &vc1_lib.table[i];
        struct msvdx_vlc_table_set ts;
        memset(&ts, 0, sizeof(ts));
        CHECK(e->words > 0u && e->words <= MSVDX_VLC_RAM_MAX_WORDS);
        CHECK((uint32_t)e->start + e->words <= vc1_lib.word_count);
        memcpy(ts.ram, &vc1_lib.words[e->start], (size_t)e->words * sizeof(ts.ram[0]));
        ts.word_count = e->words;
        ts.slots[0] = (struct msvdx_vlc_slot){0u, e->init_op, e->init_width};
        ts.slot_count = 1u;
        verify_hw_limits(&ts);
        for (j = 0; j < cb->count; ++j) {
            const struct msvdx_vlc_code *c = &msvdx_vc1_codes[cb->first + j];
            verify_code(&ts, 0u, c->bits, c->len, c->symbol);
        }
    }
}

static void test_vc1_selection(void)
{
    static const uint8_t fcms[3] = {0u, 2u, 3u};
    static const uint8_t pquants[3] = {1u, 5u, 13u};
    struct msvdx_vc1_vlc_pic pic;
    uint8_t cb[MSVDX_VC1_VLC_SLOTS];
    uint16_t worst = 0u;
    unsigned ptype, f, q, flags, ac, ac2;

    /* Table indices beyond what the picture's syntax can code are refused. */
    memset(&pic, 0, sizeof(pic));
    pic.ptype = 1u;
    CHECK(msvdx_vlc_vc1_select(&pic, cb));
    CHECK(cb[MSVDX_VC1_SLOT_CBPCY] == MSVDX_VC1_CB_CBPCY_P0);
    CHECK(cb[MSVDX_VC1_SLOT_MV] == MSVDX_VC1_CB_MV_PROG0);
    CHECK(cb[MSVDX_VC1_SLOT_MBMODE] == MSVDX_VC1_CB_CBPCY_P0); /* unused slot */
    CHECK(cb[MSVDX_VC1_SLOT_AC_INTRA] == MSVDX_VC1_CB_AC_HIGH_RATE_INTRA);
    CHECK(cb[MSVDX_VC1_SLOT_AC_INTER] == MSVDX_VC1_CB_AC_HIGH_RATE_INTER);
    CHECK(cb[MSVDX_VC1_SLOT_TTMB] == MSVDX_VC1_CB_TTMB_HIGH);
    pic.cbptab = 4u;
    CHECK(!msvdx_vlc_vc1_select(&pic, cb));
    pic.cbptab = 0u;
    pic.mvtab = 4u;
    CHECK(!msvdx_vlc_vc1_select(&pic, cb));
    pic.mvtab = 0u;
    pic.acfrm = 3u;
    CHECK(!msvdx_vlc_vc1_select(&pic, cb));
    pic.acfrm = 0u;
    pic.fcm = 1u;
    CHECK(!msvdx_vlc_vc1_select(&pic, cb));
    pic.fcm = 2u;
    pic.mbmodetab = 4u;
    CHECK(!msvdx_vlc_vc1_select(&pic, cb));
    pic.fcm = 3u;
    CHECK(msvdx_vlc_vc1_select(&pic, cb));
    pic.ptype = 4u;
    CHECK(!msvdx_vlc_vc1_select(&pic, cb));

    /* I pictures: the Y AC set follows TRANSACFRM2; PQINDEX > 8 swaps the
     * high rate set for the low motion set. */
    memset(&pic, 0, sizeof(pic));
    pic.acfrm2 = 1u;
    pic.pqindex_gt8 = true;
    CHECK(msvdx_vlc_vc1_select(&pic, cb));
    CHECK(cb[MSVDX_VC1_SLOT_AC_INTRA] == MSVDX_VC1_CB_AC_HIGH_MOTION_INTRA);
    CHECK(cb[MSVDX_VC1_SLOT_AC_INTER] == MSVDX_VC1_CB_AC_LOW_MOTION_INTER);
    CHECK(cb[MSVDX_VC1_SLOT_MV] == MSVDX_VC1_CB_CBPCY_I);

    /* Largest layout of every picture shape. */
    for (ptype = 0; ptype < 4u; ++ptype)
        for (f = 0; f < 3u; ++f)
            for (q = 0; q < 3u; ++q)
                for (flags = 0; flags < 32u; ++flags)
                    for (ac = 0; ac < 3u; ++ac)
                        for (ac2 = 0; ac2 < 3u; ++ac2) {
                            bool ok;
                            uint16_t w;
                            memset(&pic, 0, sizeof(pic));
                            pic.ptype = (uint8_t)ptype;
                            pic.fcm = fcms[f];
                            pic.pquant = pquants[q];
                            pic.pqindex_gt8 = (flags & 1u) != 0u;
                            pic.dctab = (flags & 2u) != 0u;
                            pic.mixed_mv = (flags & 4u) != 0u;
                            pic.four_mv_switch = (flags & 8u) != 0u;
                            pic.two_ref = (flags & 16u) != 0u;
                            pic.acfrm = (uint8_t)ac;
                            pic.acfrm2 = (uint8_t)ac2;
                            vc1_widen(&pic, &pic.cbptab);
                            vc1_widen(&pic, &pic.mvtab);
                            vc1_widen(&pic, &pic.mbmodetab);
                            vc1_widen(&pic, &pic.mvbp4tab);
                            vc1_widen(&pic, &pic.mvbp2tab);
                            w = vc1_plan_words(&pic, &ok);
                            CHECK(ok && w <= MSVDX_VLC_RAM_MAX_WORDS);
                            if (w > worst)
                                worst = w;
                        }
    printf("msvdx_vlc: VC-1 library %u words, largest picture layout %u of %u words\n",
           (unsigned)vc1_lib.word_count, (unsigned)worst, MSVDX_VLC_RAM_MAX_WORDS);
}

int main(void)
{
    test_compiler_refusals();
    test_mpeg2_full_roundtrip();
    test_h264_full_roundtrip();
    test_mpeg4_full_roundtrip();
    test_vc1_library();
    test_vc1_selection();
    printf("PASS msvdx_vlc: %u checks (VEC VLC compiler + MPEG-2/H.264/MPEG-4/VC-1 sim)\n", checks);
    return 0;
}
