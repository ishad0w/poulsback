// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_TASK_IMAGE_H
#define SGX535_TASK_IMAGE_H
#include <stdint.h>

#define SGX535_TASK_IMAGE_ROLES 8u
#define SGX535_TASK_W1_PACKED_CONSTANT 1u

enum sgx535_task_status {
    SGX535_TASK_OK = 1,
    SGX535_TASK_INVALID = -1,
    SGX535_TASK_UNSUPPORTED = -2,
    SGX535_TASK_NOMEM = -3 /* the output is untouched */
};
enum sgx535_task_role {
    SGX535_TASK_PDS = 0,
    SGX535_TASK_USE_VERTEX,
    SGX535_TASK_USE_FRAGMENT,
    SGX535_TASK_VERTEX_DATA,
    SGX535_TASK_SCENE,
    SGX535_TASK_TARGET,
    SGX535_TASK_DPM_TABLES,
    SGX535_TASK_DPM_PARAMETERS
};
/* Hardware address windows of a role's extent. PDS addresses are offsets from PDS_EXEC_BASE
 * (0x20000000) and DPM parameters are relative to the 3D request base (0x30000000), one 256 MiB
 * window each; parameters start on a 1 MiB boundary. Every other role, and the depth buffer,
 * carries full 32-bit addresses above both windows; the DPM tables and the scene lie below
 * 0x50000000. PDS, parameter, table and scene extents start on a page and are not empty. */
#define SGX535_TASK_FULL_ADDRESS_FIRST 0x40000000u
static inline int sgx535_task_extent_in(uint64_t first, uint64_t limit, uint64_t va, uint64_t bytes)
{
    return va >= first && va < limit && bytes <= limit - va;
}
static inline int sgx535_task_role_placed(uint32_t role, uint64_t va, uint64_t bytes)
{
    switch (role) {
    case SGX535_TASK_PDS:
        return !(va & 4095u) && bytes && sgx535_task_extent_in(0x20000000u, 0x30000000u, va, bytes);
    case SGX535_TASK_DPM_PARAMETERS:
        return !(va & 0xfffffu) && bytes &&
               sgx535_task_extent_in(0x30000000u, 0x40000000u, va, bytes);
    case SGX535_TASK_DPM_TABLES:
    case SGX535_TASK_SCENE:
        return !(va & 4095u) && bytes &&
               sgx535_task_extent_in(SGX535_TASK_FULL_ADDRESS_FIRST, 0x50000000u, va, bytes);
    default:
        return sgx535_task_extent_in(SGX535_TASK_FULL_ADDRESS_FIRST, (uint64_t)1 << 32, va, bytes);
    }
}
#define SGX535_TASK_ACCESS_READ 1u
#define SGX535_TASK_ACCESS_WRITE 2u

struct sgx535_task_request {
    uint32_t version, profile, core_id, revision;
    uint32_t packed_argb;
    uint32_t reserved[3];
};
struct sgx535_task_requirement {
    uint32_t role, access, minimum_bytes, alignment;
};
#endif
