// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_texture_words.h"

#include <math.h>

/* DOUTT0 address modes (U 8:6, V 5:3, S 2:0). */
enum { MODE_REPEAT = 0, MODE_FLIP = 1, MODE_CLAMP = 2 };

static uint32_t log2_of(uint32_t v)
{
    uint32_t n = 0;
    while (v > 1u) {
        v >>= 1;
        n++;
    }
    return n;
}

static uint32_t level_size(uint32_t size, uint32_t level)
{
    size >>= level;
    return size ? size : 1u;
}

/* One axis's mode; -1: no such wrap. */
static int address_mode(uint8_t wrap)
{
    switch (wrap) {
    case SGX535_WRAP_REPEAT:
        return MODE_REPEAT;
    case SGX535_WRAP_MIRRORED_REPEAT:
        return MODE_FLIP;
    case SGX535_WRAP_CLAMP_TO_EDGE:
        return MODE_CLAMP;
    default:
        return -1;
    }
}

/* MIPMAPCLAMP, the highest LOD sampled counted from the first level: 15 for a
 * texture of one level (and a stride surface), 0 without a mip filter. A
 * chain sampled to its end takes its level count from the first level, as
 * EMGD writes it (64x64: 7); a MAX_LEVEL below the end, the last level. */
static uint32_t lod_clamp(const struct sgx535_texture_layout *layout,
                          const struct sgx535_texture_sampler *sampler, uint32_t first,
                          uint32_t last)
{
    if (layout->levels == 1u || layout->type == SGX535_TEXTYPE_STRIDE)
        return 15u;
    if (sampler->mip_filter == SGX535_MIP_NONE)
        return 0;
    return last == layout->levels - 1u ? layout->levels - first : last - first;
}

/* MIN_LOD's whole part, bounded before the conversion (a float past the integer's range is
 * undefined) and before a sum can wrap */
static uint32_t whole_min_lod(const struct sgx535_texture_sampler *sampler)
{
    return sampler->min_lod >= (float)SGX535_TEXTURE_MAX_LEVELS ? SGX535_TEXTURE_MAX_LEVELS
           : sampler->min_lod > 0.0f                            ? (uint32_t)sampler->min_lod
                                                                : 0u;
}

static uint32_t last_level(const struct sgx535_texture_layout *layout,
                           const struct sgx535_texture_view *view)
{
    return view->last_level < layout->levels ? view->last_level : layout->levels - 1u;
}

uint32_t sgx535_texture_rebase(const struct sgx535_texture_layout *layout,
                               const struct sgx535_texture_sampler *sampler,
                               const struct sgx535_texture_view *view)
{
    const uint32_t rebase = whole_min_lod(sampler);
    return view->first_level + rebase < last_level(layout, view) ? rebase : 0u;
}

/* The levels by which SIDE is short of the next power of two. */
static float short_of_pot(uint32_t side)
{
    uint32_t pot = 1u;
    while (pot < side)
        pot <<= 1;
    return log2f((float)pot / (float)side);
}

uint32_t sgx535_texture_rows_bias(uint32_t words[3])
{
    const uint32_t min = words[0] >> 10 & 3u, mag = words[0] >> 12 & 3u,
                   held = words[0] >> 21 & 63u;
    if (words[1] >> 29 != (uint32_t)SGX535_TEXTYPE_STRIDE || min == mag)
        return 0;
    const float wide = short_of_pot((words[1] >> 12 & 0xfffu) + 1u),
                high = short_of_pot((words[1] & 0xfffu) + 1u),
                eighths = 8.0f * (wide > high ? wide : high);
    /* to the side on which a read at LOD 0 is NEAREST */
    uint32_t bias = (uint32_t)(min == SGX535_FILTER_NEAREST ? floorf(eighths) : ceilf(eighths));
    if (bias > held)
        bias = held;
    words[0] -= bias << 21;
    return bias;
}

