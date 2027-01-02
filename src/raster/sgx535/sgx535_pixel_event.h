// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_PIXEL_EVENT_H
#define SGX535_PIXEL_EVENT_H

#include <stdint.h>

struct sgx535_pixel_event_program {
    uint32_t pds_words[37];
    uint32_t use_words[8];
};

/* Constant words; the address and link words are zero, the frame writer puts them in. */
extern const struct sgx535_pixel_event_program sgx535_pixel_event;

#endif
