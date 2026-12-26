// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef MSVDX_VLC_VC1_H
#define MSVDX_VLC_VC1_H
#include "msvdx_vlc_vc1_codes.h"
#include <stdbool.h>
#include <stdint.h>

/* VC-1 VLC tables (docs/internals/video/va-driver.md#vlc-tables). Every codebook is compiled once
 * into a library; each picture's 12, one per hardware slot, are copied into VLC RAM. */

#define MSVDX_VC1_VLC_SLOTS 12u
#define MSVDX_VC1_VLC_LIB_WORDS 8192u

enum msvdx_vc1_vlc_slot {
    MSVDX_VC1_SLOT_CBPCY,
    MSVDX_VC1_SLOT_MVBP4,
    MSVDX_VC1_SLOT_MVBP2,
    MSVDX_VC1_SLOT_MV,
    MSVDX_VC1_SLOT_MBMODE,
    MSVDX_VC1_SLOT_TTMB,
    MSVDX_VC1_SLOT_TTBLK,
    MSVDX_VC1_SLOT_SUBBLKPAT,
    MSVDX_VC1_SLOT_AC_INTRA,
    MSVDX_VC1_SLOT_AC_INTER,
    MSVDX_VC1_SLOT_DC_LUMA,
    MSVDX_VC1_SLOT_DC_CHROMA
};

struct msvdx_vc1_vlc_entry {
    uint16_t start; /* first word in msvdx_vc1_vlc_lib.words */
    uint16_t words;
    uint8_t init_op;
    uint8_t init_width;
};

struct msvdx_vc1_vlc_lib {
    uint16_t words[MSVDX_VC1_VLC_LIB_WORDS];
    uint16_t word_count;
    struct msvdx_vc1_vlc_entry table[MSVDX_VC1_CB_COUNT];
};

/* Picture-layer syntax that selects the tables (SMPTE ST 421:2013 values). */
struct msvdx_vc1_vlc_pic {
    uint8_t ptype; /* 0 I, 1 P, 2 B, 3 BI */
    uint8_t fcm;   /* 0 progressive, 2 frame interlace, 3 field interlace */
    uint8_t pquant;
    bool pqindex_gt8;
    bool dctab;          /* TRANSDCTAB */
    bool mixed_mv;       /* field P/B: MVMODE (or MVMODE2) is mixed MV */
    bool four_mv_switch; /* frame P: 4MVSWITCH */
    bool two_ref;        /* field P with NUMREF = 1, or a field B */
    uint8_t cbptab, mvtab, mbmodetab, mvbp4tab, mvbp2tab;
    uint8_t acfrm, acfrm2; /* TRANSACFRM, TRANSACFRM2 (I and BI) */
};

/* src and ram count 16-bit entries. */
struct msvdx_vc1_vlc_copy {
    uint16_t src;
    uint16_t words;
    uint16_t ram;
};

struct msvdx_vc1_vlc_plan {
    struct msvdx_vc1_vlc_copy copy[MSVDX_VC1_VLC_SLOTS];
    uint8_t copy_count;
    uint16_t ram_words;
    struct msvdx_vlc_regs regs;
};

/* Compiles every VC-1 codebook. False if one does not compile or fit. */
bool msvdx_vlc_vc1_build(struct msvdx_vc1_vlc_lib *lib);

/* Slots the picture's syntax never reads repeat the CBPCY codebook. False on a table index the
 * syntax cannot hold. */
bool msvdx_vlc_vc1_select(const struct msvdx_vc1_vlc_pic *pic, uint8_t cb[MSVDX_VC1_VLC_SLOTS]);

/* Lays the codebooks out in VLC RAM, each at a 4-entry boundary and a repeated one once, and packs
 * the slot registers. False if they do not fit. */
bool msvdx_vlc_vc1_plan(const struct msvdx_vc1_vlc_lib *lib, const uint8_t cb[MSVDX_VC1_VLC_SLOTS],
                        struct msvdx_vc1_vlc_plan *plan);
#endif
