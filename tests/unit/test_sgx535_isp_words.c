// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The ISP words (src/raster/sgx535_isp_words.c) against EMGD-form vectors
 * (docs/re/findings/fragment-state-and-textures.md#isp-state-and-epilogues; the two-sided
 * partial-mask rows and the punch-through rows are uncaptured, see their comments),
 * both front-face windings, and the refusals. CPU only. */
#include "sgx535_isp_words.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

enum { NEVER, LESS, EQUAL, LEQUAL, GREATER, NOTEQUAL, GEQUAL, ALWAYS };
enum { KEEP, ZERO, REPLACE, INCR, DECR, INVERT, INCR_WRAP, DECR_WRAP };

struct expected {
    const char *name;
    struct sgx535_isp_state state;
    struct sgx535_isp_words words;
};

#define FACE(func, ref, vmask, wmask, fail, zfail, zpass)                                          \
    {func, ref, vmask, wmask, fail, zfail, zpass}
/* depth test, function, write; stencil test and GL's front, back */
#define DEPTH(func, write) .depth_test = 1, .depth_func = func, .depth_write = write
#define STENCIL(f, b) .stencil_test = 1, .front = f, .back = b

static const struct expected cases[] = {
    {"depth never", {DEPTH(NEVER, 1), .colormask = 15}, {.ispa = 0x00000200, .ispb = 0xf0}},
    {"depth greater", {DEPTH(GREATER, 1), .colormask = 15}, {.ispa = 0x01000200, .ispb = 0xf0}},
    {"depth mask off", {DEPTH(LESS, 0), .colormask = 15}, {.ispa = 0x00500200, .ispb = 0xf0}},
    {"depth test off",
     {.depth_func = LESS, .depth_write = 1, .colormask = 15},
     {.ispa = 0x01d00200, .ispb = 0xf0}},
    /* factor and units fields (int) GL's values: EMGD's captured words (-1, -2) -> 31, 30 and
     * (1, 2) -> 1, 2 */
    {"offset -1 -2",
     {DEPTH(LESS, 1), .offset = 1, .offset_factor = -1, .offset_units = -2, .colormask = 15},
     {.ispa = 0x00400200, .ispb = 0x01ff00f0}},
    {"offset 1 2",
     {DEPTH(LEQUAL, 1), .offset = 1, .offset_factor = 1, .offset_units = 2, .colormask = 15},
     {.ispa = 0x00c00200, .ispb = 0x001100f0}},
    {"stencil less replace",
     {DEPTH(LESS, 1),
      STENCIL(FACE(LESS, 0x40, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(LESS, 0x40, 0xff, 0xff, KEEP, KEEP, REPLACE)),
      .colormask = 15},
     {.ispa = 0x00400340, .ispb = 0xf0, .ispc = 0x0202ffff, .has_ispc = 1}},
    {"stencil masks",
     {DEPTH(LESS, 1),
      STENCIL(FACE(EQUAL, 0x5f, 0xf0, 0x0f, KEEP, KEEP, REPLACE),
              FACE(EQUAL, 0x5f, 0xf0, 0x0f, KEEP, KEEP, REPLACE)),
      .colormask = 15},
     {.ispa = 0x0040035f, .ispb = 0xf0, .ispc = 0x0402f00f, .has_ispc = 1}},
    {"stencil zfail replace",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x33, 0xff, 0xff, KEEP, REPLACE, KEEP),
              FACE(ALWAYS, 0x33, 0xff, 0xff, KEEP, REPLACE, KEEP)),
      .colormask = 15},
     {.ispa = 0x00400333, .ispb = 0xf0, .ispc = 0x0e10ffff, .has_ispc = 1}},
    /* the window: GL's back state in ISPA/ISPC, its front in BF-* */
    {"two-sided refs",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x11, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(ALWAYS, 0x22, 0xff, 0xff, KEEP, KEEP, REPLACE)),
      .front_ccw = 1, .colormask = 15},
     {.ispa = 0x00400b22,
      .ispb = 0xf0,
      .ispc = 0x0e02ffff,
      .bf_ispa = 0x00400b11,
      .bf_ispc = 0x0e02ffff,
      .has_ispc = 1,
      .two_sided = 1}},
    {"two-sided functions",
     {DEPTH(LESS, 1),
      STENCIL(FACE(EQUAL, 0x55, 0xff, 0xff, KEEP, KEEP, KEEP),
              FACE(NOTEQUAL, 0x55, 0xff, 0xff, KEEP, KEEP, KEEP)),
      .front_ccw = 1, .colormask = 15},
     {.ispa = 0x00400b55,
      .ispb = 0xf0,
      .ispc = 0x0a00ffff,
      .bf_ispa = 0x00400b55,
      .bf_ispc = 0x0400ffff,
      .has_ispc = 1,
      .two_sided = 1}},
    {"two-sided write masks",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0xaa, 0xff, 0x0f, KEEP, KEEP, REPLACE),
              FACE(ALWAYS, 0xaa, 0xff, 0xf0, KEEP, KEEP, REPLACE)),
      .front_ccw = 1, .colormask = 15},
     {.ispa = 0x00400baa,
      .ispb = 0xf0,
      .ispc = 0x0e02fff0,
      .bf_ispa = 0x00400baa,
      .bf_ispc = 0x0e02ff0f,
      .has_ispc = 1,
      .two_sided = 1}},
    /* pass types and UPASSCTL */
    {"blend",
     {.depth_func = LESS, .depth_write = 1, .pass_type = 1, .colormask = 15},
     {.ispa = 0x03d00200, .ispb = 0xf0}},
    {"mask r",
     {.depth_func = LESS, .depth_write = 1, .colormask = 1},
     {.ispa = 0x01d00200, .ispb = 0x40}},
    {"mask gb",
     {.depth_func = LESS, .depth_write = 1, .colormask = 6},
     {.ispa = 0x01d00200, .ispb = 0x30}},
    {"mask a",
     {.depth_func = LESS, .depth_write = 1, .colormask = 8},
     {.ispa = 0x01d00200, .ispb = 0x80}},
    {"alpha test",
     {DEPTH(LESS, 1), .pass_type = 4, .colormask = 15},
     {.ispa = 0x08400200, .ispb = 0xf0}},
    {"frag depth",
     {DEPTH(LESS, 1), .pass_type = 5, .colormask = 15},
     {.ispa = 0x0a400200, .ispb = 0xf0}},
    {"alpha test blend",
     {DEPTH(LESS, 1), .pass_type = 2, .colormask = 15},
     {.ispa = 0x04400200, .ispb = 0xf0}},
    {"alpha never",
     {DEPTH(LESS, 0), .colormask = 15, .no_color = 1},
     {.ispa = 0x00700200, .ispb = 0xf0}},
    /* the factor is cast toward zero: below one in size it is 0, 2.5 is 2, -2.5 is -2, 15.9 is 15 */
    {"offset 0.25 0",
     {DEPTH(LESS, 1), .offset = 1, .offset_factor = 0.25f, .colormask = 15},
     {.ispa = 0x00400200, .ispb = 0x000000f0}},
    {"offset -0.99 0",
     {DEPTH(LESS, 1), .offset = 1, .offset_factor = -0.99f, .colormask = 15},
     {.ispa = 0x00400200, .ispb = 0x000000f0}},
    {"offset 2.5 0",
     {DEPTH(LESS, 1), .offset = 1, .offset_factor = 2.5f, .colormask = 15},
     {.ispa = 0x00400200, .ispb = 0x002000f0}},
    {"offset -2.5 0",
     {DEPTH(LESS, 1), .offset = 1, .offset_factor = -2.5f, .colormask = 15},
     {.ispa = 0x00400200, .ispb = 0x01e000f0}},
    {"offset 15.9 -16",
     {DEPTH(LESS, 1), .offset = 1, .offset_factor = 15.9f, .offset_units = -16, .colormask = 15},
     {.ispa = 0x00400200, .ispb = 0x00f800f0}},
    /* a partial colour mask: UPASSCTL on both faces (the pass-spawn control of the object); the
     * full-mask two-sided rows above keep BF-ISPB 0 like EMGD's capture. No capture has a partial
     * mask: these rows rest on the device images.
     * Mask none has UPASSCTL 0 on both faces. */
    {"two-sided partial mask",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x11, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(ALWAYS, 0x22, 0xff, 0xff, KEEP, KEEP, REPLACE)),
      .front_ccw = 1, .colormask = 6},
     {.ispa = 0x00400b22,
      .ispb = 0x30,
      .ispc = 0x0e02ffff,
      .bf_ispa = 0x00400b11,
      .bf_ispb = 0x30,
      .bf_ispc = 0x0e02ffff,
      .has_ispc = 1,
      .two_sided = 1}},
    {"two-sided mask none",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x11, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(ALWAYS, 0x22, 0xff, 0xff, KEEP, KEEP, REPLACE)),
      .front_ccw = 1, .colormask = 0},
     {.ispa = 0x00400b22,
      .ispb = 0x00,
      .ispc = 0x0e02ffff,
      .bf_ispa = 0x00400b11,
      .bf_ispc = 0x0e02ffff,
      .has_ispc = 1,
      .two_sided = 1}},
    {"two-sided mask 14 (no red)",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x11, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(ALWAYS, 0x22, 0xff, 0xff, KEEP, KEEP, REPLACE)),
      .front_ccw = 1, .colormask = 14},
     {.ispa = 0x00400b22,
      .ispb = 0xb0,
      .ispc = 0x0e02ffff,
      .bf_ispa = 0x00400b11,
      .bf_ispb = 0xb0,
      .bf_ispc = 0x0e02ffff,
      .has_ispc = 1,
      .two_sided = 1}},
    {"two-sided mask 7 (no alpha)",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x11, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(ALWAYS, 0x22, 0xff, 0xff, KEEP, KEEP, REPLACE)),
      .front_ccw = 1, .colormask = 7},
     {.ispa = 0x00400b22,
      .ispb = 0x70,
      .ispc = 0x0e02ffff,
      .bf_ispa = 0x00400b11,
      .bf_ispb = 0x70,
      .bf_ispc = 0x0e02ffff,
      .has_ispc = 1,
      .two_sided = 1}},
    /* A stencil write under a cut draw mask is a punch-through object
     * (docs/internals/mesa/draw-state.md#stencil-writes-under-a-cut-draw-mask): pass type 4, or 2
     * translucent, in ISPA 27:25 and in BF-ISPA, the tag written (bit 21 clear) even with no
     * colour; BF-ISPB follows the colour mask alone. Uncaptured: the rows rest on the pass types of
     * the alpha test and discard objects. */
    {"stencil punch-through",
     {DEPTH(LESS, 1),
      STENCIL(FACE(LESS, 0x40, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(LESS, 0x40, 0xff, 0xff, KEEP, KEEP, REPLACE)),
      .pass_type = 4, .colormask = 15},
     {.ispa = 0x08400340, .ispb = 0xf0, .ispc = 0x0202ffff, .has_ispc = 1}},
    {"two-sided punch-through opaque",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x55, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(LESS, 0x55, 0xff, 0xff, KEEP, KEEP, INCR)),
      .front_ccw = 1, .pass_type = 4, .colormask = 15},
     {.ispa = 0x08400b55,
      .ispb = 0xf0,
      .ispc = 0x0203ffff,
      .bf_ispa = 0x08400b55,
      .bf_ispc = 0x0e02ffff,
      .has_ispc = 1,
      .two_sided = 1}},
    {"two-sided punch-through blend",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x55, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(LESS, 0x55, 0xff, 0xff, KEEP, KEEP, INCR)),
      .front_ccw = 1, .pass_type = 2, .colormask = 15},
     {.ispa = 0x04400b55,
      .ispb = 0xf0,
      .ispc = 0x0203ffff,
      .bf_ispa = 0x04400b55,
      .bf_ispc = 0x0e02ffff,
      .has_ispc = 1,
      .two_sided = 1}},
    {"two-sided punch-through partial mask",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x55, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(LESS, 0x55, 0xff, 0xff, KEEP, KEEP, INCR)),
      .front_ccw = 1, .pass_type = 4, .colormask = 6},
     {.ispa = 0x08400b55,
      .ispb = 0x30,
      .ispc = 0x0203ffff,
      .bf_ispa = 0x08400b55,
      .bf_ispb = 0x30,
      .bf_ispc = 0x0e02ffff,
      .has_ispc = 1,
      .two_sided = 1}},
    {"two-sided punch-through no colour",
     {DEPTH(LESS, 1),
      STENCIL(FACE(ALWAYS, 0x55, 0xff, 0xff, KEEP, KEEP, REPLACE),
              FACE(LESS, 0x55, 0xff, 0xff, KEEP, KEEP, INCR)),
      .front_ccw = 1, .pass_type = 2, .colormask = 0},
     {.ispa = 0x04400b55,
      .ispb = 0x00,
      .ispc = 0x0203ffff,
      .bf_ispa = 0x04400b55,
      .bf_ispc = 0x0e02ffff,
      .has_ispc = 1,
      .two_sided = 1}},
};

