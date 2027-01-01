// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_ISP_WORDS_H
#define SGX535_ISP_WORDS_H

#include "sgx535_use_encode.h"
#include <stdbool.h>
#include <stdint.h>

/* A draw's ISP state words from GL state (docs/hardware/3d.md#pixel-pds-and-isp-words). GL's
 * orders: compare functions NEVER (0) to ALWAYS (7); stencil ops KEEP 0, ZERO 1, REPLACE 2, INCR 3,
 * DECR 4, INVERT 5, INCR_WRAP 6, DECR_WRAP 7. */

struct sgx535_isp_stencil {
    uint8_t func, ref, value_mask, write_mask;
    uint8_t fail, zfail, zpass;
};

/* Compared as a whole (memcmp), so it has no unnamed bytes. */
struct sgx535_isp_state {
    float offset_factor, offset_units;
    uint8_t depth_test, depth_func, depth_write;
    uint8_t stencil_test;
    struct sgx535_isp_stencil front, back; /* GL's faces */
    uint8_t offset;                        /* polygon offset fill */
    /* The y-flipped window's convention: the rasterizer's front_ccw, which already carries a
     * bottom-up FBO's flip. */
    uint8_t front_ccw;
    uint8_t vistest;   /* an occlusion query's counter (VISREG 0-7) + 1; 0: none */
    uint8_t pass_type; /* the epilogue variant's (sgx535_fs_variant) */
    uint8_t colormask; /* bit 0 R, 1 G, 2 B, 3 A */
    uint8_t no_color;  /* the variant writes no colour (or alpha NEVER) */
    uint8_t
        object; /* ISPA 18:15: SGX535_ISP_TRIANGLES, _LINES, _LINETRI, _POINTTRI or a sprite type */
    uint8_t width; /* a line or point object's width - 1 (0..15); 0 elsewhere */
    /* Polygon mode LINE or POINT on one face only: GL's front face keeps object and width, its back
     * face takes back_object and back_width. 0: both faces the same. */
    uint8_t back_own, back_object, back_width;
    uint8_t unused[3]; /* 0 */
};
#define SGX535_ISP_TRIANGLES 0u
#define SGX535_ISP_LINES 1u
/* A triangle drawn as its outline or as its corners (polygon mode LINE and POINT; EMGD's LINETRI
 * and POINTTRI, with the line or point width in 31:28); the sprite types are 2-4 below. */
#define SGX535_ISP_LINETRI 5u
#define SGX535_ISP_POINTTRI 6u
/* The sprite types, consecutive: a point whose coordinate TC0 the ISP does not fill is _SPRITES
 * (EMGD's SPRITEUV); _SPRITE01UV and _SPRITE10UV fill it, with t = 0 on one side or the other
 * (HW-PNT-001). */
#define SGX535_ISP_SPRITE10UV 2u
#define SGX535_ISP_SPRITES 3u
#define SGX535_ISP_SPRITE01UV 4u

struct sgx535_isp_words {
    uint32_t ispa, ispb, ispc;          /* ISPC valid when has_ispc */
    uint32_t bf_ispa, bf_ispb, bf_ispc; /* valid when two_sided */
    uint8_t has_ispc, two_sided;
};

/* The words for STATE on CORE. false for what has no form: a NaN polygon offset factor or units, a
 * function or op above 7, or another field out of its range; on the SGX545 also
 * the passes 2 and 4 for anything but triangles, pass 5 for a polygon's edges or corners, and a draw
 * that counts in one of them. */
bool sgx535_isp_words(enum sgx_use_core core, const struct sgx535_isp_state *state,
                      struct sgx535_isp_words *words);

/* The object that counts for a draw of STATE whose program answers the test, on a core whose counters
 * leave out such a program (struct sgx_frame_core, counts_apart): the draw's pixels that pass its
 * test, written nowhere. Where a failed test changes the stencil, a later triangle of the draw may
 * pass because of an earlier one, which this object does not see: it takes every stencil then, so
 * that a draw with a pixel to see never counts 0. With OWN_DEPTH the program gives the depth, which
 * this object does not see either: it takes every depth. */
struct sgx535_isp_state sgx535_isp_counting(const struct sgx535_isp_state *state, bool own_depth);

/* The SGX545's polygon offset, which a draw's ISPB only turns on: whole units, FACTOR and a limit
 * (0: none), the last two floats. They are the registers 0x41c to 0x424, with which every render of
 * a scene begins, and as an object's ISPA, ISPB and ISPC (sgx545_isp_offset_object) they hold for
 * the draws after it in each tile that it covers. A unit is 64 steps of the depth's own float, as on
 * the SGX535, and a part of a step counts as a whole, so that no units become none. */
#define SGX545_ISP_OFFSET_WORDS 3u
void sgx545_isp_offset(float factor, float units, uint32_t words[SGX545_ISP_OFFSET_WORDS]);
/* The ISPA of the object that sets WORDS: a pass of its own over the units' 24 bits. */
static inline uint32_t sgx545_isp_offset_object(const uint32_t words[SGX545_ISP_OFFSET_WORDS])
{
    return 7u << 25 | (words[0] & 0xffffffu);
}
static inline bool sgx545_isp_is_offset(uint32_t ispa)
{
    return (ispa >> 25 & 7u) == 7u;
}

/* Whether the ISP words an object or draw sends read or write the depth/stencil buffer: a depth
 * compare other than ALWAYS, a depth write, or a stencil word with a value or write mask on either
 * face. ISP holds ISPA, ISPB and ISPC, then BF-ISPA, BF-ISPB and BF-ISPC, which are read only when
 * BF-ISPA is sent: bit n of GROUPS sends word n. A word GROUPS leaves out (the group's own) counts
 * as using them: ISPA, ISPC under an ISPA with C present, and the back face's ISPA under a two-sided
 * ISPA (docs/internals/mesa/frames.md#z-free-frames). */
bool sgx535_isp_uses_zs(const uint32_t *isp, uint32_t groups);
/* Whether those words may write the depth/stencil buffer: a depth write, whatever its compare, or,
 * on a face whose ISPA has C present, a stencil op other than KEEP under a nonzero write mask. A
 * word GROUPS leaves out counts as writing (docs/internals/mesa/frames.md#unchanged-depth). */
bool sgx535_isp_writes_zs(const uint32_t *isp, uint32_t groups);

/* The face STATE's ISPA and ISPC describe; the other is BF-ISPA's. */
const struct sgx535_isp_stencil *sgx535_isp_main_face(const struct sgx535_isp_state *state);

#endif
