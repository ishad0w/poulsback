// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_ISP_WORDS_H
#define SGX535_ISP_WORDS_H

#include <stdbool.h>
#include <stdint.h>

/* A draw's ISP state words and MTE cull mode from GL state
 * (docs/hardware/3d.md#pixel-pds-and-isp-words). GL's orders: compare functions NEVER (0) to ALWAYS
 * (7); stencil ops KEEP 0, ZERO 1, REPLACE 2, INCR 3, DECR 4, INVERT 5, INCR_WRAP 6, DECR_WRAP
 * 7. */

struct sgx535_isp_stencil {
    uint8_t func, ref, value_mask, write_mask;
    uint8_t fail, zfail, zpass;
};

enum sgx535_isp_cull { SGX535_CULL_NONE, SGX535_CULL_FRONT, SGX535_CULL_BACK, SGX535_CULL_BOTH };

struct sgx535_isp_state {
    uint8_t depth_test, depth_func, depth_write;
    uint8_t stencil_test;
    struct sgx535_isp_stencil front, back; /* GL's faces */
    uint8_t offset;                        /* polygon offset fill */
    float offset_factor;
    float offset_units;
    /* The y-flipped window's convention. Gallium callers pass the rasterizer's front_ccw, which
     * already carries a bottom-up FBO's flip, and leave bottom_up 0. */
    uint8_t cull, front_ccw;
    uint8_t vistest;   /* an occlusion query's counter (VISREG 0-7) + 1; 0: none */
    uint8_t bottom_up; /* 1 only for a caller whose front_ccw is GL's own in a bottom-up target */
    uint8_t pass_type; /* the epilogue variant's (sgx535_fs_variant) */
    uint8_t colormask; /* bit 0 R, 1 G, 2 B, 3 A */
    uint8_t no_color;  /* the variant writes no colour (or alpha NEVER) */
    uint8_t
        object; /* ISPA 18:15: SGX535_ISP_TRIANGLES, _LINES, _LINETRI, _POINTTRI or a sprite type */
    uint8_t width; /* ISPA 31:28: a line or point object's width - 1 (0..15); 0 elsewhere */
    /* Polygon mode LINE or POINT on one face only: GL's front face keeps object and width, its back
     * face takes back_object and back_width. 0: both faces the same. */
    uint8_t back_own, back_object, back_width;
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
    uint8_t cull; /* MTE control 1:0: 0 none, 1 cw, 2 ccw */
};

/* The words for STATE. false for what has no form: a NaN polygon offset factor or units, a function
 * or op above 7, another field out of its range, or culling both faces (the draw rasterises
 * nothing: the caller drops it). */
bool sgx535_isp_words(const struct sgx535_isp_state *state, struct sgx535_isp_words *words);

/* Whether the ISP words an object or draw sends read or write the depth/stencil buffer: a depth
 * compare other than ALWAYS, a depth write, or a stencil word with a value or write mask on either
 * face. ISP holds ISPA, ISPB, ISPC, BF-ISPA, BF-ISPB and BF-ISPC, and bit n of GROUPS sends word n.
 * A word GROUPS leaves out (the group's own) counts as using them: ISPA, ISPC under an ISPA with C
 * present, and the back face's ISPA under a two-sided ISPA
 * (docs/internals/mesa/frames.md#z-free-frames). */
bool sgx535_isp_uses_zs(const uint32_t isp[6], uint32_t groups);
/* Whether those words may write the depth/stencil buffer: a depth write, whatever its compare, or,
 * on a face whose ISPA has C present, a stencil op other than KEEP under a nonzero write mask. A
 * word GROUPS leaves out counts as writing (docs/internals/mesa/frames.md#unchanged-depth). */
bool sgx535_isp_writes_zs(const uint32_t isp[6], uint32_t groups);

/* The face STATE's ISPA and ISPC describe; the other is BF-ISPA's. */
const struct sgx535_isp_stencil *sgx535_isp_main_face(const struct sgx535_isp_state *state);

#endif
