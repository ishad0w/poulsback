// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Compile-time wire compatibility; no device is opened. The layouts use
 * fixed-width fields and explicit padding, so i386 and x86_64 agree. */
#include <stddef.h>
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_video_uapi.h"
_Static_assert(sizeof(struct poulsback_bo_create) == 56, "BO create ABI1");
_Static_assert(sizeof(struct poulsback_bo_info) == 56, "BO info ABI1");
_Static_assert(POULSBACK_BO_CPU_WC == 1 && POULSBACK_BO_SCANOUT == 2 && POULSBACK_BO_NO_WAIT == 4,
               "BO creation flags");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_BO_CREATE) == 0x6e, "BO create slot46");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_BO_INFO) == 0x6f, "BO info slot47");
_Static_assert(sizeof(struct poulsback_display_info) == 32, "display info ABI1");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_DISPLAY_INFO) == 0x73, "display info slot51");
_Static_assert(offsetof(struct poulsback_bo_info, features) == 40 &&
                   offsetof(struct poulsback_bo_info, reserved) == 40 &&
                   sizeof(((struct poulsback_bo_info *)0)->reserved) == 16 &&
                   POULSBACK_BO_FEATURE_DISPLAY_WAIT == 1 &&
                   POULSBACK_BO_FEATURE_NOSTORE_SPLIT == 2,
               "BO info features is reserved[0], reserved keeps its four words");
_Static_assert(sizeof(struct poulsback_bo_display_wait) == 24 &&
                   offsetof(struct poulsback_bo_display_wait, timeout_ns) == 8,
               "BO display wait ABI1");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_BO_DISPLAY_WAIT) == 0x78, "BO display wait slot56");
/* DRM copies the remaining timeout back to the caller only for an _IOC_READ command */
_Static_assert(_IOC_DIR(DRM_IOCTL_PB_BO_DISPLAY_WAIT) == (_IOC_READ | _IOC_WRITE),
               "BO display wait returns the remaining timeout");
_Static_assert(sizeof(struct poulsback_bo_code_write) == 48 &&
                   offsetof(struct poulsback_bo_code_write, refused_offset) == 32 &&
                   offsetof(struct poulsback_bo_code_write, refused_word) == 40 &&
                   POULSBACK_BO_FEATURE_CODE_WRITE == 8,
               "BO code write ABI1");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_BO_CODE_WRITE) == 0x79, "BO code write slot57");
_Static_assert(_IOC_DIR(DRM_IOCTL_PB_BO_CODE_WRITE) == (_IOC_READ | _IOC_WRITE),
               "BO code write returns the refused instruction");
_Static_assert(sizeof(struct poulsback_bo_budget) == 32 &&
                   offsetof(struct poulsback_bo_budget, ordinary_bytes) == 16 &&
                   offsetof(struct poulsback_bo_budget, ordinary_free_bytes) == 24,
               "BO budget ABI1");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_BO_BUDGET) == 0x7a, "BO budget slot58");
_Static_assert(_IOC_DIR(DRM_IOCTL_PB_BO_BUDGET) == (_IOC_READ | _IOC_WRITE),
               "BO budget returns the limit and the room");
_Static_assert(sizeof(struct poulsback_context_create) == 32, "context create ABI1");
_Static_assert(sizeof(struct poulsback_context_destroy) == 16, "context destroy ABI1");
_Static_assert(sizeof(struct poulsback_context_fence) == 32, "context fence ABI1");
_Static_assert(offsetof(struct poulsback_context_fence, reserved) == 16, "context fence padding");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_CONTEXT_FENCE) == 0x75, "context fence slot53");
_Static_assert(_IOC_DIR(DRM_IOCTL_PB_CONTEXT_FENCE) == _IOC_WRITE, "context fence input only");
_Static_assert(sizeof(struct poulsback_context_status) == 32 &&
                   offsetof(struct poulsback_context_status, error) == 8 &&
                   offsetof(struct poulsback_context_status, done_3d) == 16 &&
                   offsetof(struct poulsback_context_status, done_2d) == 24 &&
                   POULSBACK_BO_FEATURE_CONTEXT_STATUS == 64,
               "context status ABI1");
