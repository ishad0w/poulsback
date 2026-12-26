// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_vlc.h"
#include <string.h>

/* MPEG-4 Part 2 codebooks (ISO/IEC 14496-2). Slots:
 *   0  : Table B-6  MCBPC (I-VOP), sym = (mbtype << 2) | cbpc
 *   1  : Table B-7  MCBPC (P/S-VOP), sym = (mbtype << 2) | cbpc
 *   2  : Table B-8  CBPY (Intra), sym = cbpy (0..15)
 *   3  : Table B-8  CBPY (Inter), sym = cbpy ^ 15
 *   4  : Table B-10 MODB (B-VOP)
 *   5  : Table B-11 MBTYPE (B-VOP)
 *   6  : Table B-9  DBQUANT (B-VOP)
 *   7  : Table B-12 MVD (-32..+32), sym = 0 or (abs_mvd << 1) | sign
 *   8  : Table B-13 dct_dc_size_luminance (0..12)
 *   9  : Table B-14 dct_dc_size_chrominance (0..12)
 *   10 : Table B-16 TCOEF Intra (102 signed entries + ESCAPE)
 *   11 : Table B-17 TCOEF Inter (102 signed entries + ESCAPE)
 *   12 : reversible Intra TCOEF; the driver refuses such streams, so it repeats slot 10
 *   13 : reversible Inter TCOEF; it repeats slot 11
 *   14 : Table B-3  DMV code (0..35, unary prefix + sign)
 *   15 : Table B-3  DMV code non-zero (2..35)
 *   16 : B-VOP dquant/mode helper (0->1, 10->2, 11->4) */

struct iso_mpeg4_tcoef {
    uint16_t bits;
    uint8_t len;
    uint8_t last;
    uint8_t run;
    uint8_t level;
};

struct iso_mpeg4_bl {
    uint16_t bits;
    uint8_t len;
};

/* The VEC's 11-bit TCOEF symbol. */
static uint16_t mpeg4_tcoef_symbol(uint8_t last, uint8_t run, uint8_t level, uint8_t sign)
{
    uint16_t hi = last ? 0x400u : 0u;
    if (run <= 7u)
        return (uint16_t)(hi | (((7u - (unsigned)run) & 7u) << 6) |
                          (((31u - (unsigned)level) & 31u) << 1) | (unsigned)sign);
    return (uint16_t)(hi | 0x200u | (((3u - (unsigned)level) & 3u) << 7) |
                      (((63u - (unsigned)run) & 63u) << 1) | (unsigned)sign);
}

/* ISO/IEC 14496-2 Table B-6: MCBPC for I-VOPs. */
static const struct msvdx_vlc_code iso_b6_mcbpc_i[9] = {
    {0x1u, 1, 0x0cu}, {0x2u, 3, 0x0eu}, {0x3u, 3, 0x0fu}, {0x1u, 3, 0x0du}, {0x1u, 4, 0x10u},
    {0x2u, 6, 0x12u}, {0x3u, 6, 0x13u}, {0x1u, 6, 0x11u}, {0x1u, 9, 0x24u},
};

/* ISO/IEC 14496-2 Table B-7: MCBPC for P-VOPs / S(GMC)-VOPs. */
static const struct msvdx_vlc_code iso_b7_mcbpc_p[21] = {
    {0x1u, 1, 0x00u}, {0x2u, 3, 0x08u}, {0x3u, 3, 0x04u}, {0x2u, 4, 0x02u}, {0x3u, 4, 0x01u},
    {0x3u, 5, 0x0cu}, {0x5u, 6, 0x03u}, {0x4u, 6, 0x10u}, {0x4u, 7, 0x0au}, {0x5u, 7, 0x09u},
    {0x6u, 7, 0x06u}, {0x7u, 7, 0x05u}, {0x3u, 7, 0x0fu}, {0x5u, 8, 0x0bu}, {0x4u, 8, 0x0du},
    {0x1u, 9, 0x24u}, {0x2u, 9, 0x13u}, {0x3u, 9, 0x12u}, {0x4u, 9, 0x11u}, {0x5u, 9, 0x07u},
    {0x3u, 8, 0x0eu},
};