static bool same(const struct sgx535_isp_words *a, const struct sgx535_isp_words *b)
{
    return a->ispa == b->ispa && a->ispb == b->ispb && a->has_ispc == b->has_ispc &&
           (!a->has_ispc || a->ispc == b->ispc) && a->two_sided == b->two_sided &&
           (!a->two_sided ||
            (a->bf_ispa == b->bf_ispa && a->bf_ispb == b->bf_ispb && a->bf_ispc == b->bf_ispc));
}

static void emgd_words(void)
{
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct sgx535_isp_words w;
        CHECK(sgx535_isp_words(SGX_USE_SGX535, &cases[i].state, &w));
        if (!same(&w, &cases[i].words))
            fprintf(stderr, "%s: %08x %08x %08x %08x %08x %08x\n", cases[i].name, w.ispa, w.ispb,
                    w.ispc, w.bf_ispa, w.bf_ispb, w.bf_ispc);
        CHECK(same(&w, &cases[i].words));
    }
}

/* CW front faces swap the faces: GL's front in ISPA, its back in BF-ISPA
 * (docs/hardware/3d.md#pixel-pds-and-isp-words). */
static void winding(void)
{
    struct sgx535_isp_state s = cases[9].state;
    struct sgx535_isp_words w;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x00400b22 &&
          w.bf_ispa == 0x00400b11);
    s.front_ccw = 0;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x00400b11 &&
          w.bf_ispa == 0x00400b22);
}