enum sgx535_texture_status sgx535_texture_words(const struct sgx535_texture_layout *layout,
                                                const struct sgx535_texture_sampler *sampler,
                                                const struct sgx535_texture_view *view,
                                                uint32_t address, uint32_t words[3])
{
    uint32_t first, last, w, h, d, adjust, aniso = 0, modes = 0, size_bits, rebase, off, mag_filter;
    bool three_d;
    float eighths;
    int bias;
    if (!layout || !sampler || !view || !words || (address & 3u))
        return SGX535_TEXTURE_INVALID;
    three_d = layout->target == SGX535_TEXTURE_3D;
    last = last_level(layout, view);
    /* past the levels, the last level is the first */
    rebase = whole_min_lod(sampler);
    first = view->first_level < SGX535_TEXTURE_MAX_LEVELS ? view->first_level + rebase
                                                          : view->first_level;
    if (view->first_level > last || view->plane >= layout->planes ||
        sampler->max_anisotropy > 16u || sampler->min_filter > SGX535_FILTER_LINEAR ||
        sampler->mag_filter > SGX535_FILTER_LINEAR || sampler->mip_filter > SGX535_MIP_LINEAR)
        return SGX535_TEXTURE_INVALID;
    if (first > last)
        first = last;
    /* A cube's faces are a whole chain apart: the hardware's step from a later
     * level would not match; a stride surface is one level. */
    if ((layout->target == SGX535_TEXTURE_CUBE && first) ||
        (layout->type == SGX535_TEXTYPE_STRIDE && last != first && layout->levels > 1u))
        return SGX535_TEXTURE_INVALID;
    for (unsigned axis = 0; axis < 3; axis++) {
        int mode = axis < 2 || three_d ? address_mode(sampler->wrap[axis]) : MODE_REPEAT;
        if (mode < 0)
            return SGX535_TEXTURE_INVALID;
        modes |= (uint32_t)mode << (6u - 3u * axis);
    }
    /* GL picks the filter by the clamped LOD: from a MIN_LOD of 1 on it is the minification's */
    mag_filter = rebase ? sampler->min_filter : sampler->mag_filter;
    /* the bias in eighths, clamped to the field before the conversion (NaN: none) */
    eighths = sampler->lod_bias * 8.0f;
    eighths = eighths > 32.0f      ? 32.0f
              : eighths < -31.0f   ? -31.0f
              : eighths == eighths ? eighths
                                   : 0;
    bias = (int)(eighths + (eighths < 0 ? -0.5f : 0.5f));
    adjust = (uint32_t)(31 + (bias < -31 ? -31 : bias > 32 ? 32 : bias));
    if (sampler->max_anisotropy > 1u)
        aniso = log2_of(sampler->max_anisotropy);
    words[0] = (uint32_t)layout->chan_replicate << 30 | (uint32_t)(sampler->srgb != 0) << 27 |
               adjust << 21 | lod_clamp(layout, sampler, first, last) << 17 | aniso << 14 |
               (uint32_t)(aniso && mag_filter ? 2u : mag_filter) << 12 |
               (uint32_t)(aniso && sampler->min_filter ? 2u : sampler->min_filter) << 10 |
               (uint32_t)(sampler->mip_filter == SGX535_MIP_LINEAR) << 9 | modes;
    w = level_size(layout->width, first);
    h = level_size(layout->height, first);
    d = three_d ? level_size(layout->depth, first) : 1u;
    if (layout->type == SGX535_TEXTYPE_STRIDE)
        size_bits = (w - 1u) << 12 | (h - 1u);
    else
        size_bits = log2_of(w) << 16 | log2_of(d) << 12 | log2_of(h);
    words[1] = (uint32_t)layout->type << 29 | (uint32_t)layout->hw_format << 24 | size_bits;
    /* An explicit pitch (SGX535 rev 121's stride extension, on a volume-texture core) sets DOUTT0
     * 31 and holds the pitch in 4-byte units less one, bits 8:0 in the address modes (8:0) and bits
     * 11:9 in MIPMAPCLAMP's top three (20:18), whose bit 17 stays the one-level clamp's. With the
     * address modes gone only clamp to edge is taken: the caller keeps the coordinates inside the
     * surface. */
    if (layout->explicit_pitch) {
        const uint32_t units = layout->level_pitch[0] / 4u - 1u;
        if (layout->type != SGX535_TEXTYPE_STRIDE || layout->levels != 1u ||
            sampler->wrap[0] != SGX535_WRAP_CLAMP_TO_EDGE ||
            sampler->wrap[1] != SGX535_WRAP_CLAMP_TO_EDGE || (layout->level_pitch[0] & 3u) ||
            units > 0xfffu)
            return SGX535_TEXTURE_INVALID;
        words[0] = (words[0] & ~(UINT32_C(0x1ff) | UINT32_C(7) << 18)) | UINT32_C(1) << 31 |
                   (units & 0x1ffu) | (units >> 9) << 18;
    }
    off = sgx535_texture_offset(layout, view->plane, 0, first);
    /* DOUTT2 starts at bit 2 (TEXADDR 31:2) and SGX535 has no minimum-LOD field in bits 1:0, so a
     * level two bytes past a boundary cannot be named; only a U8 chain's last level is there. It is
     * named as a 1x1 B8G8R8A8 texture at the boundary below (one level, no channel replication),
     * whose byte 2 (R) is the texel: the hardware drops address bits 1:0 and the wide read returns
     * it (read back on the GMA 500). Its sRGB view (GAMMA) is refused: not covered. */
    if (off & 3u) {
        if ((off & 3u) != 2u || layout->hw_format != SGX535_TEXFORMAT_U8 || (w | h | d) != 1u ||
            words[0] >> 27 & 1u)
            return SGX535_TEXTURE_INVALID;
        words[0] = (words[0] & ~(UINT32_C(1) << 30 | UINT32_C(15) << 17 | UINT32_C(1) << 9)) |
                   UINT32_C(15) << 17;
        words[1] = (words[1] & ~(UINT32_C(31) << 24)) | (uint32_t)SGX535_TEXFORMAT_B8G8R8A8 << 24;
        off -= 2u;
    }
    words[2] = address + off;
    return SGX535_TEXTURE_OK;
}