_Static_assert(DRM_IOCTL_PB_CONTEXT_STATUS == DRM_IOWR(0x7c, struct poulsback_context_status),
               "context status slot60");
_Static_assert(sizeof(struct poulsback_gpu_info) == 32 &&
                   offsetof(struct poulsback_gpu_info, core_id) == 8 &&
                   offsetof(struct poulsback_gpu_info, reserved) == 16 &&
                   POULSBACK_GPU_CAP_ENGINE == 1 && POULSBACK_GPU_CAP_2D == 2,
               "GPU info ABI1");
_Static_assert(DRM_IOCTL_PB_GPU_INFO == DRM_IOWR(0x7b, struct poulsback_gpu_info),
               "GPU info slot59");
_Static_assert(sizeof(struct poulsback_submit_bo) == 8, "submit BO ABI1");
_Static_assert(sizeof(struct poulsback_submit_reg) == 16, "submit register ABI1");
_Static_assert(sizeof(struct poulsback_submit) == 88, "submit ABI1 with the mask scratch");
/* the draw-mask scratch extends the struct; DRM reads a shorter caller's tail as 0 */
_Static_assert(offsetof(struct poulsback_submit, mask_bo) == 80 &&
                   offsetof(struct poulsback_submit, mask_stencil) == 84,
               "submit mask scratch words");
_Static_assert((POULSBACK_SUBMIT_DRAW_MASK_CUT &
                (POULSBACK_SUBMIT_RASTER_ONLY | POULSBACK_SUBMIT_TA_NO_TEXTURES)) == 0,
               "submit flags");
/* the occlusion query's words and the continuation take the four reserved ones */
_Static_assert(offsetof(struct poulsback_submit, query_bo) == 64 &&
                   offsetof(struct poulsback_submit, query_offset) == 68 &&
                   offsetof(struct poulsback_submit, query_mask) == 72 &&
                   offsetof(struct poulsback_submit, continuation) == 76,
               "submit query and continuation words");
_Static_assert((POULSBACK_SUBMIT_CONTINUATION_BO & POULSBACK_SUBMIT_CONTINUATION_TSP) == 0 &&
                   POULSBACK_SUBMIT_MAX_BOS <= POULSBACK_SUBMIT_CONTINUATION_BO,
               "continuation BO index and TSPDATASIZE fields");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_CONTEXT_CREATE) == 0x70, "context create slot48");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_CONTEXT_DESTROY) == 0x71, "context destroy slot49");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_SUBMIT) == 0x72, "submit slot50");
_Static_assert(sizeof(struct poulsback_2d_surface) == 32, "2D surface ABI1");
_Static_assert(sizeof(struct poulsback_2d_rect) == 16, "2D rectangle ABI1");
_Static_assert(sizeof(struct poulsback_2d_op) == 64, "2D operation ABI1");
_Static_assert(offsetof(struct poulsback_2d_op, clip) == 48, "2D operation clip");
_Static_assert(sizeof(struct poulsback_submit_2d) == 72, "submit 2D ABI1");
_Static_assert(offsetof(struct poulsback_submit_2d, bos) == 24, "submit 2D pointers");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_SUBMIT_2D) == 0x74, "submit 2D slot52");
_Static_assert(POULSBACK_2D_ARGB8888 == 1 && POULSBACK_2D_XRGB8888 == 2 &&
                   POULSBACK_2D_RGB565 == 3 && POULSBACK_2D_FILL == 1 && POULSBACK_2D_COPY == 2 &&
                   POULSBACK_2D_CLIP == 1 && POULSBACK_2D_OVER == 3 && POULSBACK_2D_TURN_180 == 2 &&
                   POULSBACK_2D_MAX_SLOW_PIXELS == 65536 && POULSBACK_BO_FEATURE_2D_TURN == 16 &&
                   POULSBACK_BO_FEATURE_2D_OVER == 32,
               "2D values ABI1");
