/* SPDX-License-Identifier: MIT OR GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_EXEC_UAPI_H
#define POULSBACK_EXEC_UAPI_H
#include <linux/types.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Execution contexts of the GPU execution engine (docs/internals/kernel/execution.md).
 * The first context in a boot brings the engine up; it then owns the SGX for
 * the boot. */
#define POULSBACK_EXEC_ABI 1U

/* GPU_INFO: which SGX core the device has and what the driver runs on it. Read-only software state,
 * on the primary node too; every field but abi must be zero on input. A device without CAP_ENGINE
 * answers this ioctl alone and has no render node. A kernel without the ioctl refuses it with EINVAL
 * and drives only SGX535, with both capabilities. The abi is the query's own and never changes, so
 * EINVAL has no other meaning for a client that sends the rest zero. */
#define POULSBACK_GPU_INFO_ABI 1U
#define POULSBACK_GPU_CORE_SGX535 0x01130000U
#define POULSBACK_GPU_CORE_SGX545 0x01150000U
#define POULSBACK_GPU_CAP_ENGINE (1U << 0) /* contexts, SUBMIT and buffer objects */
#define POULSBACK_GPU_CAP_2D (1U << 1)     /* a 2D core: SUBMIT_2D */
struct poulsback_gpu_info {
    __u32 abi, caps;
    __u32 core_id, core_revision; /* the core's own registers; revision 1.2.1 is 0x00010201 */
    __u32 reserved[4];
};

struct poulsback_context_create {
    __u32 abi, flags, handle;
    __u32 reserved[5];
};
struct poulsback_context_destroy {
    __u32 abi, handle;
    __u32 reserved[2];
};
/* Snapshot every job published on this context before the ioctl's boundary.
 * On success out_syncobj receives a fence for all of them; an earlier failure
 * remains an error in later snapshots of the same context. */
struct poulsback_context_fence {
    __u32 abi, context, out_syncobj, flags;
    __u32 reserved[4];
};

/* CONTEXT_STATUS: how far a context's jobs are, without a wait. A context's 3D jobs (SUBMIT) and its
 * 2D jobs (SUBMIT_2D) are each numbered from 1 in the order they were queued; a refused one gets no
 * number. `done_3d` and `done_2d` are the last number up to which every job has ended, well or not.
 * `error` is 0 or the negative errno of a failed job of the context. Once not 0 it stays so for the
 * context's life, but which job's error it is can change while others end. With it 0 every job up to
 * those numbers succeeded; with it set only a job's own fence tells whether that job did. Every
 * field but abi and context is zero on input. */
struct poulsback_context_status {
    __u32 abi, context;
    __s32 error;
    __u32 reserved;
    __u64 done_3d, done_2d;
};

/* SUBMIT: one TA -> 3D job of `width` x `height` on a context. The BO list
 * names every buffer the job reads or writes (implicit sync through their
 * reservations), each it writes flagged POULSBACK_SUBMIT_BO_WRITE; a ZLS store
 * base (0x488, 0x490) on a BO without the flag is refused, and so is the flag
 * on a CODE BO. Each phase lists
 * every register of its fixed register table once (docs/internals/kernel/engine.md);
 * an address register names a BO by 1 + its index in the list (value 0,
 * bo_offset into the BO), a plain one has bo = 0. The kernel adds the scene,
 * DPM, cache and kick registers itself. */
#define POULSBACK_SUBMIT_BO_WRITE 1U
#define POULSBACK_SUBMIT_MAX_BOS 128U
#define POULSBACK_SUBMIT_MAX_REGS 32U
#define POULSBACK_SUBMIT_MAX_SIZE 2048U

struct poulsback_submit_bo {
    __u32 handle, flags;
};
struct poulsback_submit_reg {
    __u32 offset, value, bo, bo_offset;
};
/* An occlusion query's counters: `query_mask` names the ISP's visibility
 * counters (VISREG 0-7) the job's draws count into; the kernel clears them
 * before its raster and, after it and before the job's fence signals, writes
 * each named one as a u32 at `query_offset` + 4 * counter into the BO that
 * `query_bo` names (1 + its index in the list; listed WRITE, CPU write-back,
 * 32 bytes from the offset inside it). All three are 0 without a query.
 * `continuation`: the background of a render that continues the scene after a
 * partial render (docs/internals/kernel/engine.md): bits 7:0 name a PARAMETER BO (1 +
 * its index in the list) whose offset 0 holds a background object that loads
 * the target, bits 29:24 its TSPDATASIZE, as in BGOBJTAG. 0: none, and the
 * job's scene cannot be split. On SGX545 a job with one can be split, too, when ZLSCTL (0x480)
 * is 0 and no ZLS base is bound: that promises that no draw depends on the depth or stencil which
 * an earlier draw of the job left, as a partial render loses both. Else its ZLSCTL gives the planes
 * (bit 20) in rows that hold the frame, and both depth bases are bound, and both stencil bases if its
 * draws use a stencil. A job that cannot be split is not refused: it is lost when its scene outgrows the parameter memory. */
