// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_ZLS_TILES_H
#define SGX535_ZLS_TILES_H

/* The layout of planes a job loads and stores tiled (ZLSCTL LOADTILED and STORETILED,
 * SGX535_ZLS_TILED), as a GMA 500 stored every word of a 400x200 depth, the padding of its partial
 * edge tiles too: the linear planes' bytes, PITCH (the row's pixels) by ROWS words, both multiples
 * of 32, cut into 32x32-pixel tiles of 4 KiB in row-major order, each tile's 32 rows of 32 words in
 * row-major order. */
#include <stdint.h>
#include <string.h>

#define SGX535_ZLS_TILE 32u

/* The tiled planes' word index of the linear planes' word at pixel X of row R. */
static inline uint32_t sgx535_zls_tiled_index(uint32_t pitch, uint32_t x, uint32_t r)
{
    const uint32_t t = SGX535_ZLS_TILE;
    return ((r / t) * (pitch / t) + x / t) * t * t + (r % t) * t + x % t;
}

/* The linear planes from the tiled ones, or the reverse (TO_TILED). */
static inline void sgx535_zls_relayout(uint32_t *linear, uint32_t *tiled, uint32_t pitch,
                                       uint32_t rows, int to_tiled)
{
    const uint32_t t = SGX535_ZLS_TILE;
    for (uint32_t r = 0; r < rows; r++)
        for (uint32_t x = 0; x < pitch; x += t) {
            uint32_t *l = linear + (uint64_t)r * pitch + x;
            uint32_t *w = tiled + sgx535_zls_tiled_index(pitch, x, r);
            if (to_tiled)
                memcpy(w, l, t * sizeof(*l));
            else
                memcpy(l, w, t * sizeof(*l));
        }
}

#endif
