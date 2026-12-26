// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SGX535_BACKGROUND_OBJECT_H
#define POULSBACK_SGX535_BACKGROUND_OBJECT_H
#include "sgx535_engine121.h"
#include "sgx535_use_code_bank.h"

#define SGX535_BACKGROUND_BYTES 192u
#define SGX535_BACKGROUND_SECTIONS 4u
#define SGX535_BACKGROUND_RELOCS 5u
#define SGX535_BACKGROUND_MAX_RELOCS 6u
#define SGX535_BACKGROUND_ROLES 3u

enum sgx535_task_status {
    SGX535_TASK_OK = 1,
    SGX535_TASK_INVALID = -1,
    SGX535_TASK_UNSUPPORTED = -2
};
#define SGX535_TASK_ACCESS_READ 1u
#define SGX535_TASK_ACCESS_WRITE 2u

enum sgx535_background_role {
    SGX535_BACKGROUND_USE = 1,
    SGX535_BACKGROUND_PDS,
    SGX535_BACKGROUND_RASTGEOM,
    SGX535_BACKGROUND_TARGET
};
enum sgx535_background_section_kind {
    SGX535_BACKGROUND_USE_SECTION = 1,
    SGX535_BACKGROUND_PRIMARY_SECTION,
    SGX535_BACKGROUND_SECONDARY_SECTION,
    SGX535_BACKGROUND_OBJECT_SECTION
};
enum sgx535_background_reloc_kind {
    SGX535_BACKGROUND_USE_BANK = 1,
    SGX535_BACKGROUND_USE_ENTRY,
    SGX535_BACKGROUND_OFFSET
};
struct sgx535_background_request {
    uint32_t version, core_id, revision, width, height;
    uint32_t packed_argb, reserved[2];
};
struct sgx535_background_section {
    uint32_t kind, byte_offset, byte_count, role, resource_offset, alignment;
};
struct sgx535_background_reloc {
    uint32_t kind, section, section_offset, role, resource_offset;
    uint32_t span_bytes, alignment, mask, right_shift;
};
struct sgx535_background_image {
    uint32_t version, core_id, revision, width, height, packed_argb;
    uint32_t byte_count, section_count, relocation_count;
    struct sgx535_background_section sections[SGX535_BACKGROUND_SECTIONS];
    struct sgx535_background_reloc relocations[SGX535_BACKGROUND_MAX_RELOCS];
    uint8_t bytes[SGX535_BACKGROUND_BYTES];
};
/* Storage IDs tell owned backings apart; this CPU codec cannot check that, nor find physical
 * aliases. Every owner is whole 4 KiB pages at a page-aligned address. RASTGEOM is a READ owner of
 * its own, not part of the DPM tables or the parameter buffer. */
struct sgx535_background_resource {
    uint64_t storage_id, gpu_va_bytes, allocation_bytes;
    uint32_t role, access, reserved[2];
};
struct sgx535_background_binding {
    uint64_t epoch, parameter_storage_id;
    uint32_t fragment_bank_index, pds_exec_base, bif_3d_req_base;
    uint32_t parameter_va, parameter_bytes, reserved;
    struct sgx535_background_resource resources[SGX535_BACKGROUND_ROLES];
};
struct sgx535_background_bound {
    struct sgx535_background_image image;
    struct sgx535_background_binding binding;
    struct sgx535_use_code_bank_projection bank;
    uint32_t bgobjtag_word, bgobj_word, bgdepth_word, resolved_relocations;
};

#define SGX535_BACKGROUND_STRIDE_LOAD_VERSION 4u
/* WIDTH x HEIGHT: the render. TEXTURE_WIDTH (at least WIDTH): the sampled texture's width, from
 * which the row pitch is derived; the render samples its left WIDTH texels, the right-hand vertex's
 * U being WIDTH / TEXTURE_WIDTH (docs/internals/mesa/frames.md#region-frames). */
struct sgx535_background_stride_load_request {
    struct sgx535_background_resource target;
    uint32_t width, height, pitch_bytes, target_offset;
    uint32_t use_offset, pds_offset, object_offset;
    uint32_t texture_width;
};

/* The pitch in bytes of a BGRA8 stride target, its rows padded to 32 texels; 0 outside 1 to 2048
 * pixels an axis. */
uint32_t sgx535_background_stride_load_pitch(uint32_t width, uint32_t height);

/* Single-sample stride BGRA8. The caller owns the placements and keeps the target listed READ/WRITE
 * through the render. Errors leave the output unchanged. Inputs, output and scratch are
 * disjoint. */
enum sgx535_task_status sgx535_background_stride_load_bind(
    const struct sgx535_background_stride_load_request *, const struct sgx535_background_binding *,
    struct sgx535_background_bound *, struct sgx535_background_bound *workspace);

#define SGX535_BACKGROUND_SAMPLE_VERSION 5u
/* The sampled object over a WIDTH x HEIGHT render for a texture the caller describes: WORDS its
 * DOUTT0-2 (sgx535_texture_words; DOUTT2 its GPU address, which nothing relocates), UV the texture
 * coordinates at the render's edges: U left, U right, V top, V bottom (a flip is a V top above V
 * bottom). The caller lists the texture's BO for the render. The render's own BGOBJ word governs
 * (MASK and ENABLEBGTAG). Errors leave the output unchanged. Inputs, output and scratch are
 * disjoint. */
struct sgx535_background_sample_request {
    uint32_t width, height;
    uint32_t words[3];
    float uv[4];
    uint32_t use_offset, pds_offset, object_offset;
};
enum sgx535_task_status sgx535_background_sample_bind(
    const struct sgx535_background_sample_request *, const struct sgx535_background_binding *,
    struct sgx535_background_bound *, struct sgx535_background_bound *workspace);

#endif
