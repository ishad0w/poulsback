// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_isp_words.h"

#include <math.h>

#define ISPA_ALWAYS 7u
#define ISPA_NO_TAG_WRITE (1u << 21)
#define ISPA_NO_DEPTH_WRITE (1u << 20)
#define ISPA_TWO_SIDED (1u << 11)
#define ISPA_B_PRESENT (1u << 9)
#define ISPA_C_PRESENT (1u << 8)

static bool stencil_ok(const struct sgx535_isp_stencil *s)
{
    return s->func <= 7u && s->fail <= 7u && s->zfail <= 7u && s->zpass <= 7u;
}

static uint32_t ispc(const struct sgx535_isp_stencil *s)
{
    return (uint32_t)s->func << 25 | (uint32_t)s->fail << 22 | (uint32_t)s->zfail << 19 |
           (uint32_t)s->zpass << 16 | (uint32_t)s->value_mask << 8 | s->write_mask;
}

/* ISPC holds every field of a face but the reference. */
static bool same_stencil(const struct sgx535_isp_stencil *a, const struct sgx535_isp_stencil *b)
{
    return ispc(a) == ispc(b) && a->ref == b->ref;
}

/* The window's y flip turns GL's front faces into the hardware's back faces: ISPA takes GL's
 * back state there, BF-ISPA its front (EMGD, CCW front faces); CW front faces swap them, and so
 * does bottom_up (never with a front_ccw that already carries the FBO flip, as st's does). */
const struct sgx535_isp_stencil *sgx535_isp_main_face(const struct sgx535_isp_state *state)
{
    return (state->bottom_up != 0) == (state->front_ccw != 0) ? &state->front : &state->back;
}

bool sgx535_isp_words(const struct sgx535_isp_state *state, struct sgx535_isp_words *words)
{
    const struct sgx535_isp_stencil *main_face, *other_face;
    struct sgx535_isp_words w = {0};
    uint32_t common, ispb;
    if (!state || !words || state->depth_func > 7u || state->pass_type > 7u ||
        state->vistest > 8u || state->cull > SGX535_CULL_BOTH || state->cull == SGX535_CULL_BOTH ||
        (state->stencil_test && (!stencil_ok(&state->front) || !stencil_ok(&state->back))) ||
        (state->offset && (isnan(state->offset_factor) || isnan(state->offset_units))))
        return false;
    main_face = sgx535_isp_main_face(state);
    other_face = main_face == &state->front ? &state->back : &state->front;
    if (state->width > 15u ||
        (state->back_own && (state->back_object > 15u || state->back_width > 15u)))
        return false;
    /* The faces differ only when the polygon mode does. */
    const uint32_t front_obj = (uint32_t)(state->object & 15u) << 15 | (uint32_t)state->width << 28;
    const uint32_t back_obj =
        state->back_own ? (uint32_t)state->back_object << 15 | (uint32_t)state->back_width << 28
                        : front_obj;
    const uint32_t main_obj = main_face == &state->front ? front_obj : back_obj;
    const uint32_t other_obj = main_face == &state->front ? back_obj : front_obj;
    w.has_ispc = state->stencil_test != 0;
    w.two_sided =
        (w.has_ispc && !same_stencil(&state->front, &state->back)) || front_obj != back_obj;
    common = (uint32_t)(state->pass_type & 7u) << 25 |
             (state->depth_test ? state->depth_func : ISPA_ALWAYS) << 22 |
             (state->no_color ? ISPA_NO_TAG_WRITE : 0u) |
             (state->depth_test && state->depth_write ? 0u : ISPA_NO_DEPTH_WRITE) |
             (w.two_sided ? ISPA_TWO_SIDED : 0u) | ISPA_B_PRESENT |
             (w.has_ispc ? ISPA_C_PRESENT : 0u) | main_obj;
    /* ISPB: polygon offset factor 24:20 and units 19:15 (5-bit two's complement), both cast toward
     * zero and clamped to -16..15 (a factor below 1 in size is 0). With the ISP_DBIAS factor adjust
     * at 0 (the launch prefix) a factor field F offsets depth by F x (|dz/dx| + |dz/dy|), linear,
     * both signs; a units field U by U steps in GL's direction. UPASSCTL 7:4 the colour mask as A
     * 8, R 4, G 2, B 1; VISTEST 3 and VISREG 2:0 an occlusion query's counter. */
    ispb = (uint32_t)(state->colormask & 1u) << 6 | (uint32_t)(state->colormask & 2u) << 4 |
           (uint32_t)(state->colormask & 4u) << 2 | (uint32_t)(state->colormask & 8u) << 4 |
           (state->vistest ? 8u | ((state->vistest - 1u) & 7u) : 0u);
    if (state->offset) {
        /* No libm: the DDX and the tests link none. */
        float f = state->offset_factor, u = state->offset_units;
        f = f < -16.0f ? -16.0f : f > 15.0f ? 15.0f : f;
        u = u < -16.0f ? -16.0f : u > 15.0f ? 15.0f : u;
        ispb |= ((uint32_t)(int)f & 31u) << 20 | ((uint32_t)(int)u & 31u) << 15;
    }
    w.ispa = common | (w.has_ispc ? main_face->ref : 0u);
    w.ispb = ispb;
    if (w.has_ispc)
        w.ispc = ispc(main_face);
    if (w.two_sided) {
        /* Full-mask two-sided stencil uses the captured BF-ISPB without UPASSCTL;
         * partial masks retain it. A mode-only two-sided object instead copies ISPB
         * and carries BF-ISPA's C-present bit with BF-ISPC ALWAYS and zero masks
         * (HW-RASTER-005). Both faces keep their own object and width. */
        w.bf_ispa =
            (common & ~(UINT32_C(0xf) << 28 | UINT32_C(0xf) << 15)) | other_obj |
            (w.has_ispc ? other_face->ref : ISPA_C_PRESENT); /* mode alone: EMGD's C present */
        w.bf_ispb = w.has_ispc && (state->colormask & 15u) == 15u ? ispb & ~UINT32_C(0xf0) : ispb;
        w.bf_ispc = w.has_ispc ? ispc(other_face) : 7u << 25; /* mode alone: ALWAYS, masks 0 */
    }
    /* MTE cull (1:0): GL's back with CCW front faces is 1 in the window, its
     * front 2; a CW front or bottom_up reverses them (one flip, see the struct). */
    if (state->cull != SGX535_CULL_NONE)
        w.cull = ((state->cull == SGX535_CULL_BACK) == (state->front_ccw != 0)) !=
                         (state->bottom_up != 0)
                     ? 1u
                     : 2u;
    /* Points have no faces; EMGD's carry CCW all the same (copied for _SPRITES; the two sprite
     * types that fill TC0 are not dropped by it, device-measured). */
    if (state->object >= SGX535_ISP_SPRITE10UV && state->object <= SGX535_ISP_SPRITE01UV)
        w.cull = 2u;
    *words = w;
    return true;
}