/* ISO/IEC 14496-2 Table B-8: CBPY (Intra symbols; Inter is sym ^ 15). */
static const struct msvdx_vlc_code iso_b8_cbpy[16] = {
    {0x2u, 6, 6u}, {0x3u, 6, 9u},  {0x2u, 5, 8u},  {0x3u, 5, 4u},  {0x4u, 5, 2u}, {0x5u, 5, 1u},
    {0x3u, 4, 0u}, {0x4u, 4, 12u}, {0x5u, 4, 10u}, {0x6u, 4, 14u}, {0x7u, 4, 5u}, {0x8u, 4, 13u},
    {0x9u, 4, 3u}, {0xau, 4, 11u}, {0xbu, 4, 7u},  {0x3u, 2, 15u},
};

/* ISO/IEC 14496-2 Tables B-10 (MODB), B-11 (MBTYPE B), B-9 (DBQUANT), and slot 16. */
static const struct msvdx_vlc_code iso_b10_modb[3] = {{0x1u, 1, 0u}, {0x1u, 2, 1u}, {0x0u, 2, 2u}};
static const struct msvdx_vlc_code iso_b11_mbtype_b[4] = {
    {0x1u, 1, 0u},
    {0x1u, 2, 1u},
    {0x1u, 3, 2u},
    {0x1u, 4, 3u},
};
static const struct msvdx_vlc_code iso_b9_dbquant[3] = {
    {0x0u, 1, 0u}, {0x2u, 2, 4u}, {0x3u, 2, 2u}};
static const struct msvdx_vlc_code iso_slot16_codes[3] = {
    {0x0u, 1, 1u},
    {0x2u, 2, 2u},
    {0x3u, 2, 4u},
};

/* ISO/IEC 14496-2 Table B-12: MVD magnitude 1..32 prefixes (trailing sign bit appended). */
static const struct iso_mpeg4_bl iso_b12_mvd[32] = {
    {0x1u, 2},  {0x1u, 3},  {0x1u, 4},  {0x3u, 6},   {0x5u, 7},   {0x4u, 7},  {0x3u, 7},
    {0xbu, 9},  {0xau, 9},  {0x9u, 9},  {0x11u, 10}, {0x10u, 10}, {0xfu, 10}, {0xeu, 10},
    {0xdu, 10}, {0xcu, 10}, {0xbu, 10}, {0xau, 10},  {0x9u, 10},  {0x8u, 10}, {0x7u, 10},
    {0x6u, 10}, {0x5u, 10}, {0x4u, 10}, {0x7u, 11},  {0x6u, 11},  {0x5u, 11}, {0x4u, 11},
    {0x3u, 11}, {0x2u, 11}, {0x3u, 12}, {0x2u, 12},
};

/* ISO/IEC 14496-2 Tables B-13 (luma) & B-14 (chroma) DCT DC differential sizes 0..12. */
static const struct msvdx_vlc_code iso_b13_dc_luma[13] = {
    {0x3u, 3, 0u},  {0x3u, 2, 1u},   {0x2u, 2, 2u},   {0x2u, 3, 3u}, {0x1u, 3, 4u},
    {0x1u, 4, 5u},  {0x1u, 5, 6u},   {0x1u, 6, 7u},   {0x1u, 7, 8u}, {0x1u, 8, 9u},
    {0x1u, 9, 10u}, {0x1u, 10, 11u}, {0x1u, 11, 12u},
};
static const struct msvdx_vlc_code iso_b14_dc_chroma[13] = {
    {0x3u, 2, 0u},   {0x2u, 2, 1u},   {0x1u, 2, 2u},   {0x1u, 3, 3u}, {0x1u, 4, 4u},
    {0x1u, 5, 5u},   {0x1u, 6, 6u},   {0x1u, 7, 7u},   {0x1u, 8, 8u}, {0x1u, 9, 9u},
    {0x1u, 10, 10u}, {0x1u, 11, 11u}, {0x1u, 12, 12u},
};