/* Every pass type is ISPA 27:25 and BF-ISPA 27:25 alone: on a two-sided stencil state the other
 * words of both faces and the tag bit stay as pass type 0 has them. */
static void pass_types(void)
{
    struct sgx535_isp_state s = cases[9].state;
    struct sgx535_isp_words w, plain;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &plain) && plain.two_sided);
    for (unsigned type = 1; type < 8; type++) {
        s.pass_type = (uint8_t)type;
        CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w));
        CHECK(w.ispa == (plain.ispa | type << 25) && w.bf_ispa == (plain.bf_ispa | type << 25));
        CHECK(w.ispb == plain.ispb && w.bf_ispb == plain.bf_ispb);
        CHECK(w.ispc == plain.ispc && w.bf_ispc == plain.bf_ispc && w.two_sided && w.has_ispc);
        CHECK(!(w.ispa & (1u << 21)) && !(w.bf_ispa & (1u << 21)));
    }
}

/* The main face is the one ISPA's reference belongs to: GL's back with CCW front
 * faces, its front with CW ones (the shared choice of the words and of the stencil state a
 * visibility test feeds back). */
static void main_face(void)
{
    struct sgx535_isp_state s = {.stencil_test = 1};
    s.front.ref = 0x11, s.back.ref = 0x22;
    for (unsigned ccw = 0; ccw < 2; ccw++) {
        struct sgx535_isp_words w;
        s.front_ccw = (uint8_t)ccw;
        CHECK(sgx535_isp_main_face(&s) == (ccw ? &s.back : &s.front));
        CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) &&
              (w.ispa & 0xffu) == sgx535_isp_main_face(&s)->ref);
        CHECK(!w.two_sided || (w.bf_ispa & 0xffu) != (w.ispa & 0xffu));
    }
}

