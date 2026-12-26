// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_MESH_H
#define SGX535_MESH_H
#include "sgx535_engine121.h"
#include <stdint.h>

/* A draw's request: the state every frame's constant words and each draw's programs follow from
 * (sgx535_scene.h). No target and no program has more than one sample, so none is named. */

/* Each vertex's four position words are clip x, y, z, w, any finite values. The MTE applies the
 * window's viewport, clips (W may be zero or negative) and culls (cull). The mask and the clear are
 * window-space draws of the frame's own. */
#define SGX535_WINDOW_MESH_CLIP_VERSION 17u
#define SGX535_WINDOW_MESH_PROFILE 13u
#define SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION 6u

/* The one order: a triangle list whose every index equals its ordinal. */
#define SGX535_WINDOW_MESH_DEINDEXED 2u
/* The interpolation of a request. NO_INPUT: the geometry holds positions only and the solid program
 * writes the uniforms. FLAT_REPLICATED: the MTE's flat shading (SHADE 3) takes the triangle's last
 * vertex's colour. */
#define SGX535_WINDOW_MESH_NO_INPUT 0u
#define SGX535_VARYING_SMOOTH 1u
#define SGX535_VARYING_FLAT_REPLICATED 2u
/* The MTE's CULLMODE, the window-space winding it culls (in the target's
 * orientation, viewport y scale negative). */
enum sgx535_window_mesh_cull {
    SGX535_WINDOW_MESH_CULL_NONE = 0,
    SGX535_WINDOW_MESH_CULL_CW = 1,
    SGX535_WINDOW_MESH_CULL_CCW = 2
};
/* A window of upper-left origin, half-pixel centres and the bottom edge rule, whose viewport is
 * (w/2, -h/2, 1/2) + (w/2, h/2, 1/2). */
struct sgx535_window_mesh_request {
    uint32_t version, profile, core_id, revision, width, height;
    uint32_t order, interpolation;
    uint32_t reserved[3];
    /* Interpolation NO_INPUT selects the solid program, which reads exactly these
     * SGX535_WINDOW_SOLID_UNIFORMS words; the colour program reads none. SA0 is reserved, so
     * uniform i sits in SA i+1. */
    const uint32_t *uniforms;
    uint32_t uniform_word_count;
    uint32_t cull; /* enum sgx535_window_mesh_cull */
};
struct sgx535_window_mesh_background_request {
    uint32_t version, packed_background_argb, reserved[2];
    struct sgx535_window_mesh_request foreground;
};
#define SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION 4u
/* The one depth layout of the GPU paths (packed 24-bit depth, 8-bit stencil). */
enum sgx535_depth_format { SGX535_DEPTH_D24S8 = 2 };
struct sgx535_depth_window_mesh_request {
    /* no_depth 1: the frame has no depth attachment; every fragment passes and nothing is
     * written. */
    uint32_t version, format, no_depth, reserved;
    struct sgx535_window_mesh_background_request scene;
};
#endif