_Static_assert(POULSBACK_BO_VIEW_2D == 8 && POULSBACK_BO_FEATURE_2D_VIEW == 4, "2D view ABI1");
_Static_assert(POULSBACK_VIDEO_ABI == 2, "video ABI2");
_Static_assert(sizeof(struct poulsback_video_info) == 56 &&
                   offsetof(struct poulsback_video_info, stride_mask) == 24 &&
                   offsetof(struct poulsback_video_info, busy_ns) == 32 &&
                   offsetof(struct poulsback_video_info, reset_gen) == 40 &&
                   offsetof(struct poulsback_video_info, max_msgs) == 44 &&
                   offsetof(struct poulsback_video_info, max_cmd_bytes) == 48,
               "video info ABI2");
_Static_assert(sizeof(struct poulsback_video_bo) == 8, "video BO ABI2");
_Static_assert(sizeof(struct poulsback_video_submit) == 64 &&
                   offsetof(struct poulsback_video_submit, msg_offset) == 16 &&
                   offsetof(struct poulsback_video_submit, bos) == 32 &&
                   offsetof(struct poulsback_video_submit, out_syncobj) == 40 &&
                   offsetof(struct poulsback_video_submit, msg_bytes) == 44,
               "video submit ABI2");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_VIDEO_INFO) == 0x76 &&
                   _IOC_DIR(DRM_IOCTL_PB_VIDEO_INFO) == (_IOC_READ | _IOC_WRITE),
               "video info slot54");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_VIDEO_SUBMIT) == 0x77 &&
                   _IOC_DIR(DRM_IOCTL_PB_VIDEO_SUBMIT) == _IOC_WRITE,
               "video submit slot55");
_Static_assert(POULSBACK_VIDEO_CAP_PRESENT == 1 && POULSBACK_VIDEO_CAP_FW_READY == 2 &&
                   POULSBACK_VIDEO_CAP_WEDGED == 4 && POULSBACK_VIDEO_CAP_STRIDE_1280 == 8 &&
                   POULSBACK_VIDEO_CAP_CODECS == 16 && POULSBACK_VIDEO_CAP_RESET_GEN == 32 &&
                   POULSBACK_VIDEO_CAP_RETAINED == 64 && POULSBACK_VIDEO_CAP_SUBMIT_LIMITS == 128 &&
                   POULSBACK_VIDEO_CAP_CODEC_MPEG2 == 256 &&
                   POULSBACK_VIDEO_CAP_CODEC_H264 == 512 &&
                   POULSBACK_VIDEO_CAP_CODEC_MPEG4 == 1024 && POULSBACK_VIDEO_CAP_CODEC_VC1 == 2048,
               "video capability bits");
_Static_assert(POULSBACK_VIDEO_STRIDE_512 == 1 && POULSBACK_VIDEO_STRIDE_1024 == 2 &&
                   POULSBACK_VIDEO_STRIDE_2048 == 4 && POULSBACK_VIDEO_STRIDE_4096 == 8 &&
                   POULSBACK_VIDEO_STRIDE_1280 == 16,
               "video stride bits");
_Static_assert(POULSBACK_VIDEO_BO_WRITE == 1 && POULSBACK_VIDEO_SUBMIT_MAX_MSGS == 128 &&
                   POULSBACK_VIDEO_SUBMIT_MAX_BYTES == 4096 &&
                   POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES == 131072 &&
                   POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE == 1024 &&
                   POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES_LARGE == 524288 &&
                   POULSBACK_VIDEO_SUBMIT_MAX_BOS == 128,
               "video submit limits");
int main(void)
{
    return 0;
}
