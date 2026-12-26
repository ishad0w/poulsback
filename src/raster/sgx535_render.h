// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_RENDER_H
#define SGX535_RENDER_H

#include "sgx535_fs.h"

/* Render's premultiplied Src/Over family. Source coordinates occupy TC0, mask coordinates TC1. A
 * solid's four components are uniform words 0..3. Texture descriptors use nearest filtering and
 * clamp-to-edge; the IR supplies repeat or transparent-outside semantics before composition.
 *
 * The YUV sources are video frames decoded to opaque RGB from the key's matrix, BT.601 or BT.709
 * limited range: Src, no mask and Pad only, every sampler read at TC0. Planar reads three U8
 * samplers (Y, U, V), so chroma at half the luma size replicates by the sampler. YUY2 and UYVY read
 * sampler 0, a B8G8R8A8 texture of half the luma width (one texel per two pixels); the draw
 * supplies its width as the TEXSIZE constant, and TC0 spans the luma. NV12 reads sampler 0, the
 * luma plane as U8, and sampler 1, the interleaved chroma plane as U88 (U in byte 0, V in byte 1)
 * at half the luma size each way. */
enum sgx535_render_operator { SGX535_RENDER_SRC, SGX535_RENDER_OVER };
enum sgx535_render_source {
    SGX535_RENDER_ARGB,
    SGX535_RENDER_XRGB,
    SGX535_RENDER_SOLID,
    SGX535_RENDER_A8,
    SGX535_RENDER_XBGR,
    SGX535_RENDER_YUV_PLANAR,
    SGX535_RENDER_YUV_YUY2,
    SGX535_RENDER_YUV_UYVY,
    SGX535_RENDER_YUV_NV12
};
enum sgx535_render_matrix { SGX535_RENDER_BT601, SGX535_RENDER_BT709 };
/* Without component alpha a mask contributes only its alpha. An xBGR mask has
 * no alpha, so it uses the same kind as xRGB. */
enum sgx535_render_mask {
    SGX535_RENDER_MASK_NONE,
    SGX535_RENDER_MASK_A8,
    SGX535_RENDER_MASK_ARGB,
    SGX535_RENDER_MASK_XRGB
};
enum sgx535_render_repeat { SGX535_RENDER_NONE, SGX535_RENDER_NORMAL, SGX535_RENDER_PAD };

struct sgx535_render_key {
    uint8_t op, source, mask, source_repeat, mask_repeat, target_opaque;
    uint8_t matrix; /* enum sgx535_render_matrix: YUV sources only */
};

#define SGX535_RENDER_MAX_IR 64u
struct sgx535_render_ir {
    struct sgx535_fs_instruction instruction[SGX535_RENDER_MAX_IR];
    uint32_t count;
    struct sgx535_fs_key key;
};

/* The body of KEY's program: composition and target format are the epilogue the caller links to it.
 * Refuses an unsupported key with SGX535_FS_ERR_ARGUMENT and leaves the output unchanged. */
int sgx535_render_ir(const struct sgx535_render_key *, struct sgx535_render_ir *);

/* Whether a WIDTH x HEIGHT footprint read untransformed at texel (X, Y) stays inside the operand.
 * Every pixel centre then lies in (0, 1) on both axes, so None's coverage is 1 and the
 * clamp-to-edge read is the read Pad makes. */
bool sgx535_render_footprint_inside(int64_t x, int64_t y, int64_t width, int64_t height,
                                    uint32_t width_texels, uint32_t height_texels);

/* KEY with the source's and the mask's None read as Pad where INSIDE says their footprints stay
 * inside: the same bytes without the per-pixel coverage test. */
struct sgx535_render_key sgx535_render_key_inside(const struct sgx535_render_key *key,
                                                  const bool inside[2]);

#endif