/* ISO/IEC 14496-2 Table B-16: Intra TCOEF (102 unsigned entries; sign bit appended). */
static const struct iso_mpeg4_tcoef iso_b16_intra[102] = {
    {0x2u, 2, 0, 0, 1},    {0x6u, 3, 0, 0, 2},    {0xfu, 4, 0, 0, 3},    {0xdu, 5, 0, 0, 4},
    {0xcu, 5, 0, 0, 5},    {0x15u, 6, 0, 0, 6},   {0x13u, 6, 0, 0, 7},   {0x12u, 6, 0, 0, 8},
    {0x17u, 7, 0, 0, 9},   {0x1fu, 8, 0, 0, 10},  {0x1eu, 8, 0, 0, 11},  {0x1du, 8, 0, 0, 12},
    {0x25u, 9, 0, 0, 13},  {0x24u, 9, 0, 0, 14},  {0x23u, 9, 0, 0, 15},  {0x21u, 9, 0, 0, 16},
    {0x21u, 10, 0, 0, 17}, {0x20u, 10, 0, 0, 18}, {0xfu, 10, 0, 0, 19},  {0xeu, 10, 0, 0, 20},
    {0x7u, 11, 0, 0, 21},  {0x6u, 11, 0, 0, 22},  {0x20u, 11, 0, 0, 23}, {0x21u, 11, 0, 0, 24},
    {0x50u, 12, 0, 0, 25}, {0x51u, 12, 0, 0, 26}, {0x52u, 12, 0, 0, 27}, {0xeu, 4, 0, 1, 1},
    {0x14u, 6, 0, 1, 2},   {0x16u, 7, 0, 1, 3},   {0x1cu, 8, 0, 1, 4},   {0x20u, 9, 0, 1, 5},
    {0x1fu, 9, 0, 1, 6},   {0xdu, 10, 0, 1, 7},   {0x22u, 11, 0, 1, 8},  {0x53u, 12, 0, 1, 9},
    {0x55u, 12, 0, 1, 10}, {0xbu, 5, 0, 2, 1},    {0x15u, 7, 0, 2, 2},   {0x1eu, 9, 0, 2, 3},
    {0xcu, 10, 0, 2, 4},   {0x56u, 12, 0, 2, 5},  {0x11u, 6, 0, 3, 1},   {0x1bu, 8, 0, 3, 2},
    {0x1du, 9, 0, 3, 3},   {0xbu, 10, 0, 3, 4},   {0x10u, 6, 0, 4, 1},   {0x22u, 9, 0, 4, 2},
    {0xau, 10, 0, 4, 3},   {0xdu, 6, 0, 5, 1},    {0x1cu, 9, 0, 5, 2},   {0x8u, 10, 0, 5, 3},
    {0x12u, 7, 0, 6, 1},   {0x1bu, 9, 0, 6, 2},   {0x54u, 12, 0, 6, 3},  {0x14u, 7, 0, 7, 1},
    {0x1au, 9, 0, 7, 2},   {0x57u, 12, 0, 7, 3},  {0x19u, 8, 0, 8, 1},   {0x9u, 10, 0, 8, 2},
    {0x18u, 8, 0, 9, 1},   {0x23u, 11, 0, 9, 2},  {0x17u, 8, 0, 10, 1},  {0x19u, 9, 0, 11, 1},
    {0x18u, 9, 0, 12, 1},  {0x7u, 10, 0, 13, 1},  {0x58u, 12, 0, 14, 1}, {0x7u, 4, 1, 0, 1},
    {0xcu, 6, 1, 0, 2},    {0x16u, 8, 1, 0, 3},   {0x17u, 9, 1, 0, 4},   {0x6u, 10, 1, 0, 5},
    {0x5u, 11, 1, 0, 6},   {0x4u, 11, 1, 0, 7},   {0x59u, 12, 1, 0, 8},  {0xfu, 6, 1, 1, 1},
    {0x16u, 9, 1, 1, 2},   {0x5u, 10, 1, 1, 3},   {0xeu, 6, 1, 2, 1},    {0x4u, 10, 1, 2, 2},
    {0x11u, 7, 1, 3, 1},   {0x24u, 11, 1, 3, 2},  {0x10u, 7, 1, 4, 1},   {0x25u, 11, 1, 4, 2},
    {0x13u, 7, 1, 5, 1},   {0x5au, 12, 1, 5, 2},  {0x15u, 8, 1, 6, 1},   {0x5bu, 12, 1, 6, 2},
    {0x14u, 8, 1, 7, 1},   {0x13u, 8, 1, 8, 1},   {0x1au, 8, 1, 9, 1},   {0x15u, 9, 1, 10, 1},
    {0x14u, 9, 1, 11, 1},  {0x13u, 9, 1, 12, 1},  {0x12u, 9, 1, 13, 1},  {0x11u, 9, 1, 14, 1},
    {0x26u, 11, 1, 15, 1}, {0x27u, 11, 1, 16, 1}, {0x5cu, 12, 1, 17, 1}, {0x5du, 12, 1, 18, 1},
    {0x5eu, 12, 1, 19, 1}, {0x5fu, 12, 1, 20, 1},
};

