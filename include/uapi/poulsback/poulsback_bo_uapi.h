/* SPDX-License-Identifier: MIT OR GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_BO_UAPI_H
#define POULSBACK_BO_UAPI_H
#include <linux/types.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Buffer objects in a per-file SGX address space (docs/internals/kernel/memory.md). */
#define POULSBACK_BO_ABI 1U

/* CPU placement: write-back pages with snooped GPU access (default), or
 * write-combined pages with non-snooped GPU access. The CODE class takes only
 * CPU_WC. */
#define POULSBACK_BO_CPU_WC 1U
/* Scanout: a KMS framebuffer may be made of it (ADDFB2). Only with CPU_WC, in
 * the GENERAL or 2D class, at most POULSBACK_BO_SCANOUT_MAX_BYTES. */
#define POULSBACK_BO_SCANOUT 2U
#define POULSBACK_BO_SCANOUT_MAX_BYTES (16U << 20)
/* No wait: a creation over the budget fails with -ENOSPC at once instead of
 * waiting for storage that only unreleased jobs hold. Not kept in the BO. */
#define POULSBACK_BO_NO_WAIT 4U
/* A 2D view (BO_INFO's POULSBACK_BO_FEATURE_2D_VIEW): a new object of the 2D
 * class over the pages of `parent`, a CPU_WC GENERAL BO of the same file that
 * has no live view, so the 2D core, which addresses only the 2D class, can
 * read and write those pages. bo_class is POULSBACK_BO_CLASS_2D, size the
 * parent's size, no other flag but NO_WAIT; the view is CPU_WC like its
 * parent, keeps the parent alive and shares its reservation (fences), takes
 * no budget, and has no CPU map, export, display use or decoder use
 * (docs/internals/kernel/memory.md, 2D views). */
#define POULSBACK_BO_VIEW_2D 8U

/* VA class: which range of the file's address space the BO lives in. The kernel chooses the range by
 * the GPU core and the address in it; a client takes gpu_va as it comes. */
#define POULSBACK_BO_CLASS_GENERAL 0U
#define POULSBACK_BO_CLASS_PDS 1U
#define POULSBACK_BO_CLASS_CODE 2U
#define POULSBACK_BO_CLASS_DEPTH 3U
#define POULSBACK_BO_DEPTH_MAX_BYTES (20U << 20) /* a larger DEPTH BO fails with -E2BIG */
/* Images: what the 2D core reaches or, on a core without one, what the texture unit may sample. */
#define POULSBACK_BO_CLASS_2D 4U
/* Background objects: addressed relative to the 3D request base 0x30000000. */
#define POULSBACK_BO_CLASS_PARAMETER 5U

struct poulsback_bo_create {
    __u32 abi, flags, bo_class, handle;
    __u64 size, gpu_va, mmap_offset;
    /* parent: with POULSBACK_BO_VIEW_2D, the parent's handle (reserved[0]);
     * the other words stay zero. A view's create fails with -ENOENT (no such
     * parent), -EBUSY (the parent has a view), -EINVAL (any other parent,
     * size or flag) or any BO_CREATE error. */
    union {
        __u32 reserved[4];
        __u32 parent;
    };
};
/* BO_INFO's features: what this kernel offers beyond ABI 1. The field is reserved[0] under another
 * name, so like every output field it is zero on input (EINVAL otherwise); a kernel without a
 * feature leaves its bit clear. */
#define POULSBACK_BO_FEATURE_DISPLAY_WAIT 1U
/* SUBMIT splits a job whose raster ZLSCTL has no store bit through the planes its store
 * format holds (docs/internals/kernel/engine.md, split scenes); a kernel without it splits only a
 * job with ZSTOREEN, so a client keeps the store bits there. */
