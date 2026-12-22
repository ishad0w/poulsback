// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_BACKGROUND_INTERNAL_H
#define SGX535_BACKGROUND_INTERNAL_H
#include "sgx535_background_object.h"
/* Trusted scratch only: the scene constructor (sgx535_mesh.c) and the frame writer choose the
 * placements, never a caller's input. */
#define SGX535_BACKGROUND_NORMALIZED_TILE16_VERSION 2u
#define SGX535_BACKGROUND_NORMALIZED_USE_OFFSET 1536u
#define SGX535_BACKGROUND_WINDOW_MESH_VERSION 3u
/* Offsets inside the CODE, PDS and RASTGEOM owners, whose bases stay where they are: use_offset at
 * least SGX535_BACKGROUND_NORMALIZED_USE_OFFSET and, like pds_offset, 32-byte aligned;
 * object_offset 16-byte aligned. The caller reserves the spans. */
struct sgx535_background_placement {
    uint32_t use_offset, pds_offset, object_offset;
};
enum sgx535_task_status
sgx535_background_window_mesh_placed_seed(const struct sgx535_background_request *,
                                          const struct sgx535_background_placement *,
                                          struct sgx535_background_image *);
enum sgx535_task_status sgx535_background_window_mesh_bind_placed_seed(
    const struct sgx535_background_request *, const struct sgx535_background_image *,
    const struct sgx535_background_binding *, const struct sgx535_background_placement *,
    struct sgx535_background_bound *);
/* Constructs and relocates one constant leaf directly into disjoint trusted scratch; it writes none
 * of the owners. A refusal may change the scratch. The bind_*_seed entries also take the caller's
 * image, which POULSBACK_SELFCHECK compares with the regenerated one. */
enum sgx535_task_status sgx535_background_window_mesh_bind_placed(
    const struct sgx535_background_request *, const struct sgx535_background_placement *,
    const struct sgx535_background_binding *, struct sgx535_background_bound *);
/* The same with the USE offset alone placed: PDS at 768, the object at 0. */
enum sgx535_task_status
sgx535_background_window_mesh_layout_seed(const struct sgx535_background_request *, uint32_t,
                                          struct sgx535_background_image *);
enum sgx535_task_status sgx535_background_window_mesh_bind_layout_seed(
    const struct sgx535_background_request *, const struct sgx535_background_image *,
    const struct sgx535_background_binding *, uint32_t, struct sgx535_background_bound *);
#endif