/* An occlusion query's counter: ISPB VISTEST (bit 3) and VISREG (2:0), on
 * both faces of a two-sided stencil; the words are otherwise the same. */
static void vistest(void)
{
    struct sgx535_isp_state s = cases[0].state;
    struct sgx535_isp_words w, plain;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &plain));
    s.vistest = 6;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispb == (plain.ispb | 8u | 5u) &&
          w.ispa == plain.ispa);
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        if (cases[i].words.two_sided) {
            s = cases[i].state;
            CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &plain));
            s.vistest = 1;
            CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispb == (plain.ispb | 8u) &&
                  w.bf_ispb == (plain.bf_ispb | 8u));
            break;
        }
    s.vistest = 9;
    CHECK(!sgx535_isp_words(SGX_USE_SGX535, &s, &w));
}

/* EMGD's lines and points scenes: the triangle words with the object type in
 * ISPA 18:15 (0x01d08200 lines, 0x01d18200 points). The two sprite types that
 * fill the coordinate TC0 are the field's values 2 and 4 (EMGD's SPRITE10UV and SPRITE01UV). */
static void objects(void)
{
    struct sgx535_isp_state s = cases[3].state; /* depth test off */
    struct sgx535_isp_words w;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x01d00200);
    s.object = SGX535_ISP_LINES;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x01d08200);
    s.object = SGX535_ISP_SPRITES;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x01d18200);
    CHECK(SGX535_ISP_SPRITE10UV == 2 && SGX535_ISP_SPRITE01UV == 4);
    s.object = SGX535_ISP_SPRITE10UV;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x01d10200);
    s.object = SGX535_ISP_SPRITE01UV;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x01d20200);
}

/* A line or point width (ISPA 31:28, width - 1: the capture's width 1 is 0x01d08200, width 3 is
 * 0x21d08200), the outline objects of polygon mode LINE and POINT (EMGD's LINETRI 5 and POINTTRI
 * 6), and a face's own object when the modes of the two faces differ: bit 11 and BF-ISPA carry
 * the other face's, mapped to the hardware's faces like the stencil. New fields only: the draws
 * above (width 0, back_own 0) are the EMGD vectors unchanged. */
