// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_SECONDARY_UPLOAD_INTERNAL_H
#define SGX535_SECONDARY_UPLOAD_INTERNAL_H
#include "sgx535_use_encode.h"
#include <stdint.h>

struct sgx535_ordinary_secondary_dms {
    uint32_t sa_budget_words, instances, pixels, word;
};

static inline int sgx535_ordinary_secondary_dms(uint32_t primary, uint32_t temporary,
                                                uint32_t secondary,
                                                struct sgx535_ordinary_secondary_dms *out)
{
    struct sgx535_ordinary_secondary_dms p;
    uint32_t rounded_primary, bound;
    if (!out || primary > 127u || !temporary || temporary > 96u /* SGX535_PIXEL_PDS_MAX_TEMPS */ ||
        secondary > 128u) /* PIXELSIZE 6:0 */
        return 0;
    rounded_primary = (primary + 3u) & ~3u;
    p.sa_budget_words = ((0x4dfu - ((secondary + 31u) & ~31u)) & 0xffffffa0u) / 3u;
    p.instances = sgx_use_task_blocks(temporary, SGX535_TEMPS_GRANULE, SGX535_TEMPS_ROOM);
    p.pixels = 32u;
    if (rounded_primary) {
        bound = p.sa_budget_words / (rounded_primary * 4u);
        if (p.instances > bound)
            p.instances = bound;
        p.pixels = bound > 32u ? 32u : bound ? bound : 1u;
    }
    if (!p.instances)
        p.instances = 1u;
    bound = p.pixels + 3u < 32u ? p.pixels + 3u : 32u;
    if (bound > p.instances * 8u)
        p.pixels = p.instances * 8u - 3u;
    p.word = primary | (p.instances - 1u) << 16 | (p.pixels & 31u) << 25;
    if (secondary)
        p.word |= ((secondary * 4u + 127u) / 128u) << 18 | 0x8000u;
    *out = p;
    return 1;
}

#endif