/* ISO/IEC 14496-2 Table B-17: Inter TCOEF (102 unsigned entries; sign bit appended). */
static const struct iso_mpeg4_tcoef iso_b17_inter[102] = {
    {0x2u, 2, 0, 0, 1},    {0xfu, 4, 0, 0, 2},    {0x15u, 6, 0, 0, 3},   {0x17u, 7, 0, 0, 4},
    {0x1fu, 8, 0, 0, 5},   {0x25u, 9, 0, 0, 6},   {0x24u, 9, 0, 0, 7},   {0x21u, 10, 0, 0, 8},
    {0x20u, 10, 0, 0, 9},  {0x7u, 11, 0, 0, 10},  {0x6u, 11, 0, 0, 11},  {0x20u, 11, 0, 0, 12},
    {0x6u, 3, 0, 1, 1},    {0x14u, 6, 0, 1, 2},   {0x1eu, 8, 0, 1, 3},   {0xfu, 10, 0, 1, 4},
    {0x21u, 11, 0, 1, 5},  {0x50u, 12, 0, 1, 6},  {0xeu, 4, 0, 2, 1},    {0x1du, 8, 0, 2, 2},
    {0xeu, 10, 0, 2, 3},   {0x51u, 12, 0, 2, 4},  {0xdu, 5, 0, 3, 1},    {0x23u, 9, 0, 3, 2},
    {0xdu, 10, 0, 3, 3},   {0xcu, 5, 0, 4, 1},    {0x22u, 9, 0, 4, 2},   {0x52u, 12, 0, 4, 3},
    {0xbu, 5, 0, 5, 1},    {0xcu, 10, 0, 5, 2},   {0x53u, 12, 0, 5, 3},  {0x13u, 6, 0, 6, 1},
    {0xbu, 10, 0, 6, 2},   {0x54u, 12, 0, 6, 3},  {0x12u, 6, 0, 7, 1},   {0xau, 10, 0, 7, 2},
    {0x11u, 6, 0, 8, 1},   {0x9u, 10, 0, 8, 2},   {0x10u, 6, 0, 9, 1},   {0x8u, 10, 0, 9, 2},
    {0x16u, 7, 0, 10, 1},  {0x55u, 12, 0, 10, 2}, {0x15u, 7, 0, 11, 1},  {0x14u, 7, 0, 12, 1},
    {0x1cu, 8, 0, 13, 1},  {0x1bu, 8, 0, 14, 1},  {0x21u, 9, 0, 15, 1},  {0x20u, 9, 0, 16, 1},
    {0x1fu, 9, 0, 17, 1},  {0x1eu, 9, 0, 18, 1},  {0x1du, 9, 0, 19, 1},  {0x1cu, 9, 0, 20, 1},
    {0x1bu, 9, 0, 21, 1},  {0x1au, 9, 0, 22, 1},  {0x22u, 11, 0, 23, 1}, {0x23u, 11, 0, 24, 1},
    {0x56u, 12, 0, 25, 1}, {0x57u, 12, 0, 26, 1}, {0x7u, 4, 1, 0, 1},    {0x19u, 9, 1, 0, 2},
    {0x5u, 11, 1, 0, 3},   {0xfu, 6, 1, 1, 1},    {0x4u, 11, 1, 1, 2},   {0xeu, 6, 1, 2, 1},
    {0xdu, 6, 1, 3, 1},    {0xcu, 6, 1, 4, 1},    {0x13u, 7, 1, 5, 1},   {0x12u, 7, 1, 6, 1},
    {0x11u, 7, 1, 7, 1},   {0x10u, 7, 1, 8, 1},   {0x1au, 8, 1, 9, 1},   {0x19u, 8, 1, 10, 1},
    {0x18u, 8, 1, 11, 1},  {0x17u, 8, 1, 12, 1},  {0x16u, 8, 1, 13, 1},  {0x15u, 8, 1, 14, 1},
    {0x14u, 8, 1, 15, 1},  {0x13u, 8, 1, 16, 1},  {0x18u, 9, 1, 17, 1},  {0x17u, 9, 1, 18, 1},
    {0x16u, 9, 1, 19, 1},  {0x15u, 9, 1, 20, 1},  {0x14u, 9, 1, 21, 1},  {0x13u, 9, 1, 22, 1},
    {0x12u, 9, 1, 23, 1},  {0x11u, 9, 1, 24, 1},  {0x7u, 10, 1, 25, 1},  {0x6u, 10, 1, 26, 1},
    {0x5u, 10, 1, 27, 1},  {0x4u, 10, 1, 28, 1},  {0x24u, 11, 1, 29, 1}, {0x25u, 11, 1, 30, 1},
    {0x26u, 11, 1, 31, 1}, {0x27u, 11, 1, 32, 1}, {0x58u, 12, 1, 33, 1}, {0x59u, 12, 1, 34, 1},
    {0x5au, 12, 1, 35, 1}, {0x5bu, 12, 1, 36, 1}, {0x5cu, 12, 1, 37, 1}, {0x5du, 12, 1, 38, 1},
    {0x5eu, 12, 1, 39, 1}, {0x5fu, 12, 1, 40, 1},
};

