// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SGX535_FRAGMENT_LINKAGE_H
#define POULSBACK_SGX535_FRAGMENT_LINKAGE_H
#include "sgx535_fragment.h"

enum sgx535_fragment_semantic { SGX535_FRAGMENT_COLOR, SGX535_FRAGMENT_GENERIC };
enum sgx535_fragment_interpolation {
    SGX535_FRAGMENT_SMOOTH,
    SGX535_FRAGMENT_FLAT,
    SGX535_FRAGMENT_COLOR_INTERPOLATION /* flat or smooth by the raster's flatshade */
};
struct sgx535_fragment_varying {
    enum sgx535_fragment_semantic semantic;
    uint32_t index, driver_base, components;
    enum sgx535_fragment_interpolation interpolation;
};
struct sgx535_fragment_linkage {
    uint32_t count;
    /* indexed by the dense INPUT slot; COLOR0 and COLOR1 precede GENERICn */
    struct sgx535_fragment_varying varying[SGX535_FRAGMENT_INPUT_SLOTS];
};

struct sgx535_fragment_dri_nir_ir {
    struct sgx535_fragment_instruction instruction[SGX535_NIR_MAX_INSTRUCTIONS];
    uint32_t instruction_count;
    struct sgx535_fragment_linkage source_linkage;
    enum sgx535_fragment_interpolation resolved_interpolation;
};
#endif
