// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_vlc_vc1.h"
#include <string.h>

bool msvdx_vlc_vc1_build(struct msvdx_vc1_vlc_lib *lib)
{
    uint16_t ram[MSVDX_VLC_RAM_MAX_WORDS];
    unsigned i;
    memset(lib, 0, sizeof(*lib));
    for (i = 0; i < MSVDX_VC1_CB_COUNT; ++i) {
        const struct msvdx_vc1_span *cb = &msvdx_vc1_codebooks[i];
        struct msvdx_vc1_vlc_entry *e = &lib->table[i];
        struct msvdx_vlc_slot slot;
        uint16_t used = 0u;
        /* Entries address their children relative to themselves, so a table
         * compiled from word 0 runs from any VLC RAM position. */
        if (!msvdx_vlc_compile_table(&msvdx_vc1_codes[cb->first], cb->count, ram,
                                     MSVDX_VLC_RAM_MAX_WORDS, &used, &slot) ||
            slot.addr != 0u || used > MSVDX_VC1_VLC_LIB_WORDS - lib->word_count)
            return false;
        e->start = lib->word_count;
        e->words = used;
        e->init_op = slot.init_op;
        e->init_width = slot.init_width;
        memcpy(&lib->words[lib->word_count], ram, (size_t)used * sizeof(ram[0]));
        lib->word_count = (uint16_t)(lib->word_count + used);
    }
    return true;
}

/* TTMB, TTBLK and SUBBLKPAT tables by PQUANT: high rate below 5, medium below 13. */
static uint8_t rate_table(uint8_t pquant, uint8_t high)
{
    return (uint8_t)(high + (pquant < 5u ? 0u : pquant < 13u ? 1u : 2u));
}

/* AC coding set index 0..2 -> codebook: index 0 is the high rate set for
 * PQINDEX <= 8 and the low motion set above (SMPTE ST 421:2013 Tables 71-79). */
static bool ac_table(uint8_t index, bool pqindex_gt8, bool intra, uint8_t *out)
{
    static const uint8_t sets[2][3] = {
        {MSVDX_VC1_CB_AC_HIGH_RATE_INTRA, MSVDX_VC1_CB_AC_HIGH_MOTION_INTRA,
         MSVDX_VC1_CB_AC_MID_RATE_INTRA},
        {MSVDX_VC1_CB_AC_LOW_MOTION_INTRA, MSVDX_VC1_CB_AC_HIGH_MOTION_INTRA,
         MSVDX_VC1_CB_AC_MID_RATE_INTRA},
    };
    /* Every inter codebook follows its intra one. */
    _Static_assert(MSVDX_VC1_CB_AC_HIGH_RATE_INTER == MSVDX_VC1_CB_AC_HIGH_RATE_INTRA + 1 &&
                       MSVDX_VC1_CB_AC_HIGH_MOTION_INTER == MSVDX_VC1_CB_AC_HIGH_MOTION_INTRA + 1 &&
                       MSVDX_VC1_CB_AC_LOW_MOTION_INTER == MSVDX_VC1_CB_AC_LOW_MOTION_INTRA + 1 &&
                       MSVDX_VC1_CB_AC_MID_RATE_INTER == MSVDX_VC1_CB_AC_MID_RATE_INTRA + 1,
                   "inter follows intra");
    if (index > 2u)
        return false;
    *out = (uint8_t)(sets[pqindex_gt8][index] + (intra ? 0u : 1u));
    return true;
}

