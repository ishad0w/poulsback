// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_DEPTH_STATE_H
#define SGX535_DEPTH_STATE_H
#include "sgx535_zls.h"
#include <stdint.h>

#define SGX535_DEPTH_VERSION 1u
#define SGX535_DEPTH_MAX_DIMENSION 2048u /* construction policy */
#define SGX535_DEPTH_ADDRESS_PAIRS 5u
/* ISP_ZLSCTL's ZLSEXTENT, 15:8; the other fields are in sgx535_zls.h. */
#define SGX535_ZLS_EXTENT_MASK UINT32_C(0x0000ff00)
/* The one depth layout of the GPU paths (packed 24-bit depth, 8-bit stencil). */
enum sgx535_depth_format { SGX535_DEPTH_D24S8 = 2 };
enum sgx535_depth_content { SGX535_DEPTH_FRESH = 0, SGX535_DEPTH_PREVIOUS_SCENE = 2 };
enum sgx535_depth_compare {
    SGX535_DEPTH_NEVER = 0,
    SGX535_DEPTH_LESS,
    SGX535_DEPTH_EQUAL,
    SGX535_DEPTH_LEQUAL,
    SGX535_DEPTH_GREATER,
    SGX535_DEPTH_NOTEQUAL,
    SGX535_DEPTH_GEQUAL,
    SGX535_DEPTH_ALWAYS
};
enum sgx535_depth_status { SGX535_DEPTH_INVALID = -1, SGX535_DEPTH_OK = 1 };
struct sgx535_depth_request {
    uint32_t version, width, height, format;
    uint32_t content, preserve_after, compare, write_enable;
    uint32_t reserved[4];
};
struct sgx535_depth_address_pair {
    /* Exact masks passed to the selected source relocation producer. Their requester/register
     * semantics remain unqualified. alignment is an owner-binding policy, not a decoded register
     * alignment. */
    uint32_t register_offset, source_relocation_mask, resource_byte_offset, alignment;
    uint64_t required_span_bytes;
};
struct sgx535_depth_preparation {
    uint32_t version, format, width, height;
    uint32_t bytes_per_element, pitch_pixels, stride_bytes, allocation_height;
    uint64_t allocation_bytes;
    uint32_t zls_control, clear_depth_f32, clear_stencil;
    /* The depth-compare and depth-write bits of ISPA (the ISP primary word); the other ISP, stencil
     * and MTE words are the caller's. */
    uint32_t isp_clear_mask, isp_set_bits, address_pair_count, reserved;
    struct sgx535_depth_address_pair address_pairs[SGX535_DEPTH_ADDRESS_PAIRS];
};
/* Storage (both axes padded to 32), ZLSCTL and the ISPA depth fields of a D24S8 buffer.
 * allocation_bytes does not prove that the GPU's writes stay inside it. PREVIOUS_SCENE loads the
 * planes; it does not certify that they hold anything. Errors preserve the output; input and output
 * may overlap. */
enum sgx535_depth_status sgx535_depth_prepare(const struct sgx535_depth_request *,
                                              struct sgx535_depth_preparation *);
#endif
