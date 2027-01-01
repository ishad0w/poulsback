// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_TEXTURE_WORDS_H
#define SGX535_TEXTURE_WORDS_H

#include "sgx535_texture_layout.h"
#include "sgx_texture_words.h"

/* The texture words of an SGX535 (DOUTT0-2, WORD[3] 0): a pixel PDS issue or a dependent smp's SA
 * triple carries them, for a texture stored as sgx535_texture_layout says and a sampler
 * (docs/hardware/3d.md#texture-memory). The words follow EMGD's where EMGD follows GL; where it
 * departs, GL: the LOD clamp counts from the first level sampled. */

enum sgx535_texture_wrap {
    SGX535_WRAP_REPEAT,
    SGX535_WRAP_MIRRORED_REPEAT,
    SGX535_WRAP_CLAMP_TO_EDGE
};
enum sgx535_texture_filter { SGX535_FILTER_NEAREST, SGX535_FILTER_LINEAR };
enum sgx535_texture_mip_filter { SGX535_MIP_NONE, SGX535_MIP_NEAREST, SGX535_MIP_LINEAR };

struct sgx535_texture_sampler {
    uint8_t wrap[3]; /* s, t, r (r only for 3D) */
    uint8_t min_filter, mag_filter, mip_filter;
    uint8_t max_anisotropy; /* 0 or 1: off; 2, 4, 8, 16 */
    uint8_t srgb;           /* the view's format is sRGB: decode on sampling (GAMMA) */
    float lod_bias;         /* the sampler's and the texture unit's, in levels */
    float min_lod;          /* its whole part rebases the first level, as EMGD */
};

/* The levels sampled (Gallium's view: BASE_LEVEL and MAX_LEVEL within the
 * stored chain) and, for RGBA16F/32F, the plane. */
struct sgx535_texture_view {
    uint32_t first_level, last_level;
    uint32_t plane;
};

/* The bits of WORDS' filters in word 0. An SGX545's rows have one filter, and their pitch lies in
 * the bits of the other. */
static inline uint32_t sgx535_texture_word0_filters(const struct sgx_texture_words *words)
{
    return words->word[1] >> 29 == SGX545_TEXTYPE_ROWS ? UINT32_C(3) << 12 : UINT32_C(0xf) << 10;
}

/* Word 0 of a chain's WORDS for level 0 alone, read in USE without the unit's decode or
 * filter: GAMMA, the filters, the mip filter and MIPMAPCLAMP clear. */
static inline uint32_t sgx535_texture_word0_level0(const struct sgx_texture_words *words)
{
    const uint32_t levels =
        words->word[1] >> 29 == SGX545_TEXTYPE_ROWS ? 0u : UINT32_C(0xf) << 17 | UINT32_C(1) << 9;
    return words->word[0] & ~(UINT32_C(1) << 27 | levels | sgx535_texture_word0_filters(words));
}

/* Word 0 of WORDS whose texels USE decodes: GAMMA clear, and without FILTERED both filters, too. */
static inline uint32_t sgx535_texture_word0_decoded(const struct sgx_texture_words *words,
                                                    bool filtered)
{
    return words->word[0] &
           ~(UINT32_C(1) << 27 | (filtered ? 0u : sgx535_texture_word0_filters(words)));
}

/* The levels by which SAMPLER's MIN_LOD moves the first level of VIEW's words where more than one
 * is left, else 0: then every LOD reads the one. For a view that sgx535_texture_words takes. */
uint32_t sgx535_texture_rebase(const struct sgx535_texture_layout *layout,
                               const struct sgx535_texture_sampler *sampler,
                               const struct sgx535_texture_view *view);

/* *WORD0 for a read at an explicit LOD of words moved by REBASE levels, or whose bias is lower by
 * ROWS eighths (sgx535_texture_rows_bias). The unit takes max(LOD + bias, 0) from the words' first
 * level. An implicit LOD is less by REBASE, as that level is smaller, but an explicit one is not,
 * so the bias is; nor does an explicit LOD count sides. False when the field has no such bias. */
static inline bool sgx535_texture_word0_explicit(uint32_t *word0, uint32_t rebase, uint32_t rows)
{
    const uint32_t bias = (*word0 >> 21 & 63u) + rows;
    if (bias < 8u * rebase || bias - 8u * rebase > 63u)
        return false;
    *word0 = (*word0 & ~(UINT32_C(63) << 21)) | (bias - 8u * rebase) << 21;
    return true;
}

/* Lowers the LOD bias of WORDS, which name one level in rows under two filters, so that the unit
 * changes from one to the other near GL's LOD of 0, and returns by how many eighths; 0 for any
 * other words (docs/internals/mesa/resources.md#two-filters-over-rows). */
uint32_t sgx535_texture_rows_bias(struct sgx_texture_words *words);

/* The texel format that WORDS name (enum sgx535_texture_hw_format). */
static inline uint32_t sgx535_texture_words_format(const struct sgx_texture_words *words)
{
    return words->word[1] >> 24 & 31u;
}

/* The LOD bias that an SGX535's WORDS hold, in eighths of a level above -31. */
static inline uint32_t sgx535_texture_words_bias(const struct sgx_texture_words *words)
{
    return words->word[0] >> 21 & 63u;
}

/* Makes the magnification filter of WORDS, which is NEAREST, LINEAR. */
static inline void sgx535_texture_words_magnify_linear(struct sgx_texture_words *words)
{
    words->word[0] |= (uint32_t)SGX535_FILTER_LINEAR << 12;
}

/* What the words of either core say alike: the first and the last level read, FIRST moved by the
 * whole part of MIN_LOD, and word 0's bits 16:0, the anisotropy, the filters and the address modes.
 * INVALID: no such level, plane, filter or wrap. */
struct sgx535_texture_shared {
    uint32_t first, last, word0;
};
enum sgx535_texture_status sgx535_texture_words_shared(const struct sgx535_texture_layout *layout,
                                                       const struct sgx535_texture_sampler *sampler,
                                                       const struct sgx535_texture_view *view,
                                                       struct sgx535_texture_shared *out);

/* LOD_BIAS as a field of the words: in eighths of a level above LEAST, held between LEAST and
 * MOST. */
uint32_t sgx535_texture_bias(float lod_bias, int least, int most);

/* DOUTT0-2 for a texture whose storage starts at ADDRESS (its GPU byte address, 4-byte aligned).
 * The 1x1 last level of a U8 chain whose largest side is its own (2D: not square) has the words of
 * a 1x1 B8G8R8A8 texture whose R byte is the texel (docs/hardware/3d.md#texture-memory); word 1
 * names that format.
 *
 * Refused: a level or plane the layout lacks, a cube from a level above 0, a stride texture over
 * several levels (a stride surface is one level; USE picks it), anisotropy above 16, an sRGB view
 * of that last level (SL8: not covered). An explicit-pitch layout (sgx535_texture_layout_pitched)
 * carries its pitch in DOUTT0 in place of the address modes; refused there: any wrap but
 * CLAMP_TO_EDGE on s or t. */
enum sgx535_texture_status sgx535_texture_words(const struct sgx535_texture_layout *layout,
                                                const struct sgx535_texture_sampler *sampler,
                                                const struct sgx535_texture_view *view,
                                                uint32_t address, struct sgx_texture_words *words);

#endif