static void push_signed_pair(struct msvdx_vlc_code *dst, size_t *n, uint32_t prefix, uint8_t plen,
                             uint16_t sym_pos)
{
    uint8_t s;
    for (s = 0; s < 2u; ++s)
        dst[(*n)++] = (struct msvdx_vlc_code){(prefix << 1) | s, (uint8_t)(plen + 1u),
                                              (uint16_t)(sym_pos | s)};
}

static bool build_tcoef_slot(struct msvdx_vlc_table_set *out, uint16_t *used, uint8_t slot_idx,
                             const struct iso_mpeg4_tcoef src[102])
{
    struct msvdx_vlc_code buf[205];
    size_t i, n = 0;
    for (i = 0; i < 102u; ++i)
        push_signed_pair(buf, &n, src[i].bits, src[i].len,
                         mpeg4_tcoef_symbol(src[i].last, src[i].run, src[i].level, 0u));
    buf[n++] = (struct msvdx_vlc_code){0x03u, 7, 0x0ffu}; /* ESCAPE */
    return msvdx_vlc_compile_slot(out, used, slot_idx, buf, n);
}

static bool build_cbpy_inter_slot(struct msvdx_vlc_table_set *out, uint16_t *used, uint8_t slot_idx)
{
    struct msvdx_vlc_code buf[16];
    size_t i;
    for (i = 0; i < 16u; ++i) {
        buf[i] = iso_b8_cbpy[i];
        buf[i].symbol = (uint16_t)(buf[i].symbol ^ 0x0fu);
    }
    return msvdx_vlc_compile_slot(out, used, slot_idx, buf, 16u);
}

