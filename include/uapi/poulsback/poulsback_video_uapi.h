/* SPDX-License-Identifier: MIT OR GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_VIDEO_UAPI_H
#define POULSBACK_VIDEO_UAPI_H
#include <linux/types.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* MSVDX video decode (GMA 500 / GMA 600). Both ioctls work on the render node,
 * so sandboxed clients need no master privileges. */
/* ABI 2: control-stream commands, render messages and render flags as in the open headers of AOSP
 * psb_video (dxva_fw_ctrl.h, dxva_msg.h, dxva_fw_flags.h); the MPEG-4 front-end state is the first
 * 0x440 bytes of the VEC RAM. INFO and SUBMIT both require the command ABI encoded by the
 * producer. */
#define POULSBACK_VIDEO_ABI 2U

/* Capability bits reported by DRM_IOCTL_PB_VIDEO_INFO.caps. */
#define POULSBACK_VIDEO_CAP_PRESENT (1U << 0)
#define POULSBACK_VIDEO_CAP_FW_READY (1U << 1)
#define POULSBACK_VIDEO_CAP_WEDGED (1U << 2)
#define POULSBACK_VIDEO_CAP_STRIDE_1280 (1U << 3)
/* With FW_READY: the CODEC_* bits name the codecs the booted firmware decodes
 * (the built-in firmware: all four). A
 * kernel that does not set CAP_CODECS decodes all four. */
#define POULSBACK_VIDEO_CAP_CODECS (1U << 4)
/* The kernel reports reset_gen and CAP_RETAINED (a kernel without this bit leaves both zero). */
#define POULSBACK_VIDEO_CAP_RESET_GEN (1U << 5)
/* A failed picture's buffers are still owned by the decoder: MSVDX may still write them until
 * the next reset or suspend, which increments reset_gen (a HOLD keeps them for good). */
#define POULSBACK_VIDEO_CAP_RETAINED (1U << 6)
/* The kernel reports max_msgs and max_cmd_bytes, the most render messages and command BO bytes
 * one submit may carry; a kernel without this bit takes POULSBACK_VIDEO_SUBMIT_MAX_MSGS and
 * POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES and leaves both zero. */
#define POULSBACK_VIDEO_CAP_SUBMIT_LIMITS (1U << 7)
#define POULSBACK_VIDEO_CAP_CODEC_MPEG2 (1U << 8)
#define POULSBACK_VIDEO_CAP_CODEC_H264 (1U << 9)
#define POULSBACK_VIDEO_CAP_CODEC_MPEG4 (1U << 10)
#define POULSBACK_VIDEO_CAP_CODEC_VC1 (1U << 11)

/* Supported linear NV12 stride buckets in poulsback_video_info.stride_mask. */
#define POULSBACK_VIDEO_STRIDE_512 (1U << 0)
#define POULSBACK_VIDEO_STRIDE_1024 (1U << 1)
#define POULSBACK_VIDEO_STRIDE_2048 (1U << 2)
#define POULSBACK_VIDEO_STRIDE_4096 (1U << 3)
#define POULSBACK_VIDEO_STRIDE_1280 (1U << 4)

/* Query MSVDX availability, hardware revision, supported stride buckets and
 * telemetry counters. Read-only; every field but abi must be zero on input.
 * reset_gen (with CAP_RESET_GEN): increments, wrapping, with every completed
 * reset, reload or suspend, which releases a failed picture's retained buffers;
 * a userspace that saw CAP_RETAINED may write those buffers again once
 * reset_gen differs from the value read then (never while CAP_WEDGED). */
struct poulsback_video_info {
    __u32 abi, flags, caps, chip_id;
    __u32 core_id, core_rev, stride_mask, failed_count;
    __u64 busy_ns;
    __u32 reset_gen;
    __u32 max_msgs, max_cmd_bytes; /* with CAP_SUBMIT_LIMITS, else 0 */
    __u32 reserved[1];
};

/* Submit one picture: its host->MTX render messages at [msg_offset,
 * msg_offset + msg_bytes) of cmd_bo_handle and the command streams they name.
 * bos[] lists every BO the job touches once (implicit reservation sync), the
 * command BO included; all must be GENERAL-class BOs of this file. The kernel
 * validates a private copy of every message, control stream, register write
 * and LLDMA descriptor against the listed BOs (docs/internals/video/va-driver.md), runs the
 * repacked copy from a kernel-owned buffer in MSVDX's own page directory, and
 * keeps the codec state of each 8-bit context_id (0..255; the upper bits are
 * reserved) in a kernel page. out_syncobj signals at hardware completion, with
 * an error when the job failed or the decoder entered HOLD. */
#define POULSBACK_VIDEO_BO_WRITE 1U
/* Every kernel takes POULSBACK_VIDEO_SUBMIT_MAX_MSGS render messages and a command BO of
 * POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES in one submit; one that sets CAP_SUBMIT_LIMITS takes
 * VIDEO_INFO.max_msgs and max_cmd_bytes (the _LARGE values here), so that a picture of many
 * slices goes in one submission. msg_bytes is always msg_count render messages. */
#define POULSBACK_VIDEO_SUBMIT_MAX_MSGS 128U
/* msg_bytes of POULSBACK_VIDEO_SUBMIT_MAX_MSGS messages: the bound that clients built against
 * it use. */
#define POULSBACK_VIDEO_SUBMIT_MAX_BYTES 4096U
#define POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES 131072U
#define POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE 1024U
#define POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES_LARGE 524288U
#define POULSBACK_VIDEO_SUBMIT_MAX_BOS 128U

struct poulsback_video_bo {
    __u32 handle, flags;
};

struct poulsback_video_submit {
    __u32 abi, flags, context_id, cmd_bo_handle;
    __u32 msg_offset, msg_count, bo_count, in_syncobj;
    __u64 bos;
    __u32 out_syncobj, msg_bytes;
    __u32 reserved[4];
};

#ifdef __KERNEL__
#include <drm/drm.h>
#else
#include <drm.h>
#endif
#define DRM_IOCTL_PB_VIDEO_INFO DRM_IOWR(DRM_COMMAND_BASE + 54, struct poulsback_video_info)
#define DRM_IOCTL_PB_VIDEO_SUBMIT DRM_IOW(DRM_COMMAND_BASE + 55, struct poulsback_video_submit)
#if defined(__cplusplus)
}
#endif
#endif
