// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_PBE_STATE_H
#define SGX535_PBE_STATE_H
#include <stdint.h>
struct sgx535_pbe_surface {
    uint32_t width, height, stride_bytes;
    uint32_t origin_x, origin_y;
    uint64_t allocation_bytes;
};
struct sgx535_pbe_state {
    uint32_t words[4]; /* word1 awaits target VA, mask0xfffffffc. */
    uint32_t required_bytes;
};
/* The four-byte linear form. The pitch is 128-byte aligned and at most 8192 bytes, which the
 * ten-bit stride field takes. word1 (the target VA) is zero until the owner's relocation. -1
 * preserves the output; success is 0; input and output may overlap. */
int sgx535_pbe_state_project(const struct sgx535_pbe_surface *, struct sgx535_pbe_state *);
#endif
