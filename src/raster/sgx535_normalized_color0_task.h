// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_NORMALIZED_COLOR0_TASK_H
#define SGX535_NORMALIZED_COLOR0_TASK_H
#include "sgx535_task_launch.h"
#include "sgx535_varying_packet.h"
#include "sgx535_window_programs.h"
#include "sgx535_task_packet_internal.h"

#define SGX535_NORMALIZED_COLOR0_MASK_TILE16_VERSION 11u
#define SGX535_NORMALIZED_COLOR0_MASK_TILE16_PROFILE 10u

struct sgx535_normalized_color0_tile16_request {
    uint32_t version, profile, core_id, revision;
    uint32_t rgba[3][4];
    uint32_t interpolation;
    uint32_t reserved[3];
};
struct sgx535_normalized_color0_workspace {
    struct sgx535_varying_workspace varying;
    struct sgx535_task_packet seed;
    struct sgx535_task_packet_word_workspace packet_words;
};

/* The no-input window program's placement: uniform i reads physical SECONDARY i+1; SA0 is
 * reserved. */
enum sgx535_normalized_program_policy { SGX535_NORMALIZED_PA0_RESERVED_SA0_V1 = 1 };
struct sgx535_normalized_pa0_request {
    uint32_t policy, core_id, revision;
    uint32_t uniform_word_count, constant_flags, reserved[2];
};
struct sgx535_normalized_pa0_task {
    struct sgx535_window_code fragment;
    uint32_t logical_uniform_words_used[4], logical_uniform_extent;
    uint32_t physical_sa_words, reserved_sa_words, uniform_sa_words;
    uint32_t literal_sa_words, sampler_state_sa_words, dms_word;
};
struct sgx535_normalized_pa0_workspace {
    struct sgx535_normalized_color0_workspace common;
    struct sgx535_normalized_pa0_task result;
};
/* Builds the solid program (four uniform loads, one packed output), its uniform ledger and DMS
 * word, and the 64x64 packed-constant seed in W->common.seed. The workspace must not alias the
 * request or the output. Fewer than SGX535_WINDOW_SOLID_UNIFORMS uniform words refuse. Failure
 * preserves *OUT. */
enum sgx535_task_status
sgx535_normalized_pa0_task_build(const struct sgx535_normalized_pa0_request *,
                                 struct sgx535_normalized_pa0_task *,
                                 struct sgx535_normalized_pa0_workspace *);
#endif
