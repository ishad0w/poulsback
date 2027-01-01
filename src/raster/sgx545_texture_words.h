// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX545_TEXTURE_WORDS_H
#define SGX545_TEXTURE_WORDS_H

#include "sgx535_texture_words.h"

/* The four texture words of an SGX545 for a texture stored as sgx545_texture_layout_init or
 * sgx545_texture_layout_pitched says, whose storage starts at ADDRESS (its GPU byte address, 4-byte
 * aligned). They hold sizes as plain numbers, so every wrap and level works at any size. They also
 * hold the lowest level: MIN_LOD moves that field and not the address, so an explicit LOD counts
 * from the view's first level.
 *
 * Word 3 leaves bits 26:23 clear: a read that is issued before the pixel program needs the number
 * of attribute words that it fills there.
 *
 * Refused: a level or plane the layout lacks; several levels of a cube, or of a texture whose
 * levels start off a word boundary, from a level above 0; several levels in rows; two
 * filters over rows, as their pitch takes the place of the second one; anisotropy above 16; sRGB,
 * whose result has another form. */
enum sgx535_texture_status sgx545_texture_words(const struct sgx535_texture_layout *layout,
                                                const struct sgx535_texture_sampler *sampler,
                                                const struct sgx535_texture_view *view,
                                                uint32_t address, struct sgx_texture_words *words);

#endif
