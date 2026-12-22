// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef MSVDX_VLC_H
#define MSVDX_VLC_H
#include "msvdx_cmd.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Compiles published standard codebooks (ISO/IEC 13818-2, ITU-T H.264, etc.) directly into MSVDX
 * 16-bit VEC VLC RAM entries without copying any vendor table data, and packs the slot registers.
 * The RAM's bound is MSVDX_VLC_RAM_MAX_WORDS (msvdx_cmd.h). */

#define MSVDX_VLC_MAX_SLOTS 31u
/* Longest codeword: the VC-1 DC differential escapes (26 bits). */
#define MSVDX_VLC_MAX_CODE_BITS 26u

/* A VLC RAM entry is op << 12 | width << 9 | value. */
#define MSVDX_VLC_OP_DIRECT 0u
#define MSVDX_VLC_OP_CL1 1u
#define MSVDX_VLC_OP_CL0 2u
#define MSVDX_VLC_OP_INVALID 3u
#define MSVDX_VLC_OP_SYMBOL 4u
#define MSVDX_VLC_OP_PACK_EVEN 5u
#define MSVDX_VLC_OP_PACK_ODD 6u
#define MSVDX_VLC_OP_PACK_EVEN_HI 7u

static inline uint16_t msvdx_vlc_pack(uint8_t op, uint8_t width, uint16_t val)
{
    return (uint16_t)((((unsigned)op & 7u) << 12) | (((unsigned)width & 7u) << 9) |
                      ((unsigned)val & 0x1ffu));
}

struct msvdx_vlc_code {
    uint32_t bits; /* right-aligned */
    uint8_t len;
    uint16_t symbol; /* 0..2047; above 511 only as part of an OP_PACK_* leaf */
};

struct msvdx_vlc_slot {
    uint16_t addr;
    uint8_t init_op;
    uint8_t init_width;
};

struct msvdx_vlc_regs {
    uint32_t addr[16];  /* CR_VEC_VLC_TABLE_ADDR0..15 */
    uint32_t width[4];  /* CR_VEC_VLC_TABLE_INITIAL_WIDTH0..3 */
    uint32_t opcode[2]; /* CR_VEC_VLC_TABLE_INITIAL_OPCODE0..1 */
    uint8_t addr_count;
    uint8_t width_count;
    uint8_t opcode_count;
};

struct msvdx_vlc_table_set {
    uint16_t ram[MSVDX_VLC_RAM_MAX_WORDS];
    uint16_t word_count;
    struct msvdx_vlc_slot slots[MSVDX_VLC_MAX_SLOTS];
    uint8_t slot_count;
    struct msvdx_vlc_regs regs;
};

/* Compiles one codebook into ram from *used_io on. False if it is not prefix-free or does not
 * fit. */
bool msvdx_vlc_compile_table(const struct msvdx_vlc_code *codes, size_t count, uint16_t *ram,
                             uint16_t ram_cap, uint16_t *used_io, struct msvdx_vlc_slot *slot_out);

bool msvdx_vlc_compile_slot(struct msvdx_vlc_table_set *out, uint16_t *used, uint8_t slot_idx,
                            const struct msvdx_vlc_code *codes, size_t count);
bool msvdx_vlc_finish_set(struct msvdx_vlc_table_set *out, uint16_t used, uint8_t slots);

bool msvdx_vlc_pack_regs(const struct msvdx_vlc_slot *slots, uint8_t slot_count,
                         struct msvdx_vlc_regs *out);

/* The tests' host model of the VEC's decode. bits_msb holds the first bit at bit 31. */
bool msvdx_vlc_sim_decode(const uint16_t *ram, uint16_t ram_words,
                          const struct msvdx_vlc_slot *slot, uint32_t bits_msb, uint8_t avail_bits,
                          uint16_t *symbol_out, uint8_t *consumed_out);

bool msvdx_vlc_build_mpeg2(struct msvdx_vlc_table_set *out);

bool msvdx_vlc_build_h264(struct msvdx_vlc_table_set *out);

bool msvdx_vlc_build_mpeg4(struct msvdx_vlc_table_set *out);
#endif
