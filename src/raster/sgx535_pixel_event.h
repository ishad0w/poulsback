// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_PIXEL_EVENT_H
#define SGX535_PIXEL_EVENT_H

#include <stdint.h>

enum sgx535_pixel_event_variant {
    SGX535_PIXEL_EVENT_PBE_ONLY = 0,
    SGX535_PIXEL_EVENT_PTOFF_PBE = 1
};

struct sgx535_pixel_event_program {
    uint32_t pds_words[37];
    uint32_t use_words[8];
    uint32_t pds_data_words, pds_word_count, use_word_count;
};

/* Constant words; the address and link words are zero until the owner's relocations. */
const struct sgx535_pixel_event_program *sgx535_pixel_event(enum sgx535_pixel_event_variant);

#endif
