// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_SINGLE_SAMPLE_H
#define SGX535_SINGLE_SAMPLE_H
#include <stdint.h>

#define SGX535_SINGLE_SAMPLE_SOURCE_VERSION 1u
#define SGX535_SINGLE_SAMPLE_LOWERING_VERSION 1u

/* The frontend's own sample state. The lowering takes only zero raw counts, with an effective count
 * of 1. */
struct sgx535_single_sample_source {
    uint32_t version, min_samples, framebuffer_samples, effective_framebuffer_samples;
    uint32_t color_resource_samples, color_storage_samples, color_surface_samples;
    uint32_t depth_resource_samples, depth_storage_samples, depth_surface_samples;
    uint32_t multisample, force_persample_interp, no_ms_sample_mask_out;
    uint32_t fragment_sample_inputs, fragment_sample_outputs, fragment_per_sample;
    uint32_t reserved[4];
};
/* Output only: never accepted as a source. */
struct sgx535_single_sample_lowering {
    uint32_t version, source_min_samples, coverage_samples, fragment_invocations;
};
#endif
