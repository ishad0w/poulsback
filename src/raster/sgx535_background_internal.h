// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_BACKGROUND_INTERNAL_H
#define SGX535_BACKGROUND_INTERNAL_H
#include "sgx535_background_object.h"
/* The frame writer chooses the placements, never a caller's input. */
#define SGX535_BACKGROUND_NORMALIZED_USE_OFFSET 1536u
#define SGX535_BACKGROUND_WINDOW_MESH_VERSION 3u
/* Offsets inside the CODE, PDS and RASTGEOM owners, whose bases stay where they are: use_offset at
 * least SGX535_BACKGROUND_NORMALIZED_USE_OFFSET and, like pds_offset, 32-byte aligned;
 * object_offset 16-byte aligned. The caller reserves the spans. */
struct sgx535_background_placement {
    uint32_t use_offset, pds_offset, object_offset;
};
/* Constructs and relocates the constant object directly into disjoint trusted scratch; it writes
 * none of the owners. A refusal may change the scratch. */
enum sgx535_task_status sgx535_background_window_mesh_bind_placed(
    const struct sgx535_background_request *, const struct sgx535_background_placement *,
    const struct sgx535_background_binding *, struct sgx535_background_bound *);
#endif
