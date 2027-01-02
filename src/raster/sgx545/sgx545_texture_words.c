// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx545_texture_words.h"

static uint32_t level_size(uint32_t size, uint32_t level)
{
    size >>= level;
    return size ? size : 1u;
}

enum sgx535_texture_status sgx545_texture_words(const struct sgx535_texture_layout *layout,
                                                const struct sgx535_texture_sampler *sampler,
                                                const struct sgx535_texture_view *view,
                                                uint32_t address, struct sgx_texture_words *words)
{
    struct sgx535_texture_shared shared;
    if (!layout || !layout->tile || !sampler || !view || !words || (address & 3u) ||
        sampler->srgb ||
        sgx535_texture_words_shared(layout, sampler, view, &shared) != SGX535_TEXTURE_OK)
        return SGX535_TEXTURE_INVALID;
    const bool rows = layout->type == SGX535_TEXTYPE_STRIDE,
               cube = layout->target == SGX535_TEXTURE_CUBE;
    /* without a level filter the first level alone is read, whatever MIN_LOD says */
    if (sampler->mip_filter == SGX535_MIP_NONE)
        shared.first = shared.last = view->first_level;
    const bool one = shared.first == shared.last;
    /* the level at the address: the view's first one, or the one that is read alone */
    const uint32_t first = one ? shared.first : view->first_level;
    uint32_t base = first;
    if (rows && !one)
        return SGX535_TEXTURE_INVALID;
    /* From another level the step between a cube's faces would not match. Below a level of one row
     * of 1- or 2-byte texels the next one may start off a word boundary. */
    while (base && (cube || sgx535_texture_offset(layout, view->plane, 0, base) & 3u))
        base--;
    if (base != first && !one)
        return SGX535_TEXTURE_INVALID;
    const uint32_t width = level_size(layout->width, base),
                   height = level_size(layout->height, base),
                   depth =
                       layout->target == SGX535_TEXTURE_3D ? level_size(layout->depth, base) : 1u,
                   bias = sgx535_texture_bias(sampler->lod_bias, -127, 128);
    uint32_t kind = layout->type, low = 0, high = 15, word0 = (bias & 63u) << 21 | shared.word0;
    if (layout->levels > 1u && !rows)
        low = shared.first - base, high = shared.last - base;
    word0 |= high << 17;
    if (rows) {
        const uint32_t units = layout->level_pitch[base] / 4u - 1u;
        if ((shared.word0 >> 10 & 3u) != (shared.word0 >> 12 & 3u))
            return SGX535_TEXTURE_INVALID;
        kind = SGX545_TEXTYPE_ROWS;
        word0 = (shared.word0 & (3u << 12 | 0x1ffu)) | (units & 7u) << 9 | units >> 3 << 17;
    }
    words->word[0] = word0 | (uint32_t)(layout->hw_format & SGX545_TEXFORMAT_BANK) << 25;
    words->word[1] =
        kind << 29 | (layout->hw_format & 31u) << 24 | (width - 1u) << 12 | (height - 1u);
    words->word[2] = (address + sgx535_texture_offset(layout, view->plane, 0, base)) | low >> 2;
    words->word[3] = (low & 3u) << 27 | bias >> 6 << 11 | (depth - 1u);
    return SGX535_TEXTURE_OK;
}