static bool build_mvd_slot(struct msvdx_vlc_table_set *out, uint16_t *used, uint8_t slot_idx)
{
    struct msvdx_vlc_code buf[65];
    size_t i, n = 0;
    buf[n++] = (struct msvdx_vlc_code){0x1u, 1, 0u};
    for (i = 0; i < 32u; ++i)
        push_signed_pair(buf, &n, iso_b12_mvd[i].bits, iso_b12_mvd[i].len,
                         (uint16_t)((i + 1u) << 1));
    return msvdx_vlc_compile_slot(out, used, slot_idx, buf, n);
}

static bool build_dmv_slot(struct msvdx_vlc_table_set *out, uint16_t *used, uint8_t slot_idx,
                           bool include_zero)
{
    struct msvdx_vlc_code buf[36];
    uint32_t k, tail_ones = include_zero ? 17u : 16u;
    size_t n = 0;
    if (include_zero)
        buf[n++] = (struct msvdx_vlc_code){0x0u, 1, 0u};
    for (k = 1u; k <= 16u; ++k) {
        uint32_t ones = include_zero ? k : (k - 1u);
        push_signed_pair(buf, &n, (((UINT32_C(1) << ones) - 1u) << 1), (uint8_t)(ones + 1u),
                         (uint16_t)(k << 1));
    }
    push_signed_pair(buf, &n, (UINT32_C(1) << tail_ones) - 1u, (uint8_t)tail_ones, 34u);
    return msvdx_vlc_compile_slot(out, used, slot_idx, buf, n);
}

struct mpeg4_fixed_slot {
    uint8_t slot;
    uint8_t count;
    const struct msvdx_vlc_code *codes;
};

static const struct mpeg4_fixed_slot mpeg4_fixed_slots[9] = {
    {0u, 9u, iso_b6_mcbpc_i},   {1u, 21u, iso_b7_mcbpc_p},    {2u, 16u, iso_b8_cbpy},
    {4u, 3u, iso_b10_modb},     {5u, 4u, iso_b11_mbtype_b},   {6u, 3u, iso_b9_dbquant},
    {8u, 13u, iso_b13_dc_luma}, {9u, 13u, iso_b14_dc_chroma}, {16u, 3u, iso_slot16_codes},
};

static bool compile_fixed_slots(struct msvdx_vlc_table_set *out, uint16_t *used)
{
    size_t i = 0;
    while (i < 9u) {
        const struct mpeg4_fixed_slot *fs = &mpeg4_fixed_slots[i++];
        if (!msvdx_vlc_compile_slot(out, used, fs->slot, fs->codes, fs->count))
            return false;
    }
    return true;
}

bool msvdx_vlc_build_mpeg4(struct msvdx_vlc_table_set *out)
{
    uint16_t used = 0;
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    if (!compile_fixed_slots(out, &used) || !build_cbpy_inter_slot(out, &used, 3u) ||
        !build_mvd_slot(out, &used, 7u) || !build_tcoef_slot(out, &used, 10u, iso_b16_intra) ||
        !build_tcoef_slot(out, &used, 11u, iso_b17_inter) ||
        !build_dmv_slot(out, &used, 14u, true) || !build_dmv_slot(out, &used, 15u, false))
        return false;
    out->slots[12] = out->slots[10];
    out->slots[13] = out->slots[11];
    return msvdx_vlc_finish_set(out, used, 17u);
}
