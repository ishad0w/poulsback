// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_DEPTH_CLEAR_H
#define SGX535_DEPTH_CLEAR_H
#include "sgx535_depth_state.h"
#include "sgx535_task_packet.h"
#define SGX535_DEPTH_CLEAR_VERSION 1u
#define SGX535_DEPTH_CLEAR_SECTIONS 10u
#define SGX535_DEPTH_CLEAR_RELOCS 13u
#define SGX535_DEPTH_CLEAR_BYTES 512u
/* A geometry, state and program prefix, not a whole job: append it before the ordinary draw, then
 * restore the ordinary MTE state. The consumer must bind equal logical color/depth dimensions, as
 * the matched clear producer checks. No end-of-stream word, kick or event task is present. Its
 * placements are disjoint from the v3 task packet's within the same owners. */
struct sgx535_depth_clear_packet {
    uint32_t version, byte_count, section_count, relocation_count;
    uint32_t reserved[2];
    struct sgx535_depth_preparation depth;
    struct sgx535_task_packet_section sections[SGX535_DEPTH_CLEAR_SECTIONS];
    struct sgx535_task_packet_reloc relocations[SGX535_DEPTH_CLEAR_RELOCS];
    struct sgx535_task_requirement requirements[SGX535_TASK_IMAGE_ROLES];
    uint8_t bytes[SGX535_DEPTH_CLEAR_BYTES];
};
struct sgx535_depth_clear_workspace {
    struct sgx535_depth_clear_packet result;
};
/* Depth +1, no colour writes, four window vertices of W 1 and six indices. The effects of the
 * opaque ISP word 3 are unqualified. preserve_after must be 1. Errors preserve the output;
 * overlapping input, output and workspace are refused. */
enum sgx535_depth_status sgx535_depth_clear_build(const struct sgx535_depth_request *,
                                                  struct sgx535_depth_clear_packet *,
                                                  struct sgx535_depth_clear_workspace *);
#endif
