// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_isp_words.h"

#include <math.h>
#include <string.h>

_Static_assert(sizeof(struct sgx535_isp_state) == 2u * sizeof(float) + 32u, "no unnamed bytes");

#define ISPA_ALWAYS 7u
#define ISPA_NO_TAG_WRITE (1u << 21)
#define ISPA_NO_DEPTH_WRITE (1u << 20)
#define ISPA_TWO_SIDED (1u << 11)
#define ISPA_B_PRESENT (1u << 9)
#define ISPA_C_PRESENT (1u << 8)
#define SGX545_ISPB_OFFSET (1u << 23)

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
 * back state there, BF-ISPA its front (EMGD, CCW front faces); CW front faces swap them. */
const struct sgx535_isp_stencil *sgx535_isp_main_face(const struct sgx535_isp_state *state)
{
    return state->front_ccw ? &state->back : &state->front;
}

/* A line's or point's width: ISPA 31:28 in pixels less one, or on the SGX545 ISPB 15:8 in
 * sixteenths, 255 at the most. */
static uint32_t width_a(enum sgx_use_core core, uint32_t width)
{
    return core == SGX_USE_SGX535 ? width << 28 : 0u;
}
static uint32_t width_b(enum sgx_use_core core, uint32_t object, uint32_t width)
{
    if (core == SGX_USE_SGX535 || object == SGX535_ISP_TRIANGLES)
        return 0;
    return (width < 15u ? 16u * (width + 1u) : 255u) << 8;
}
/* On the SGX545 a program that answers the test runs in pass 4, or 2 where it blends, for triangles
 * alone, and in pass 5 where it hands back a depth: its own, or the one that a line, a point or a
 * sprite has. Not known: any of them for the edges or corners that a polygon mode draws. */
static bool sgx545_has_form(const struct sgx535_isp_state *s)
{
    const bool edges = s->object >= SGX535_ISP_LINETRI || (s->back_own && s->back_object);
    /* the counters stay at 0 for a program that answers the test itself */
    if (s->vistest && s->pass_type > 1u)
        return false;
    if (s->pass_type == 5u)
        return !edges;
    return (s->pass_type != 2u && s->pass_type != 4u) || (!s->object && !edges);
}

struct sgx535_isp_state sgx535_isp_counting(const struct sgx535_isp_state *state, bool own_depth)
{
    struct sgx535_isp_state s = *state;
    struct sgx535_isp_stencil *const face[2] = {&s.front, &s.back};
    bool changes = false;
    for (unsigned i = 0; i < 2; i++)
        changes |= face[i]->write_mask && (face[i]->fail || face[i]->zfail);
    for (unsigned i = 0; i < 2; i++) {
        face[i]->func = changes ? 7u : face[i]->func;
        face[i]->fail = face[i]->zfail = face[i]->zpass = 0;
    }
    s.depth_func = own_depth ? 7u : s.depth_func;
    s.depth_write = s.pass_type = s.colormask = 0;
    s.no_color = 1;
    return s;
}

void sgx545_isp_offset(float factor, float units, uint32_t words[SGX545_ISP_OFFSET_WORDS])
{
    const float most = 8388607.0f; /* 24 bits with a sign */
    const float steps = units * 64.0f;
    const float u = steps < -most ? -most : steps > most ? most : steps;
    int32_t whole = (int32_t)u;
    if ((float)whole != u)
        whole += u < 0 ? -1 : 1;
    words[0] = (uint32_t)whole;
    memcpy(&words[1], &factor, 4);
    words[2] = 0;
}