static void outlines(void)
{
    struct sgx535_isp_state s = cases[3].state, f; /* depth test off */
    struct sgx535_isp_words w;
    s.object = SGX535_ISP_LINES;
    for (unsigned width = 0; width < 16; width++) {
        s.width = (uint8_t)width;
        CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == (0x01d08200u | width << 28) &&
              !w.two_sided && w.ispb == 0xf0);
    }
    s.width = 2;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x21d08200u);
    s.width = 16;
    CHECK(!sgx535_isp_words(SGX_USE_SGX535, &s, &w));
    s.width = 0;
    CHECK(SGX535_ISP_LINETRI == 5 && SGX535_ISP_POINTTRI == 6);
    s = cases[2].state; /* depth less, mask off: 0x00500200 */
    s.object = SGX535_ISP_LINETRI;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x00528200u && !w.two_sided &&
          !w.has_ispc);
    s.object = SGX535_ISP_POINTTRI, s.width = 4;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x40530200u && !w.two_sided);

    /* Front LINE, back FILL, no stencil: two-sided by the mode alone (bit 11; EMGD's captured words:
     * ISPA without C, BF-ISPA with C, BF-ISPB = ISPB, BF-ISPC 0e000000 = ALWAYS, KEEP, masks 0).
     * The window (y flipped, CCW front) puts GL's back in ISPA and its front in BF-ISPA; CW
     * front faces swap them. */
    s = cases[0].state; /* depth never: 0x00000200 */
    s.depth_func = LESS, s.front_ccw = 1;
    s.object = SGX535_ISP_LINETRI, s.width = 0;
    s.back_own = 1, s.back_object = SGX535_ISP_TRIANGLES, s.back_width = 0;
    /* the stencil state of a disabled test is stale, not part of the words */
    s.front = (struct sgx535_isp_stencil)FACE(GREATER, 0x7e, 0xf0, 0x0f, REPLACE, INVERT, DECR);
    s.back = (struct sgx535_isp_stencil)FACE(NOTEQUAL, 0x35, 0x3c, 0xc3, ZERO, INCR, KEEP);
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.two_sided && !w.has_ispc &&
          w.ispa == 0x00400a00u && w.bf_ispa == 0x00428b00u && w.bf_ispb == 0xf0 &&
          w.bf_ispc == 0x0e000000u && w.ispb == 0xf0);
    s.front_ccw = 0;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == 0x00428a00u &&
          w.bf_ispa == 0x00400b00u);
    /* the capture's own state: depth off (ALWAYS, no depth write) */
    f = s;
    f.front_ccw = 1, f.depth_test = 0;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &f, &w) && w.ispa == 0x01d00a00u &&
          w.bf_ispa == 0x01d28b00u && w.ispb == 0xf0 && w.bf_ispb == 0xf0 &&
          w.bf_ispc == 0x0e000000u);
    /* both faces drawn, each with its own outline and width */
    s.front_ccw = 1;
    s.object = SGX535_ISP_LINETRI, s.width = 2;
    s.back_object = SGX535_ISP_POINTTRI, s.back_width = 4;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.two_sided && w.ispa == 0x40430a00u &&
          w.bf_ispa == 0x20428b00u);
    /* equal faces are not two-sided, whatever back_own says: a plain draw of that object */
    s.back_object = SGX535_ISP_LINETRI, s.back_width = 2;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && !w.two_sided && w.ispa == 0x20428200u);
    /* the back fields mean nothing without back_own (not even a bad value) */
    f = s;
    f.back_own = 0, f.back_object = 200, f.back_width = 99;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &f, &w) && !w.two_sided && w.ispa == 0x20428200u);
    f.back_own = 1;
    CHECK(!sgx535_isp_words(SGX_USE_SGX535, &f, &w));
    f.back_object = 5;
    CHECK(!sgx535_isp_words(SGX_USE_SGX535, &f, &w));
    f.back_width = 15;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &f, &w) && w.two_sided &&
          w.ispa == (0x00428a00u | 15u << 28) && w.bf_ispa == 0x20428b00u);

    /* a partial colour mask and an offset travel on both faces of a two-sided object, as with
     * the stencil; without a stencil BF-ISPB is ISPB whatever the mask (EMGD's capture) */
    s = cases[0].state;
    s.depth_func = LESS, s.front_ccw = 1, s.colormask = 1;
    s.back_own = 1, s.back_object = SGX535_ISP_LINETRI;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.two_sided && w.ispb == 0x40 &&
          w.bf_ispb == 0x40);
    s.colormask = 15, s.offset = 1, s.offset_factor = 1, s.offset_units = 2;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispb == 0x001100f0u &&
          w.bf_ispb == 0x001100f0u);

    /* with a stencil test the object differs but the stencil does not: ISPC and BF-ISPC are
     * the stencil's, the references too; both together: the existing two-sided words plus the
     * objects */
    s = cases[6].state; /* "stencil less replace": ref 0x40, ISPA 0x00400340 */
    s.object = SGX535_ISP_LINETRI, s.back_own = 1, s.back_object = SGX535_ISP_TRIANGLES;
    s.front_ccw = 1;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.two_sided && w.has_ispc &&
          w.ispa == 0x00400b40u && w.ispc == 0x0202ffffu && w.bf_ispa == 0x00428b40u &&
          w.bf_ispc == 0x0202ffffu);
    s = cases[9].state; /* "two-sided refs": ISPA 0x00400b22, BF-ISPA 0x00400b11 */
    s.object = SGX535_ISP_POINTTRI, s.width = 1, s.back_own = 1;
    s.back_object = SGX535_ISP_LINETRI, s.back_width = 0;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.ispa == (0x00400b22u | 5u << 15) &&
          w.bf_ispa == (0x00400b11u | 6u << 15 | 1u << 28) && w.ispc == 0x0e02ffffu);
}

/* The SGX545's words are the SGX535's but for a line's and a point's width, in ISPB 15:8 in
 * sixteenths, and the back face's ISPB, always the front's. */