/* `flags`: POULSBACK_SUBMIT_RASTER_ONLY, a raster pass with no TA pass
 * (docs/internals/kernel/engine.md, "Raster-only jobs"): no TA registers, no
 * occlusion query and no continuation; ZLSCTL (0x480) 0 and ISP_IPFMISC
 * (0x414) with PROCESSEMPTY (bit 8). The kernel renders the job's
 * `width` x `height` tiles as empty regions, so only the background object
 * (BGOBJTAG, BGOBJ, BGOBJDEPTH) and the pixel program draw. Its rasters keep
 * the context's submission order with its other 3D jobs.
 * POULSBACK_SUBMIT_TA_NO_TEXTURES: the job's TA pass samples no texture (no
 * vertex program reads a listed BO), so it may run beside the rasters of 3D
 * jobs ahead of it in the same address space. Without the flag the TA may
 * read what those rasters write: it starts only once every raster ahead has
 * ended (the safe default for a client that does not know the flag). Not with
 * RASTER_ONLY. */
#define POULSBACK_SUBMIT_RASTER_ONLY 1U
#define POULSBACK_SUBMIT_TA_NO_TEXTURES 2U
/* `flags`: POULSBACK_SUBMIT_DRAW_MASK_CUT, the job's draws cut the ISP draw mask
 * (docs/internals/kernel/engine.md, split scenes): its partial renders are counted, and
 * `mask_bo` names the scratch that keeps the mask across them. Not with RASTER_ONLY.
 * `mask_bo`: 1 + the index of a BO listed WRITE, not one a ZLS base names, holding an
 * F32Z depth plane at offset 0 and a 1-byte stencil plane at `mask_stencil` (16-byte
 * aligned), both at the job's ZLS pitch and its rows padded to 32, inside 0xcb0's
 * 256 MiB window. Both 0: none, which a job that can split (its ZLS planes' bases bound and a
 * `continuation`) with DRAW_MASK_CUT may not have: SUBMIT refuses it with ENOSPC before queueing,
 * as its partial renders would lose the mask. On SGX545 the job's own depth plane keeps the mask
 * and `mask_bo` is refused; a job that can split without one gets the ENOSPC there. A caller may
 * pass a shorter struct: the rest reads as 0. */
#define POULSBACK_SUBMIT_DRAW_MASK_CUT 4U
#define POULSBACK_SUBMIT_CONTINUATION_BO 0xffU
#define POULSBACK_SUBMIT_CONTINUATION_TSP 0x3f000000U
struct poulsback_submit {
    __u32 abi, flags, context, width, height;
    __u32 bo_count, ta_reg_count, raster_reg_count;
    __u64 bos, ta_regs, raster_regs;
    __u32 in_syncobj, out_syncobj;
    __u32 query_bo, query_offset, query_mask;
    __u32 continuation;
    __u32 mask_bo, mask_stencil;
};

/* SUBMIT_2D: a list of fills, copies and blends for the 2D core on a context, in
 * order. Surfaces are linear views of 2D-class BOs from the BO list (whose
 * `flags` are 0: the kernel derives reads and writes from the operations).
 * Each operation is clipped to its surfaces and, with POULSBACK_2D_CLIP, to
 * `clip` in destination coordinates; an empty result is a no-op. Fields an
 * operation does not use are 0. */
#define POULSBACK_2D_MAX_BOS 16U
#define POULSBACK_2D_MAX_SURFACES 16U
#define POULSBACK_2D_MAX_OPS 256U
/* Pixels a job may write after clipping: about half a second of the 2D core,
 * a quarter of the job timeout. A client splits larger work into jobs. */
#define POULSBACK_2D_MAX_PIXELS (1U << 25)

#define POULSBACK_2D_ARGB8888 1U
#define POULSBACK_2D_XRGB8888 2U
#define POULSBACK_2D_RGB565 3U

#define POULSBACK_2D_FILL 1U
#define POULSBACK_2D_COPY 2U
#define POULSBACK_2D_OVER 3U
#define POULSBACK_2D_CLIP 1U
/* A COPY turned by 180 degrees. */
#define POULSBACK_2D_TURN_180 2U
/* The pixels one OVER or turned COPY may write after clipping. */
#define POULSBACK_2D_MAX_SLOW_PIXELS (1U << 16)