bool msvdx_vlc_vc1_select(const struct msvdx_vc1_vlc_pic *p, uint8_t cb[MSVDX_VC1_VLC_SLOTS])
{
    bool intra = p->ptype == 0u || p->ptype == 3u;
    bool field = p->fcm == 3u, frame = p->fcm == 2u;
    uint8_t i;

    /* 4 CBPCY tables in progressive pictures, else 8; 8 MV tables in fields with two references,
     * else 4; 4 MB mode tables in frame pictures, else 8. */
    if (p->ptype > 3u || (p->fcm != 0u && !field && !frame) ||
        p->cbptab > (p->fcm == 0u ? 3u : 7u) || p->mvtab > ((field && p->two_ref) ? 7u : 3u) ||
        p->mbmodetab > (frame ? 3u : 7u) || p->mvbp4tab > 3u || p->mvbp2tab > 3u)
        return false;
    if (intra)
        cb[MSVDX_VC1_SLOT_CBPCY] = MSVDX_VC1_CB_CBPCY_I;
    else if (p->fcm == 0u)
        cb[MSVDX_VC1_SLOT_CBPCY] = (uint8_t)(MSVDX_VC1_CB_CBPCY_P0 + p->cbptab);
    else
        cb[MSVDX_VC1_SLOT_CBPCY] = (uint8_t)(MSVDX_VC1_CB_CBPCY_ILACE0 + p->cbptab);
    for (i = 1u; i < MSVDX_VC1_VLC_SLOTS; ++i)
        cb[i] = cb[MSVDX_VC1_SLOT_CBPCY];

    if (!intra) {
        if (p->fcm == 0u)
            cb[MSVDX_VC1_SLOT_MV] = (uint8_t)(MSVDX_VC1_CB_MV_PROG0 + p->mvtab);
        else if (field && p->two_ref)
            cb[MSVDX_VC1_SLOT_MV] = (uint8_t)(MSVDX_VC1_CB_MV_2REF0 + p->mvtab);
        else
            cb[MSVDX_VC1_SLOT_MV] = (uint8_t)(MSVDX_VC1_CB_MV_1REF0 + p->mvtab);
        if (field) {
            cb[MSVDX_VC1_SLOT_MBMODE] =
                (uint8_t)((p->mixed_mv ? MSVDX_VC1_CB_MBMODE_MIXED0 : MSVDX_VC1_CB_MBMODE_1MV0) +
                          p->mbmodetab);
        } else if (frame) {
            bool four_mv = p->ptype == 1u && p->four_mv_switch;
            cb[MSVDX_VC1_SLOT_MBMODE] =
                (uint8_t)((four_mv ? MSVDX_VC1_CB_MBMODE_4MV0 : MSVDX_VC1_CB_MBMODE_NON4MV0) +
                          p->mbmodetab);
            cb[MSVDX_VC1_SLOT_MVBP2] = (uint8_t)(MSVDX_VC1_CB_MVBP2_0 + p->mvbp2tab);
        }
        if (p->fcm != 0u)
            cb[MSVDX_VC1_SLOT_MVBP4] = (uint8_t)(MSVDX_VC1_CB_MVBP4_0 + p->mvbp4tab);
        cb[MSVDX_VC1_SLOT_TTMB] = rate_table(p->pquant, MSVDX_VC1_CB_TTMB_HIGH);
        cb[MSVDX_VC1_SLOT_TTBLK] = rate_table(p->pquant, MSVDX_VC1_CB_TTBLK_HIGH);
        cb[MSVDX_VC1_SLOT_SUBBLKPAT] = rate_table(p->pquant, MSVDX_VC1_CB_SUBBLKPAT_HIGH);
    }
    if (!ac_table(intra ? p->acfrm2 : p->acfrm, p->pqindex_gt8, true,
                  &cb[MSVDX_VC1_SLOT_AC_INTRA]) ||
        !ac_table(p->acfrm, p->pqindex_gt8, false, &cb[MSVDX_VC1_SLOT_AC_INTER]))
        return false;
    cb[MSVDX_VC1_SLOT_DC_LUMA] = p->dctab ? MSVDX_VC1_CB_DC_HIGH_LUMA : MSVDX_VC1_CB_DC_LOW_LUMA;
    cb[MSVDX_VC1_SLOT_DC_CHROMA] =
        p->dctab ? MSVDX_VC1_CB_DC_HIGH_CHROMA : MSVDX_VC1_CB_DC_LOW_CHROMA;
    return true;
}

bool msvdx_vlc_vc1_plan(const struct msvdx_vc1_vlc_lib *lib, const uint8_t cb[MSVDX_VC1_VLC_SLOTS],
                        struct msvdx_vc1_vlc_plan *plan)
{
    struct msvdx_vlc_slot slots[MSVDX_VC1_VLC_SLOTS];
    uint32_t ram = 0u;
    uint8_t i, k;
    memset(plan, 0, sizeof(*plan));
    for (i = 0; i < MSVDX_VC1_VLC_SLOTS; ++i) {
        const struct msvdx_vc1_vlc_entry *e;
        if (cb[i] >= MSVDX_VC1_CB_COUNT)
            return false;
        e = &lib->table[cb[i]];
        for (k = 0; k < i && cb[k] != cb[i]; ++k)
            ;
        if (k < i) {
            slots[i] = slots[k];
            continue;
        }
        ram = (ram + 3u) & ~3u;
        if (!e->words || e->words > MSVDX_VLC_RAM_MAX_WORDS - ram)
            return false;
        plan->copy[plan->copy_count++] =
            (struct msvdx_vc1_vlc_copy){e->start, e->words, (uint16_t)ram};
        slots[i] = (struct msvdx_vlc_slot){(uint16_t)ram, e->init_op, e->init_width};
        ram += e->words;
    }
    plan->ram_words = (uint16_t)ram;
    return msvdx_vlc_pack_regs(slots, MSVDX_VC1_VLC_SLOTS, &plan->regs);
}