static void sgx545(void)
{
    struct sgx535_isp_words w, x;
    struct sgx535_isp_state s;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(sgx535_isp_words(SGX_USE_SGX545, &cases[i].state, &w));
        x = cases[i].words;
        if (cases[i].state.offset) /* on, in place of the two fields */
            x.ispb = (x.ispb & ~UINT32_C(0x1ff8000)) | 1u << 23;
        x.bf_ispb = x.two_sided ? x.ispb : 0;
        CHECK(w.ispa == x.ispa && w.ispb == x.ispb && w.ispc == x.ispc);
        CHECK(w.bf_ispa == x.bf_ispa && w.bf_ispb == x.bf_ispb && w.bf_ispc == x.bf_ispc);
    }
    s = cases[3].state; /* depth test off */
    s.object = SGX535_ISP_LINES;
    for (unsigned width = 0; width < 16; width++) {
        s.width = (uint8_t)width;
        CHECK(sgx535_isp_words(SGX_USE_SGX545, &s, &w) && w.ispa == 0x01d08200u && !w.two_sided);
        CHECK(w.ispb == (0xf0u | (width == 15 ? 255u : 16u * (width + 1u)) << 8));
    }
    /* each face its own object and width; a triangle has none */
    s.front_ccw = 1, s.object = SGX535_ISP_LINETRI, s.width = 2;
    s.back_own = 1, s.back_object = SGX535_ISP_TRIANGLES;
    CHECK(sgx535_isp_words(SGX_USE_SGX545, &s, &w) && w.two_sided);
    CHECK(w.ispa == 0x01d00a00u && w.ispb == 0xf0 && w.bf_ispa == 0x01d28b00u &&
          w.bf_ispb == 0x30f0);
    /* a program that discards: pass 4 for triangles, 2 where it blends; one that hands back a depth:
     * pass 5, but not for the edges or corners of a polygon mode */
    for (uint32_t pass = 0; pass < 8; pass++)
        for (uint32_t object = 0; object < 7; object++) {
            const bool form = pass == 2 || pass == 4 ? object == SGX535_ISP_TRIANGLES
                              : pass == 5            ? object < SGX535_ISP_LINETRI
                                                     : true;
            s = cases[3].state, s.pass_type = (uint8_t)pass, s.object = (uint8_t)object;
            CHECK(sgx535_isp_words(SGX_USE_SGX545, &s, &w) == form);
            CHECK(!form || w.ispa == (0x01d00200u | pass << 25 | object << 15));
            /* a program that answers the test itself is not counted */
            s.vistest = 1;
            CHECK(sgx535_isp_words(SGX_USE_SGX545, &s, &w) == (form && pass < 2));
            s.vistest = 0;
            /* the other face an outline: neither pass knows it */
            s.back_own = 1, s.back_object = SGX535_ISP_LINETRI;
            CHECK(sgx535_isp_words(SGX_USE_SGX545, &s, &w) ==
                  (form && pass != 2 && pass != 4 && pass != 5));
        }
}

/* The object that counts for a draw whose program answers the test: the draw's test, nothing
 * written; every stencil passes where a failed test of either face changes one, and every depth where
 * the program gives its own. */
static void counting(void)
{
    struct sgx535_isp_state s = {.vistest = 3,
                                 .pass_type = 4,
                                 .colormask = 15,
                                 .depth_test = 1,
                                 .depth_write = 1,
                                 .depth_func = LESS,
                                 .offset = 1,
                                 .stencil_test = 1,
                                 .front = FACE(EQUAL, 5, 0xff, 0xff, KEEP, KEEP, REPLACE),
                                 .back = FACE(EQUAL, 5, 0xff, 0xff, KEEP, KEEP, REPLACE)};
    struct sgx535_isp_words w;
    for (unsigned i = 0; i < 16; i++) {
        /* the operation of a failed stencil or depth test, of the front or the back face, with a
         * write mask or without one */
        struct sgx535_isp_state draw = s;
        struct sgx535_isp_stencil *face = i & 1u ? &draw.back : &draw.front;
        *(i & 2u ? &face->zfail : &face->fail) = i & 4u ? REPLACE : KEEP;
        face->write_mask = i & 8u ? 0xff : 0;
        const bool all = (i & 12u) == 12u;
        const bool own_depth = i & 1u;
        const struct sgx535_isp_state c = sgx535_isp_counting(&draw, own_depth);
        CHECK(c.front.func == (all ? ALWAYS : EQUAL) && c.back.func == c.front.func);
        CHECK(c.front.ref == 5 && c.back.ref == 5 && c.front.value_mask == 0xff);
        CHECK(c.vistest == 3 && c.depth_test && c.offset);
        CHECK(c.depth_func == (own_depth ? ALWAYS : LESS));
        CHECK(!c.pass_type && !c.depth_write && !c.colormask && c.no_color);
        CHECK(sgx535_isp_words(SGX_USE_SGX545, &c, &w) && (w.ispb & 15u) == (8u | 2u));
        CHECK((w.ispa >> 25 & 7u) == 0 && w.ispa >> 21 & 1u && w.has_ispc);
        const uint32_t isp[6] = {w.ispa, w.ispb, w.ispc, w.bf_ispa, w.bf_ispb, w.bf_ispc};
        CHECK(!sgx535_isp_writes_zs(isp, w.two_sided ? 0x3fu : 7u));
    }
}

