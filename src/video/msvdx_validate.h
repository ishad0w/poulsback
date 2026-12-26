// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef MSVDX_VALIDATE_H
#define MSVDX_VALIDATE_H

#include "msvdx_firmware.h"
#include "msvdx_proto.h"
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

/* Checks a picture's envelopes, descriptors, register writes and GPU VAs against the job's BO list,
 * and repacks its streams and descriptors into shadow_buf for shadow_va. cmd_data must be a kernel
 * copy of the command BO. */

#define MSVDX_VALIDATE_MAX_CMD_BYTES 524288u
#define MSVDX_VALIDATE_MAX_LLDMA_CHAIN 256u

/* The row strides of stride_mask, the bits of the video interface's POULSBACK_VIDEO_STRIDE_*
 * (asserted in kernel/video/poulsback_video.c). */
#define MSVDX_VALIDATE_STRIDE_512 (1u << 0)
#define MSVDX_VALIDATE_STRIDE_1024 (1u << 1)
#define MSVDX_VALIDATE_STRIDE_2048 (1u << 2)
#define MSVDX_VALIDATE_STRIDE_4096 (1u << 3)
#define MSVDX_VALIDATE_STRIDE_1280 (1u << 4)

struct msvdx_validate_bo {
    uint32_t gpu_va;
    uint32_t size;
    bool write;
};

struct msvdx_validate_in {
    enum msvdx_fw_chip chip;
    uint32_t stride_mask;
    const uint8_t *cmd_data;
    uint32_t cmd_va;
    uint32_t cmd_size;
    uint32_t msg_offset;
    uint32_t msg_bytes;
    uint32_t msg_count;
    const struct msvdx_validate_bo *bos;
    uint32_t bo_count;
    uint32_t shadow_va;
    uint32_t shadow_cap;
    /* The kernel's codec-state page of one (file, context). Every SAVE and RESTORE descriptor is
     * pointed at it, never at user memory. 0: the job may not save or restore codec state. */
    uint32_t state_va;
};

struct msvdx_validate_out {
    uint8_t *shadow_buf;
    uint32_t shadow_used;
    uint8_t *msgs_out;
    uint32_t codec; /* the picture's codec mode (OPERATING_MODE bits 18:16) */
    bool mbaff;     /* a slice carried the H.264 MBAFF render flag */
};

/* Codec modes in OPERATING_MODE. */
#define MSVDX_VALIDATE_CODEC_H264 1u
#define MSVDX_VALIDATE_CODEC_MPEG2 3u
#define MSVDX_VALIDATE_CODEC_VC1 2u
#define MSVDX_VALIDATE_CODEC_MPEG4 4u

/* Codec switches that need a firmware reload first. Without it, MPEG-4 after an H.264 MBAFF picture
 * ended in CMD_FAILED (measured on one GMA 500 machine), and VC-1 Advanced after MPEG-4 decoded
 * wrong intra blocks on both firmwares (measured on one GMA 600 machine). See
 * docs/internals/video/va-driver.md, "Codec switches". */
static inline bool msvdx_validate_switch_needs_reload(bool last_mbaff, uint32_t last_codec,
                                                      uint32_t next_codec)
{
    return (last_mbaff && next_codec != MSVDX_VALIDATE_CODEC_H264) ||
           (last_codec == MSVDX_VALIDATE_CODEC_MPEG4 && next_codec == MSVDX_VALIDATE_CODEC_VC1);
}

enum msvdx_status msvdx_validate_submit(const struct msvdx_validate_in *in,
                                        struct msvdx_validate_out *out);
#endif
