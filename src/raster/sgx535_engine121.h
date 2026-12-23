// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_ENGINE121_H
#define SGX535_ENGINE121_H

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#ifndef UINT32_C
#define UINT32_C(x) x##U
#endif
#ifndef UINT64_C
#define UINT64_C(x) x##ULL
#endif
#else
#include <stddef.h>
#include <stdint.h>
#endif

/* CPU construction only: the kernel authenticates the owners and executes the actions. */
#define SGX535_ENGINE121_CORE_ID UINT32_C(0x01130000)
#define SGX535_ENGINE121_REVISION UINT32_C(0x00010201)
#define SGX535_ENGINE121_DPM_ACTIONS 21u
#define SGX535_ENGINE121_BOOTSTRAP_ACTIONS 17u
#define SGX535_ENGINE121_TA_ACTIONS 30u
#define SGX535_ENGINE121_RASTER_ACTIONS 20u
/* The raster plan's last actions: the USE cache invalidate, its readback and the kick. */
#define SGX535_ENGINE121_RASTER_END 3u
#define SGX535_ENGINE121_ADDRESS_WINDOW UINT64_C(0x10000000)

enum sgx535_engine121_status {
    SGX535_ENGINE121_OK = 0,
    SGX535_ENGINE121_INVALID,
    SGX535_ENGINE121_UNSUPPORTED,
    SGX535_ENGINE121_RANGE,
    SGX535_ENGINE121_ALIGNMENT,
    SGX535_ENGINE121_NO_SPACE,
    SGX535_ENGINE121_STALE,
    SGX535_ENGINE121_FAULT,
    SGX535_ENGINE121_PENDING,
    SGX535_ENGINE121_HELD
};

enum sgx535_engine121_action_kind {
    SGX535_ENGINE121_WRITE = 1,
    SGX535_ENGINE121_WAIT_SET,
    SGX535_ENGINE121_WAIT_CLEAR,
    /* An ordered read: value and mask are zero, and nothing is compared. */
    SGX535_ENGINE121_READBACK = 4
};

struct sgx535_engine121_action {
    uint32_t kind;
    uint32_t offset;
    uint32_t value;
    uint32_t mask;
};

/* Standard small-scene branch: no wide scene or doubled-region variant. allocation_bytes includes
 * the scene root, region lists and control tail. */
struct sgx535_engine121_scene {
    uint32_t width, height;
    uint32_t words[16];
    uint32_t allocation_bytes;
    uint32_t clear_page_start, clear_page_count;
};

enum sgx535_engine121_status sgx535_engine121_scene_build(uint32_t width, uint32_t height,
                                                          struct sgx535_engine121_scene *out);
/* A scene of TILES tiles on an axis has two macrotiles on it, the first this many tiles wide (the 2
 * x 2 split in docs/internals/mesa/frames.md). The DPM keeps each macrotile's parameter pages in a
 * list of its own. */
uint32_t sgx535_engine121_macrotile_tiles(uint32_t tiles);

/* Bytes a scene binding needs with ARRAYS region-header arrays (1 or 2); 0 for another count. */
#define SGX535_ENGINE121_REGION_ARRAYS 2u
uint32_t sgx535_engine121_scene_bytes(const struct sgx535_engine121_scene *scene, uint32_t arrays);

/* GPU byte addresses. The parameter storage lies in one aligned 256 MiB RASTGEOM window, to which
 * its page indices are relative; the free-list table's address is a full SGX VA. Different storage
 * IDs mean nonaliasing backing storage, which this builder cannot check. */
/* DPM page thresholds. LEGACY: TA, ZLS and global at pages - 0x600, PDS at pages - 0x640. ENGINE
 * (the GPU engine's, SGX535 rev 1.2.1): TA and global beyond the pool (pages + 0x10, global with
 * its policy bit), ZLS at pages - 477 and PDS at ZLS - 473. */
enum sgx535_engine121_thresholds {
    SGX535_ENGINE121_THRESHOLDS_LEGACY = 0,
    SGX535_ENGINE121_THRESHOLDS_ENGINE
};

struct sgx535_engine121_dpm {
    uint64_t table_storage, table_gpu_va_bytes, table_allocation_bytes;
    uint64_t parameter_storage, parameter_gpu_va_bytes, parameter_bytes;
    uint64_t raster_geometry_base_bytes;
    uint32_t thresholds;
};

/* Both the TA and the 3D load must be observed before their acknowledgement, which itself proves no
 * completion; the executor checks every wait. Errors leave output and written untouched. Inputs,
 * output and written must not overlap. */
enum sgx535_engine121_status sgx535_engine121_dpm_build(const struct sgx535_engine121_dpm *dpm,
                                                        struct sgx535_engine121_action *out,
                                                        size_t capacity, size_t *written);

/* Revision 121 with every context mode selector zero. Reset, PD ownership, clock policy, MMU
 * invalidation, IRQ writes and initial event clearing are the caller's. Errors leave output and
 * written untouched; they must not overlap. */
enum sgx535_engine121_status sgx535_engine121_bootstrap_build(uint32_t core_id, uint32_t revision,
                                                              struct sgx535_engine121_action *out,
                                                              size_t capacity, size_t *written);

struct sgx535_engine121_scene_binding {
    uint64_t storage, gpu_va_bytes, allocation_bytes;
    uint32_t width, height;
    uint32_t region_array; /* the region-header array the TA fills and the raster reads */
    /* The size the storage was laid out for, at least the render's; 0: the render's own. The region
     * arrays sit at that layout's offsets, so renders of different sizes in one storage never share
     * region-header bytes. */
    uint32_t layout_width, layout_height;
};

/* New scene, no OOM continuation or rerender: scene load and cache/kick registers only. The caller
 * has installed the TA, PDS/USE, vertex and raster state, and owns the DPM context selector
 * (0x630): ALLOC and LS name the TA's context before this plan, whose CLEARs act on LS, and DALLOC
 * the job's context before the raster's (docs/hardware/3d.md#dpm-scene-storage). The caller also
 * owns the USE cache invalidate before the TA (0xa08; beside a raster only with the 3D's USSE tasks
 * idle). The raster plan has its own, for a raster that starts with no TA running: beside one the
 * caller leaves it out (SGX535_ENGINE121_RASTER_END), as vertex tasks may run. */
enum sgx535_engine121_status
sgx535_engine121_ta_build(const struct sgx535_engine121_scene_binding *scene,
                          struct sgx535_engine121_action *out, size_t capacity, size_t *written);
/* The 3D pass of the same job. The TA left the scene resident in its DPM context, so the plan emits
 * no state/control memory LOAD, which would load a state table this TA never stored. */
enum sgx535_engine121_status
sgx535_engine121_raster_build(const struct sgx535_engine121_scene_binding *scene,
                              struct sgx535_engine121_action *out, size_t capacity,
                              size_t *written);

#endif