/* Whole units, a part counted as one, in 24 bits of the object's ISPA; the factor as it is. */
static void sgx545_offset(void)
{
    static const struct {
        float units;
        uint32_t whole, ispa;
    } rows[] = {{0, 0, 0x0e000000},
                {1, 64, 0x0e000040},
                {-1, 0xffffffc0, 0x0effffc0},
                {0.1f, 7, 0x0e000007},
                {-0.1f, 0xfffffff9, 0x0efffff9},
                {-150, 0xffffda80, 0x0effda80},
                {2.5f, 160, 0x0e0000a0},
                {8388607, 0x7fffff, 0x0e7fffff},
                {1e30f, 0x7fffff, 0x0e7fffff},
                {-1e30f, 0xff800001, 0x0e800001}};
    static const float factor = -2.5f;
    uint32_t w[SGX545_ISP_OFFSET_WORDS], bits;
    memcpy(&bits, &factor, 4);
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        sgx545_isp_offset(factor, rows[i].units, w);
        CHECK(w[0] == rows[i].whole && w[1] == bits && !w[2]);
        CHECK(sgx545_isp_offset_object(w) == rows[i].ispa);
    }
}

static void refusals(void)
{
    struct sgx535_isp_state s = {DEPTH(LESS, 1), .colormask = 15};
    struct sgx535_isp_words w;
    s.offset = 1, s.offset_factor = NAN;
    CHECK(!sgx535_isp_words(SGX_USE_SGX535, &s, &w));
    s.offset_factor = 16; /* clamped, not refused (EMGD clamps) */
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && (w.ispb >> 20 & 31u) == 15u);
    s.offset_factor = -1e30f;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && (w.ispb >> 20 & 31u) == 16u);
    /* Units: truncated toward zero and clamped to the five-bit field (chosen;
     * not refused). */
    {
        static const struct {
            float units;
            uint32_t field;
        } units[] = {{0.9f, 0},    {-0.9f, 0}, {1.9f, 1},    {-1.9f, 31},    {15, 15},
                     {15.9f, 15},  {16, 15},   {1e30f, 15},  {INFINITY, 15}, {-16, 16},
                     {-16.5f, 16}, {-17, 16},  {-1e30f, 16}, {-INFINITY, 16}};
        s.offset_factor = 0;
        for (unsigned i = 0; i < sizeof(units) / sizeof(units[0]); i++) {
            s.offset_units = units[i].units;
            CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) &&
                  (w.ispb >> 15 & 31u) == units[i].field && (w.ispb >> 20 & 31u) == 0);
        }
        s.offset_units = NAN;
        CHECK(!sgx535_isp_words(SGX_USE_SGX535, &s, &w));
        s.offset_units = 0;
    }
    s.offset = 0, s.depth_func = 8;
    CHECK(!sgx535_isp_words(SGX_USE_SGX535, &s, &w));
    s.depth_func = LESS, s.stencil_test = 1, s.back.zpass = 8;
    CHECK(!sgx535_isp_words(SGX_USE_SGX535, &s, &w));
    CHECK(!sgx535_isp_words(SGX_USE_SGX535, NULL, &w) &&
          !sgx535_isp_words(SGX_USE_SGX535, &s, NULL));
}

/* Whether the emitted words use depth or stencil (a Z-free frame's test): each EMGD row, a test
 * without a depth write, a write under ALWAYS, the test on at ALWAYS without a write, stencil, a
 * mode-only two-sided pair with and without its back face's words, the draw-mask object, and a
 * word a group leaves out. */
static bool uses(const struct sgx535_isp_state *s)
{
    struct sgx535_isp_words w;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, s, &w));
    const uint32_t isp[6] = {w.ispa, w.ispb, w.ispc, w.bf_ispa, w.bf_ispb, w.bf_ispc};
    return sgx535_isp_uses_zs(isp, 3u | (w.has_ispc ? 4u : 0) | (w.two_sided ? 0x38u : 0));
}
static void zs_use(void)
{
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct sgx535_isp_state *s = &cases[i].state;
        CHECK(uses(s) ==
              ((s->depth_test && (s->depth_func != ALWAYS || s->depth_write)) || s->stencil_test));
    }
    struct sgx535_isp_state s = {.colormask = 15};
    CHECK(!uses(&s));
    s.depth_write = 1; /* st leaves the write off with the test; without the test it is no write */
    CHECK(!uses(&s));
    s.depth_test = 1, s.depth_func = ALWAYS;
    CHECK(uses(&s));
    s.depth_write = 0;
    CHECK(!uses(&s));
    s.depth_func = LESS;
    CHECK(uses(&s));
    s.depth_test = 0, s.stencil_test = 1;
    s.front = s.back = (struct sgx535_isp_stencil)FACE(ALWAYS, 0, 0xff, 0, KEEP, KEEP, KEEP);
    CHECK(uses(&s));
    s.stencil_test = 0, s.back_own = 1, s.back_object = SGX535_ISP_LINETRI;
    struct sgx535_isp_words w;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.two_sided && (w.bf_ispa & (1u << 8)) &&
          !uses(&s));
    /* the same pair sent without its back face: that face's words are the group's */
    const uint32_t pair[6] = {w.ispa, w.ispb, w.ispc, w.bf_ispa, w.bf_ispb, w.bf_ispc};
    CHECK(sgx535_isp_uses_zs(pair, 3u) && sgx535_isp_uses_zs(pair, 7u));
    const uint32_t mask[6] = {0x07f00300, 0xf0, 1u << 25};
    CHECK(!sgx535_isp_uses_zs(mask, 7u));
    CHECK(sgx535_isp_uses_zs(mask, 3u) && sgx535_isp_uses_zs(mask, 6u));
}

