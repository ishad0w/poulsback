// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX_TEXTURE_WORDS_H
#define SGX_TEXTURE_WORDS_H

#include <stdint.h>

/* The state words by which the texture unit reads one texture through one sampler. The core's
 * builder makes them and alone knows their bits. An SGX535 takes three: its builder
 * (sgx535_texture_words.h) leaves the fourth 0. */
struct sgx_texture_words {
    uint32_t word[4];
};

#endif