/* A face with C present but no ISPC sent counts as using them. ISPA's depth compare is 24:22,
 * ISPC's value mask 15:8 and write mask 7:0. */
static bool face_uses_zs(uint32_t ispa, bool has_ispc, uint32_t ispc)
{
    return (ispa >> 22 & 7u) != ISPA_ALWAYS || !(ispa & ISPA_NO_DEPTH_WRITE) ||
           ((ispa & ISPA_C_PRESENT) && (!has_ispc || (ispc & 0xffffu)));
}
/* A face with C present but no ISPC sent counts as writing. ISPC's stencil ops are 24:16, KEEP
 * 0. */
static bool face_writes_zs(uint32_t ispa, bool has_ispc, uint32_t ispc)
{
    return !(ispa & ISPA_NO_DEPTH_WRITE) ||
           ((ispa & ISPA_C_PRESENT) && (!has_ispc || ((ispc & 0xffu) && (ispc & 0x01ff0000u))));
}
/* The group's own ISPA, or its back face's under a two-sided ISPA sent without one, counts as
 * true. */
static bool any_face(const uint32_t isp[6], uint32_t groups,
                     bool (*face)(uint32_t ispa, bool has_ispc, uint32_t ispc))
{
    if (!(groups & 1u) || ((isp[0] & ISPA_TWO_SIDED) && !(groups & 8u)))
        return true;
    return face(isp[0], groups & 4u, isp[2]) ||
           ((groups & 8u) && face(isp[3], groups & 32u, isp[5]));
}
bool sgx535_isp_writes_zs(const uint32_t isp[6], uint32_t groups)
{
    return any_face(isp, groups, face_writes_zs);
}
bool sgx535_isp_uses_zs(const uint32_t isp[6], uint32_t groups)
{
    return any_face(isp, groups, face_uses_zs);
}