/* Whether the emitted words may write depth or stencil (an unchanged-planes job's test): a depth
 * write under any compare, a test without one, stencil ops under a write mask, KEEP alone or a
 * zero mask (no write), each op on its own, the back face of a two-sided pair, the draw-mask
 * object, and a word a group leaves out. */
static bool writes(const struct sgx535_isp_state *s)
{
    struct sgx535_isp_words w;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, s, &w));
    const uint32_t isp[6] = {w.ispa, w.ispb, w.ispc, w.bf_ispa, w.bf_ispb, w.bf_ispc};
    return sgx535_isp_writes_zs(isp, 3u | (w.has_ispc ? 4u : 0) | (w.two_sided ? 0x38u : 0));
}
static void zs_write(void)
{
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct sgx535_isp_state *s = &cases[i].state;
        const struct sgx535_isp_stencil *f = &s->front, *b = &s->back;
        const bool stencil =
            s->stencil_test && ((f->write_mask && (f->fail | f->zfail | f->zpass)) ||
                                (b->write_mask && (b->fail | b->zfail | b->zpass)));
        CHECK(writes(s) == ((s->depth_test && s->depth_write) || stencil));
    }
    struct sgx535_isp_state s = {.colormask = 15, .depth_test = 1, .depth_func = LESS};
    CHECK(!writes(&s)); /* glDepthMask(GL_FALSE): the test reads, nothing writes */
    s.depth_write = 1;
    CHECK(writes(&s));
    s.depth_func = ALWAYS;
    CHECK(writes(&s));
    s.depth_test = 0; /* no test, no write */
    CHECK(!writes(&s));
    s.stencil_test = 1;
    s.front = s.back = (struct sgx535_isp_stencil)FACE(ALWAYS, 0, 0xff, 0xff, KEEP, KEEP, KEEP);
    CHECK(!writes(&s)); /* KEEP everywhere */
    s.front.zpass = s.back.zpass = REPLACE;
    CHECK(writes(&s));
    s.front.write_mask = s.back.write_mask = 0;
    CHECK(!writes(&s)); /* a zero write mask */
    s.front.write_mask = s.back.write_mask = 0x01;
    CHECK(writes(&s));
    s.front.zpass = s.back.zpass = KEEP, s.front.fail = s.back.fail = REPLACE;
    CHECK(writes(&s));
    s.front.fail = s.back.fail = KEEP, s.front.zfail = s.back.zfail = REPLACE;
    CHECK(writes(&s));
    /* two-sided: only the hardware's back face (BF-ISPC) writes */
    s.front.zfail = s.back.zfail = KEEP;
    sgx535_isp_main_face(&s) == &s.front ? (void)(s.back.zpass = REPLACE)
                                         : (void)(s.front.zpass = REPLACE);
    struct sgx535_isp_words w;
    CHECK(sgx535_isp_words(SGX_USE_SGX535, &s, &w) && w.two_sided && writes(&s));
    const uint32_t pair[6] = {w.ispa, w.ispb, w.ispc, w.bf_ispa, w.bf_ispb, w.bf_ispc};
    /* sent without its back face: that face is the group's */
    CHECK(sgx535_isp_writes_zs(pair, 7u));
    struct sgx535_isp_words main_only = w;
    main_only.bf_ispc &= ~0x01ff0000u; /* the back face's ops KEEP: nothing writes */
    const uint32_t kept[6] = {main_only.ispa,    main_only.ispb,    main_only.ispc,
                              main_only.bf_ispa, main_only.bf_ispb, main_only.bf_ispc};
    CHECK(!sgx535_isp_writes_zs(kept, 0x3fu));
    const uint32_t mask[6] = {0x07f00300, 0xf0, 1u << 25};
    CHECK(!sgx535_isp_writes_zs(mask, 7u));
    CHECK(sgx535_isp_writes_zs(mask, 3u) && sgx535_isp_writes_zs(mask, 6u));
}

int main(void)
{
    emgd_words();
    winding();
    pass_types();
    main_face();
    vistest();
    objects();
    outlines();
    sgx545();
    sgx545_offset();
    counting();
    refusals();
    zs_use();
    zs_write();
    printf("PASS: sgx535 ISP words (%lu checks, %zu EMGD draws)\n", checks,
           sizeof(cases) / sizeof(cases[0]));
    return 0;
}
