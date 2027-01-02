// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX_ENGINE_H
#define SGX_ENGINE_H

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
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

/* CPU construction only: the kernel authenticates the owners and executes the actions. */
#define SGX535_ENGINE_REVISION UINT32_C(0x00010201)
#define SGX_ENGINE_DPM_ACTIONS 21u
#define SGX535_ENGINE_BOOTSTRAP_ACTIONS 17u
#define SGX535_ENGINE_TA_ACTIONS 30u
#define SGX535_ENGINE_RASTER_ACTIONS 20u /* at most */
#define SGX_ENGINE_ADDRESS_WINDOW UINT64_C(0x10000000)

enum sgx_engine_status {
    SGX_ENGINE_OK = 0,
    SGX_ENGINE_INVALID,
    SGX_ENGINE_UNSUPPORTED,
    SGX_ENGINE_RANGE,
    SGX_ENGINE_ALIGNMENT,
    SGX_ENGINE_NO_SPACE,
    SGX_ENGINE_STALE,
    SGX_ENGINE_PENDING,
    SGX_ENGINE_HELD
};

enum sgx_engine_action_kind {
    SGX_ENGINE_WRITE = 1,
    SGX_ENGINE_WAIT_SET,
    SGX_ENGINE_WAIT_CLEAR,
    /* An ordered read: value and mask are zero, and nothing is compared. */
    SGX_ENGINE_READBACK = 4
};

struct sgx_engine_action {
    uint32_t kind;
    uint32_t offset;
    uint32_t value;
    uint32_t mask;
};

/* Standard small-scene branch: no wide scene or doubled-region variant. allocation_bytes includes
 * the scene root, region lists and control tail. */
struct sgx_engine_scene {
    uint32_t width, height;
    uint32_t words[16];
    uint32_t allocation_bytes;
    uint32_t clear_page_start, clear_page_count;
};

typedef enum sgx_engine_status sgx_engine_scene_builder(uint32_t width, uint32_t height,
                                                        struct sgx_engine_scene *out);
sgx_engine_scene_builder sgx535_engine_scene_build;
/* A scene of TILES tiles on an axis has two macrotiles on it, the first this many tiles wide (the 2
 * x 2 split in docs/internals/mesa/frames.md). The DPM keeps each macrotile's parameter pages in a
 * list of its own. */
uint32_t sgx_engine_macrotile_tiles(uint32_t tiles);

/* Bytes a scene binding needs with ARRAYS region-header arrays (1 or 2); 0 for another count. */
#define SGX_ENGINE_REGION_ARRAYS 2u
uint32_t sgx_engine_scene_bytes(const struct sgx_engine_scene *scene, uint32_t arrays);

/* GPU byte addresses. The parameter storage lies in one aligned 256 MiB RASTGEOM window, to which
 * its page indices are relative; the free-list table's address is a full SGX VA. Different storage
 * IDs mean nonaliasing backing storage, which this builder cannot check. */
/* DPM page thresholds. LEGACY: TA, ZLS and global at pages - 0x600, PDS at pages - 0x640. ENGINE
 * (the GPU engine's, SGX535 rev 1.2.1): TA and global beyond the pool (pages + 0x10, global with
 * its policy bit), ZLS at pages - 477 and PDS at ZLS - 473. SGX545: ZLS and global (with that bit)
 * at pages - 4, PDS 256 below. */
enum sgx_engine_thresholds {
    SGX_ENGINE_THRESHOLDS_LEGACY = 0,
    SGX_ENGINE_THRESHOLDS_ENGINE,
    SGX_ENGINE_THRESHOLDS_SGX545
};

struct sgx_engine_dpm {
    uint64_t table_storage, table_gpu_va_bytes, table_allocation_bytes;
    uint64_t parameter_storage, parameter_gpu_va_bytes, parameter_bytes;
    uint64_t raster_geometry_base_bytes;
    uint32_t thresholds;
    /* Each list's load waits for its own end and nothing follows the second (SGX545); else both are
     * waited for together, then the DPM's event memory is set up. */
    bool load_waits;
};

/* Both the TA and the 3D load must be observed before their acknowledgement, which itself proves no
 * completion; the executor checks every wait. Errors leave output and written untouched. Inputs,
 * output and written must not overlap. */
enum sgx_engine_status sgx_engine_dpm_build(const struct sgx_engine_dpm *dpm,
                                            struct sgx_engine_action *out, size_t capacity,
                                            size_t *written);

/* Revision 121 with every context mode selector zero. Reset, PD ownership, clock policy, MMU
 * invalidation, IRQ writes and initial event clearing are the caller's. */
extern const struct sgx_engine_action sgx535_engine_bootstrap[SGX535_ENGINE_BOOTSTRAP_ACTIONS];

struct sgx_engine_scene_binding {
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
 * idle). */
enum sgx_engine_status sgx535_engine_ta_build(const struct sgx_engine_scene_binding *scene,
                                              struct sgx_engine_action *out, size_t capacity,
                                              size_t *written);
/* What one 3D pass's program differs in from another's. */
struct sgx_engine_raster {
    uint32_t regions;       /* ISP_RGN_BASE */
    uint32_t next_regions;  /* SGX545: the storage's other array, which the next TA fills */
    uint32_t width, height; /* SGX545 with no_ta: the picture's */
    uint32_t order;         /* SGX545 with no_ta: ISP_RENDER as the job names it, or 0 */
    bool no_ta;             /* no TA filled the regions: the 3D frees no parameter pages */
    bool in_split;          /* PARTIAL_RENDER and the LSS context stay as the caller set them */
    bool
        beside_ta; /* vertex tasks may run: without the USE cache invalidate, which needs them idle */
};
/* The GPU addresses of the region-header arrays of the render of SCENE, whose size BUILD, the core's
 * scene function, lays out: the one its TA fills and the storage's other one. An error leaves RASTER
 * untouched. */
enum sgx_engine_status sgx_engine_regions(sgx_engine_scene_builder *build,
                                          const struct sgx_engine_scene_binding *scene,
                                          struct sgx_engine_raster *raster);
/* The 3D pass, its kick last: at most SGX535_ENGINE_RASTER_ACTIONS into out; returns their
 * count. The TA left the scene resident in its DPM context, so the program emits no state/control
 * memory LOAD, which would load a state table this TA never stored. */
size_t sgx535_engine_raster_build(const struct sgx_engine_raster *raster,
                                  struct sgx_engine_action *out);

#endif
