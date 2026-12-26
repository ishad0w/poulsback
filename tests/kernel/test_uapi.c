// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Compile-time wire compatibility; no device is opened. The layouts use
 * fixed-width fields and explicit padding, so i386 and x86_64 agree. */
#include <stddef.h>
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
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
_Static_assert(sizeof(struct poulsback_context_create) == 32, "context create ABI1");
_Static_assert(sizeof(struct poulsback_context_destroy) == 16, "context destroy ABI1");
_Static_assert(sizeof(struct poulsback_context_fence) == 32, "context fence ABI1");
_Static_assert(offsetof(struct poulsback_context_fence, reserved) == 16, "context fence padding");
_Static_assert(_IOC_NR(DRM_IOCTL_PB_CONTEXT_FENCE) == 0x75, "context fence slot53");
_Static_assert(_IOC_DIR(DRM_IOCTL_PB_CONTEXT_FENCE) == _IOC_WRITE, "context fence input only");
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
int main(void)
{
    return 0;
}