/* `offset` into the BO is a multiple of 8, `stride` a multiple of
 * POULSBACK_2D_STRIDE_ALIGN up to POULSBACK_2D_MAX_STRIDE bytes and at least a
 * row (so a 32 bpp surface is at most POULSBACK_2D_MAX_WIDTH_32BPP pixels
 * wide); width and height 1 to POULSBACK_2D_MAX_DIM; every row is inside the BO. */
#define POULSBACK_2D_STRIDE_ALIGN 128U
#define POULSBACK_2D_MAX_STRIDE 16256U
#define POULSBACK_2D_MAX_DIM 4095U
#define POULSBACK_2D_MAX_WIDTH_32BPP (POULSBACK_2D_MAX_STRIDE / 4U)
struct poulsback_2d_surface {
    __u32 bo, offset, stride, width, height, format;
    __u32 reserved[2];
};
struct poulsback_2d_rect {
    __s32 x, y;
    __u32 width, height;
};
/* `rop` is an X11 GX function (0-15) of the fill pixel or source and the
 * destination. FILL: `pixel` in the destination's format. COPY: from `src`
 * at (`src_x`, `src_y`), the same format as `dst`; one surface onto itself
 * copies as if through a temporary, two different views of one BO are refused.
 * With TURN_180 the source rectangle there, of `rect`'s extents, is turned,
 * `rop` is 3 (GXcopy) and the two BOs differ. OVER: ARGB8888 with
 * premultiplied colours from `src` at (`src_x`, `src_y`) over an ARGB8888 or
 * XRGB8888 `dst` in another BO; `rop` is 0. */
struct poulsback_2d_op {
    __u32 kind, flags, rop, dst, src, pixel;
    struct poulsback_2d_rect rect;
    __s32 src_x, src_y;
    struct poulsback_2d_rect clip;
};
struct poulsback_submit_2d {
    __u32 abi, flags, context, bo_count, surface_count, op_count;
    __u64 bos, surfaces, ops;
    __u32 in_syncobj, out_syncobj;
    __u32 reserved[4];
};

/* SUBMIT and SUBMIT_2D results (docs/internals/kernel/execution.md, "Submission
 * results"). A job is queued exactly when the ioctl's handler returns 0: the
 * out-syncobj then holds the job's fence, which is also on the BOs'
 * reservations, and the job's outcome is that fence (any error on it: the job
 * did not complete, though it may have started). Any other return is "not queued": nothing was
 * armed, no fence was added, both syncobjs are untouched and the kernel keeps
 * nothing of the request. The errno names the class:
 *   capacity, retry after waiting, flushing or splitting:
 *     ENOSPC (BO budget, after its reclaim wait; all scene slots), ENOMEM
 *     (kernel memory); a DRAW_MASK_CUT job that can split without `mask_bo` gets ENOSPC each time;
 *   interrupted, repeat the request: EINTR, EAGAIN;
 *   invalid, a client error: EINVAL, ENOENT;
 *   refused, a CPU route may take it: EOPNOTSUPP (SUBMIT_2D);
 *   unavailable, no acceleration: ENODEV, EBUSY;
 *   lost until reboot: EIO.
 * After a recovery the GPU runs on, but a file whose address space the recovery
 * held is lost: its SUBMIT, SUBMIT_2D and BO_CREATE return EIO, and the fences of the
 * jobs it queued before complete with EIO.
 * EFAULT is the one ambiguous result: a request pointer the kernel could not
 * read (not queued) or DRM's copy-out of the arguments after a queued job.
 * A client treats EFAULT and any errno not listed here as possibly queued. */

#ifdef __KERNEL__
#include <drm/drm.h>
#else
#include <drm.h>
#endif
#define DRM_IOCTL_PB_CONTEXT_CREATE DRM_IOWR(DRM_COMMAND_BASE + 48, struct poulsback_context_create)
#define DRM_IOCTL_PB_CONTEXT_DESTROY                                                               \
    DRM_IOWR(DRM_COMMAND_BASE + 49, struct poulsback_context_destroy)
#define DRM_IOCTL_PB_SUBMIT DRM_IOWR(DRM_COMMAND_BASE + 50, struct poulsback_submit)
#define DRM_IOCTL_PB_SUBMIT_2D DRM_IOWR(DRM_COMMAND_BASE + 52, struct poulsback_submit_2d)
#define DRM_IOCTL_PB_CONTEXT_FENCE DRM_IOW(DRM_COMMAND_BASE + 53, struct poulsback_context_fence)
#define DRM_IOCTL_PB_GPU_INFO DRM_IOWR(DRM_COMMAND_BASE + 59, struct poulsback_gpu_info)
#define DRM_IOCTL_PB_CONTEXT_STATUS DRM_IOWR(DRM_COMMAND_BASE + 60, struct poulsback_context_status)
#if defined(__cplusplus)
}
#endif
#endif
