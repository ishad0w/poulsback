// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_TASK_PACKET_H
#define SGX535_TASK_PACKET_H
#include "sgx535_task_image.h"

/* Matched DRI event producer: one clip triangle on a 64x64 or 16x16 target. */
#define SGX535_TASK_PACKET_DRI_VERSION 3u
/* A 16x16 seed: the fullscreen ISP-mask set followed by two ordinary triangles. */
#define SGX535_TASK_PAIR_PACKET_VERSION 8u
#define SGX535_TASK_PAIR_MASK_SET_W1_PACKED_CONSTANT 7u
#define SGX535_TASK_PACKET_BYTES 2048u
#define SGX535_TASK_PACKET_SECTIONS 16u
#define SGX535_TASK_PACKET_RELOCS 40u

enum sgx535_task_packet_kind {
    SGX535_PACKET_VERTICES = 1,
    SGX535_PACKET_INDICES,
    SGX535_PACKET_VERTEX_USE,
    SGX535_PACKET_FRAGMENT_USE,
    SGX535_PACKET_STATE_USE,
    SGX535_PACKET_EVENT_USE,
    SGX535_PACKET_VERTEX_PDS,
    SGX535_PACKET_FRAGMENT_PDS,
    SGX535_PACKET_STATE_PDS,
    SGX535_PACKET_EVENT_PDS,
    SGX535_PACKET_MTE_STATE,
    SGX535_PACKET_PBE_STATE,
    SGX535_PACKET_TA_STREAM,
    SGX535_PACKET_SECONDARY_PDS,
    SGX535_PACKET_TERMINATE_PDS,
    SGX535_PACKET_TERMINATE_STATE
};
enum sgx535_task_packet_reloc_kind {
    /* Exact selected legacy OFFSET producer, not PDS_OFFSET. */
    SGX535_PACKET_DRI_OFFSET = 1,
    SGX535_PACKET_USE_BANK,
    SGX535_PACKET_USE_ENTRY
};
struct sgx535_task_packet_section {
    uint32_t kind, byte_offset, byte_count;
    uint32_t role, resource_byte_offset, alignment;
};
struct sgx535_task_packet_reloc {
    uint32_t kind, section, section_byte_offset;
    uint32_t role, resource_byte_offset, span_bytes, alignment;
    uint32_t mask, right_shift, left_shift;
};
struct sgx535_task_packet {
    uint32_t version, profile, core_id, revision;
    uint32_t width, height, stride_bytes, packed_argb;
    uint32_t byte_count, section_count, relocation_count;
    struct sgx535_task_packet_section sections[SGX535_TASK_PACKET_SECTIONS];
    struct sgx535_task_packet_reloc relocations[SGX535_TASK_PACKET_RELOCS];
    struct sgx535_task_requirement requirements[SGX535_TASK_IMAGE_ROLES];
    uint32_t ta_stream_section, event_pds_section, reserved[2];
    uint8_t bytes[SGX535_TASK_PACKET_BYTES];
};

struct sgx535_task_pair_request {
    uint32_t version, profile, core_id, revision;
    uint32_t packed_argb, reserved[3];
};

/* The 64x64 packet of a version-3 request; every address and bank is a resource-relative relocation
 * record. The workspace must lie outside the request and the output and may change on refusal.
 * Errors preserve the output; the request and the output may overlap. */
enum sgx535_task_status sgx535_task_packet_build(const struct sgx535_task_request *,
                                                 struct sgx535_task_packet *,
                                                 struct sgx535_task_packet *workspace);
#endif