bool sgx535_isp_words(enum sgx_use_core core, const struct sgx535_isp_state *state,
                      struct sgx535_isp_words *words)
{
    const struct sgx535_isp_stencil *main_face, *other_face;
    struct sgx535_isp_words w = {0};
    uint32_t common, ispb;
    if (!state || !words || state->depth_func > 7u || state->pass_type > 7u ||
        state->vistest > 8u ||
        (state->stencil_test && (!stencil_ok(&state->front) || !stencil_ok(&state->back))) ||
        (state->offset && (isnan(state->offset_factor) || isnan(state->offset_units))))
        return false;
    main_face = sgx535_isp_main_face(state);
    other_face = main_face == &state->front ? &state->back : &state->front;
    if (state->width > 15u ||
        (state->back_own && (state->back_object > 15u || state->back_width > 15u)) ||
        (core == SGX_USE_SGX545 && !sgx545_has_form(state)))
        return false;
    /* The faces differ only when the polygon mode does. */
    const uint32_t front_object = state->object & 15u, front_width = state->width;
    const uint32_t back_object = state->back_own ? state->back_object : front_object;
    const uint32_t back_width = state->back_own ? state->back_width : front_width;
    const uint32_t front_obj = front_object << 15 | width_a(core, front_width);
    const uint32_t back_obj = back_object << 15 | width_a(core, back_width);
    const uint32_t front_b = width_b(core, front_object, front_width);
    const uint32_t back_b = width_b(core, back_object, back_width);
    const uint32_t main_obj = main_face == &state->front ? front_obj : back_obj;
    const uint32_t other_obj = main_face == &state->front ? back_obj : front_obj;
    w.has_ispc = state->stencil_test != 0;
    w.two_sided = (w.has_ispc && !same_stencil(&state->front, &state->back)) ||
                  front_obj != back_obj || front_b != back_b;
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
    if (state->offset && core == SGX_USE_SGX545) {
        ispb |= SGX545_ISPB_OFFSET;
    } else if (state->offset) {
        /* No libm: the DDX and the tests link none. */
        float f = state->offset_factor, u = state->offset_units;
        f = f < -16.0f ? -16.0f : f > 15.0f ? 15.0f : f;
        u = u < -16.0f ? -16.0f : u > 15.0f ? 15.0f : u;
        ispb |= ((uint32_t)(int)f & 31u) << 20 | ((uint32_t)(int)u & 31u) << 15;
    }
    w.ispa = common | (w.has_ispc ? main_face->ref : 0u);
    w.ispb = ispb | (main_face == &state->front ? front_b : back_b);
    if (w.has_ispc)
        w.ispc = ispc(main_face);
    if (w.two_sided) {
        /* On the SGX535 full-mask two-sided stencil uses the captured BF-ISPB without UPASSCTL;
         * partial masks retain it. A mode-only two-sided object instead copies ISPB
         * and carries BF-ISPA's C-present bit with BF-ISPC ALWAYS and zero masks
         * (HW-RASTER-005). Both faces keep their own object and width. */
        w.bf_ispa =
            (common & ~(UINT32_C(0xf) << 28 | UINT32_C(0xf) << 15)) | other_obj |
            (w.has_ispc ? other_face->ref : ISPA_C_PRESENT); /* mode alone: EMGD's C present */
        w.bf_ispb = ispb | (main_face == &state->front ? back_b : front_b);
        if (core == SGX_USE_SGX535 && w.has_ispc && (state->colormask & 15u) == 15u)
            w.bf_ispb &= ~UINT32_C(0xf0);
        w.bf_ispc = w.has_ispc ? ispc(other_face) : 7u << 25; /* mode alone: ALWAYS, masks 0 */
    }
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
static bool any_face(const uint32_t *isp, uint32_t groups,
                     bool (*face)(uint32_t ispa, bool has_ispc, uint32_t ispc))
{
    if (!(groups & 1u) || ((isp[0] & ISPA_TWO_SIDED) && !(groups & 8u)))
        return true;
    return face(isp[0], groups & 4u, isp[2]) ||
           ((groups & 8u) && face(isp[3], groups & 32u, isp[5]));
}
bool sgx535_isp_writes_zs(const uint32_t *isp, uint32_t groups)
{
    return any_face(isp, groups, face_writes_zs);
}
bool sgx535_isp_uses_zs(const uint32_t *isp, uint32_t groups)
{
    return any_face(isp, groups, face_uses_zs);
}