#define POULSBACK_BO_FEATURE_NOSTORE_SPLIT 2U
/* BO_CREATE takes POULSBACK_BO_VIEW_2D. */
#define POULSBACK_BO_FEATURE_2D_VIEW 4U
/* BO_CODE_WRITE exists, and is the CPU's only way to write a CODE BO. */
#define POULSBACK_BO_FEATURE_CODE_WRITE 8U
/* SUBMIT_2D takes POULSBACK_2D_TURN_180. */
#define POULSBACK_BO_FEATURE_2D_TURN 16U
/* SUBMIT_2D takes POULSBACK_2D_OVER. */
#define POULSBACK_BO_FEATURE_2D_OVER 32U
/* CONTEXT_STATUS exists (poulsback_exec_uapi.h). */
#define POULSBACK_BO_FEATURE_CONTEXT_STATUS 64U
struct poulsback_bo_info {
    __u32 abi, handle, flags, bo_class;
    __u64 size, gpu_va, mmap_offset;
    union {
        __u32 reserved[4];
        __u32 features;
    };
};
/* Waits until no display plane reads the BO: until it has no display pin, the
 * mapping a primary plane's typed image (until that image retires) or an
 * overlay image (until the load that replaced it is done) holds. A BO that
 * was never shown, or that nothing shows any more, returns 0 at once. Render
 * nodes too; no modeset lock is taken.
 * timeout_ns: in, the relative limit (0: only check; negative: none); out,
 * what is left of it (0 after a timeout). Returns 0 or -ETIMEDOUT; -ENOENT
 * for a handle that names no BO of this driver (BO_INFO's answer), -EINVAL
 * for a bad abi or a nonzero reserved word. A signal ends the wait with
 * -ERESTARTSYS after the time left is written back: the call restarts
 * itself under SA_RESTART, otherwise it fails with EINTR and a retry with
 * the same struct keeps the limit.
 * A held overlay or HDMI unit keeps every image it shows (its engine's state
 * is unknown, so their pages stay mapped), so on such a BO a negative limit
 * waits until a signal: callers pass a finite one. */
struct poulsback_bo_display_wait {
    __u32 abi, handle;
    __s64 timeout_ns;
    __u32 reserved[2];
};
/* Writes shader code into a CODE BO: `size` bytes at the user pointer `data` go to `offset`, both
 * multiples of 8 and inside the BO, size not 0. The kernel checks each instruction before it stores
 * it (docs/internals/kernel/memory.md, "Checked code") and stores page by page.
 * -EINVAL with a nonzero refused_word: the instruction at BO offset refused_offset, whose high word
 * that is, is refused; the BO pages before its page are stored, its page and the later ones are
 * unchanged. Other errors: -EINVAL (a bad field, or not a CODE BO), -ENOENT (no BO of this driver),
 * -EFAULT (earlier pages may be stored), -ENOMEM or -EINTR (nothing is stored), -EIO (the file's
 * address space is held after a loss), -ENODEV (no device). The outputs are zero on input, also in a
 * structure used again after a refusal. */
struct poulsback_bo_code_write {
    __u32 abi, handle;
    __u64 offset, size, data;
    __u64 refused_offset;
    __u32 refused_word, reserved;
};
/* The mode of a lit CRTC and the pitch of the primary framebuffer that covers it, a typed
 * framebuffer preferred, else the first. The primary may be XRGB8888 or ARGB8888; format reports
 * XRGB8888. Every field but abi is zero on input, and all are zero when no CRTC qualifies. */
struct poulsback_display_info {
    __u32 abi, width, height, stride, format;
    __u32 reserved[3];
};
/* The most memory that BOs outside the display's reserve and scenes can hold together, of all files,
 * and how much of it is left at this moment for further creations together, each within the limit of
 * its class. No figure is one file's own, but the room moves with every file's creations
 * (docs/internals/kernel/memory.md, "Backing budget"). Every field but abi is zero on input. A kernel
 * without the request answers -EINVAL. */
struct poulsback_bo_budget {
    __u32 abi, reserved[3];
    __u64 ordinary_bytes, ordinary_free_bytes;
};

#ifdef __KERNEL__
#include <drm/drm.h>
#else
#include <drm.h>
#endif
#define DRM_IOCTL_PB_BO_CREATE DRM_IOWR(DRM_COMMAND_BASE + 46, struct poulsback_bo_create)
#define DRM_IOCTL_PB_BO_INFO DRM_IOWR(DRM_COMMAND_BASE + 47, struct poulsback_bo_info)
#define DRM_IOCTL_PB_DISPLAY_INFO DRM_IOWR(DRM_COMMAND_BASE + 51, struct poulsback_display_info)
#define DRM_IOCTL_PB_BO_DISPLAY_WAIT                                                               \
    DRM_IOWR(DRM_COMMAND_BASE + 56, struct poulsback_bo_display_wait)
#define DRM_IOCTL_PB_BO_CODE_WRITE DRM_IOWR(DRM_COMMAND_BASE + 57, struct poulsback_bo_code_write)
#define DRM_IOCTL_PB_BO_BUDGET DRM_IOWR(DRM_COMMAND_BASE + 58, struct poulsback_bo_budget)
#if defined(__cplusplus)
}
#endif
#endif
