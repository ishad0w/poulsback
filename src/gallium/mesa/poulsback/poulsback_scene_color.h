// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SCENE_COLOR_H
#define POULSBACK_SCENE_COLOR_H
#include "util/format/u_formats.h"
#include <stdbool.h>
#include <stdint.h>

/* The tile's colour format of a target. BGRX8, the 16-bit forms, A8, R8 and R8G8 are BGRA8 in the
 * tile; the PBE packs them. */
static inline uint32_t poulsback_scene_color_format(uint32_t pipe_format)
{
    return pipe_format == PIPE_FORMAT_B8G8R8X8_UNORM || pipe_format == PIPE_FORMAT_B5G6R5_UNORM ||
                   pipe_format == PIPE_FORMAT_B5G5R5A1_UNORM ||
                   pipe_format == PIPE_FORMAT_B5G5R5X1_UNORM ||
                   pipe_format == PIPE_FORMAT_B4G4R4A4_UNORM ||
                   pipe_format == PIPE_FORMAT_A8_UNORM || pipe_format == PIPE_FORMAT_R8_UNORM ||
                   pipe_format == PIPE_FORMAT_R8G8_UNORM
               ? PIPE_FORMAT_B8G8R8A8_UNORM
               : pipe_format;
}
/* Whether a target stores no alpha: GL reads its destination alpha as one. */
static inline bool poulsback_scene_color_opaque(uint32_t pipe_format)
{
    return pipe_format == PIPE_FORMAT_B8G8R8X8_UNORM || pipe_format == PIPE_FORMAT_B5G6R5_UNORM ||
           pipe_format == PIPE_FORMAT_B5G5R5X1_UNORM || pipe_format == PIPE_FORMAT_R8_UNORM ||
           pipe_format == PIPE_FORMAT_R8G8_UNORM;
}
/* Whether a target's tile holds R and B exchanged. R8G8's MONO16 store (SRCSEL 1) takes the tile
 * word's bits 7:0, then 15:8: B and G of an A8R8G8B8 pixel. Its draws exchange COLOR0's R and B,
 * the blend colour, the colour mask and the clear colour. */
static inline bool poulsback_scene_color_swap_rb(uint32_t pipe_format)
{
    return pipe_format == PIPE_FORMAT_R8G8_UNORM;
}
/* MASK (PIPE_MASK_R/G/B/A) with R and B exchanged where SWAP. */
static inline uint8_t poulsback_scene_color_mask(uint8_t mask, bool swap)
{
    return swap ? (uint8_t)((mask & 0xau) | (mask & 1u) << 2 | (mask & 4u) >> 2) : mask;
}
#endif
