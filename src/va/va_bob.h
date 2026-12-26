// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_VA_BOB_H
#define POULSBACK_VA_BOB_H

/* Bob deinterlacing on the 3D core
 * (docs/internals/video/va-driver.md#video-processing-deinterlacing), one plane per pass: the
 * source plane is read as a field view (every second row, at twice the pitch) with two NEAREST taps
 * per pixel, one from each neighbouring row, which the program averages. No libva or Mesa types
 * here. */

#include <stdbool.h>
#include <stdint.h>

/* Y at 0 and UV at chroma_offset, both at stride. */
struct pb_va_bob_surface {
    uint32_t stride;
    uint32_t chroma_offset;
    uint32_t width; /* in pixels, as height */
    uint32_t height;
};

/* SRC's region (x, y, width, height) into OUT at (0, 0). field: 0 top, 1 bottom. copy: no filter,
 * the region is read row by row. */
struct pb_va_bob_job {
    struct pb_va_bob_surface src;
    struct pb_va_bob_surface out;
    uint32_t x, y, width, height;
    uint8_t field;
    bool copy;
};

#define PB_VA_BOB_MIN_WIDTH 2u
#define PB_VA_BOB_MIN_HEIGHT 3u
/* MONO8 and MONO16 stride targets: LINESTRIDE reaches 2048 pixels. */
#define PB_VA_BOB_MAX_STRIDE 2048u

/* Whether the draw takes JOB: strides a multiple of 4 and at most PB_VA_BOB_MAX_STRIDE; the region
 * inside SRC and no larger than OUT, at least the minimum size, X a multiple of 4 (the texture base
 * is 4-byte aligned on both planes), Y too (both planes keep their field parity). A width that is
 * no multiple of 4 must be OUT's whole width: the targets store pixel pairs, so a pass writes each
 * row up to the next multiple of 4 bytes, into OUT's row padding. */
bool pb_va_bob_job_valid(const struct pb_va_bob_job *job);

#define PB_VA_BOB_MAX_QUADS 3u

/* Output rows [y0, y1) over the whole plane width, with each tap's t at both edges, normalized to
 * the view's height. */
struct pb_va_bob_quad {
    float y0, y1;
    float t0[2]; /* TC0.t at y0, y1 */
    float t1[2]; /* TC1.t at y0, y1 */
};

/* The view and the target: byte offsets in their BOs, sizes in texels and pixels, pitch and stride
 * in bytes. */
struct pb_va_bob_plane {
    uint32_t view_offset, view_width, view_height, view_pitch;
    uint32_t target_offset, target_width, target_height, target_stride;
    uint32_t quad_count;
    struct pb_va_bob_quad quad[PB_VA_BOB_MAX_QUADS];
};

/* False when the job is not valid. */
bool pb_va_bob_plane(const struct pb_va_bob_job *job, bool chroma, struct pb_va_bob_plane *out);

/* Position xyzw, TC0 st, TC1 st. */
void pb_va_bob_vertices(const struct pb_va_bob_plane *plane, uint32_t quad, float out[6][8]);

struct sgx535_fs_epilogue_key;
struct sgx535_render_ir;

/* The epilogue of every VA program: Src into an opaque target, no blending. */
extern const struct sgx535_fs_epilogue_key pb_va_epilogue;

/* Samplers 0 and 1 read the same view (U8 luma, U8U8 chroma) at TC0 and TC1. Each channel is
 * exactly (a + b + 1) >> 1 of the two bytes; luma goes to R, U to B and V to G (MONO8 SRCSEL 1
 * stores R; MONO16 SRCSEL 1 stores B, G). */
int pb_va_bob_ir(bool chroma, struct sgx535_render_ir *out);

#endif
