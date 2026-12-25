// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef MSVDX_CMD_H
#define MSVDX_CMD_H
#include "msvdx_proto.h"
#ifdef __KERNEL__
#include <linux/types.h>
#ifndef UINT32_C /* the kernel validator reads the opcodes below */
#define UINT32_C(c) c##U
#endif
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

/* Builds a slice's control stream, RENDEC blocks and LLDMA descriptors in caller-owned memory.
 * Addresses are final GPU VAs, so nothing needs relocation. */

#define MSVDX_CMD_OP_MASK UINT32_C(0xf0000000)
#define MSVDX_CMD_NOP UINT32_C(0x00000000)
#define MSVDX_CMD_REGVALPAIR_WRITE UINT32_C(0x10000000)
#define MSVDX_CMD_RENDEC_WRITE UINT32_C(0x20000000)
#define MSVDX_CMD_COMPLETION UINT32_C(0x60000000)
#define MSVDX_CMD_HEADER UINT32_C(0x70000000)
#define MSVDX_CMD_CONDITIONAL_SKIP UINT32_C(0x80000000)
#define MSVDX_CMD_HEADER_VC1 UINT32_C(0x90000000)
#define MSVDX_CMD_LLDMA UINT32_C(0xa0000000)
#define MSVDX_CMD_SR_SETUP UINT32_C(0xb0000000)
#define MSVDX_CMD_SLLDMA UINT32_C(0xc0000000)
#define MSVDX_CMD_NEXT_SEG UINT32_C(0xd0000000)

#define MSVDX_RENDEC_SL_HDR UINT32_C(0x0001000b)
#define MSVDX_RENDEC_SL_NULL UINT32_C(0x00000000)
#define MSVDX_RENDEC_CHUNK_TYPE UINT32_C(0x00000003)
#define MSVDX_RENDEC_SLICE_SEP UINT32_C(0x00000007)

#define MSVDX_SR_FLAG_RBDU_EXTRACT UINT32_C(0x00000001)
#define MSVDX_SR_FLAG_VERIFY_STARTCODE UINT32_C(0x00000004)

#define MSVDX_SKIP_SAME_CONTEXT 1u

/* A slice's stream must fit the firmware's 2 KiB control RAM. */
#define MSVDX_CMD_SEG_MAX_BYTES 2048u
#define MSVDX_LLDMA_DESC_BYTES 32u

/* VLC RAM: 16-bit entries at a 4-byte register stride. No source gives its size (the slot address
 * fields have 11 bits), so the producer and the validator both stay within 1024 entries. */
#define MSVDX_VLC_RAM_BASE 0x3000u
#define MSVDX_VLC_RAM_MAX_WORDS 1024u
#define MSVDX_LLDMA_MAX_UNITS 0xffffu

/* The exact size of each codec's SAVE and RESTORE transfer. */
#define MSVDX_H264_PRELOAD_BYTES 0x198u
#define MSVDX_VC1_PRELOAD_BYTES 12u
#define MSVDX_MPEG4_FE_STATE_BYTES 0x440u

enum msvdx_lldma_kind {
    MSVDX_LLDMA_VLC_TABLE = 0,
    MSVDX_LLDMA_BITSTREAM,
    MSVDX_LLDMA_RENDER_VLD,
    MSVDX_LLDMA_MPEG4_FE_SAVE,
    MSVDX_LLDMA_MPEG4_FE_RESTORE,
    MSVDX_LLDMA_H264_PRELOAD_SAVE,
    MSVDX_LLDMA_H264_PRELOAD_RESTORE,
    MSVDX_LLDMA_VC1_PRELOAD_SAVE,
    MSVDX_LLDMA_VC1_PRELOAD_RESTORE,
    MSVDX_LLDMA_KIND_COUNT
};

struct msvdx_lldma_desc {
    uint32_t w[8];
};

struct msvdx_cmd_layout {
    uint8_t *base;
    uint32_t gpu_va;       /* 16-byte aligned */
    uint32_t cmd_bytes;    /* the control stream is [0, cmd_bytes) */
    uint32_t lldma_offset; /* 16-byte aligned */
    uint32_t lldma_count;
    uint32_t msg_offset; /* 4-byte aligned */
    uint32_t msg_cap;
};

struct msvdx_cmd_writer {
    struct msvdx_cmd_layout layout;
    uint32_t cmd_words_cap;
    uint32_t cmd_pos;
    uint32_t slice_start_word;
    uint32_t lldma_used;
    uint32_t msg_used;
    uint32_t last_bitstream_desc;
    bool has_last_bitstream;
    bool in_slice;
    bool in_reg;
    bool in_rendec;
    bool in_chunk;
    bool in_skip;
    bool failed;
    bool full; /* failed on a layout capacity (words, descriptors, messages) */
    uint32_t reg_header_word;
    uint32_t reg_flags;
    uint32_t rendec_header_word;
    uint32_t chunk_header_word;
    uint32_t skip_header_word;
    uint32_t skip_cond;
    uint32_t sr_size_word;
};

/* False if regions overlap, are misaligned or run past the 32-bit address space. */
bool msvdx_cmd_init(struct msvdx_cmd_writer *w, const struct msvdx_cmd_layout *layout);

/* MPEG-2 slices carry no CMD_HEADER. */
bool msvdx_cmd_begin_slice_raw(struct msvdx_cmd_writer *w);

bool msvdx_cmd_begin_slice(struct msvdx_cmd_writer *w, uint32_t context_id, uint32_t param_word,
                           uint32_t save_lldma_va, uint32_t restore_lldma_va);

bool msvdx_cmd_begin_slice_vc1(struct msvdx_cmd_writer *w, uint32_t context_id,
                               uint32_t range_map_y_va, uint32_t range_map_uv_va,
                               uint32_t slice_params, uint32_t save_lldma_va,
                               uint32_t restore_lldma_va);

bool msvdx_cmd_reg_begin(struct msvdx_cmd_writer *w, uint32_t flags);
bool msvdx_cmd_reg_put(struct msvdx_cmd_writer *w, uint32_t reg_offset, uint32_t value);
bool msvdx_cmd_reg_end(struct msvdx_cmd_writer *w);

bool msvdx_cmd_rendec_begin(struct msvdx_cmd_writer *w);
bool msvdx_cmd_rendec_chunk_begin(struct msvdx_cmd_writer *w, uint32_t dest_reg);
bool msvdx_cmd_rendec_put(struct msvdx_cmd_writer *w, uint32_t value);
bool msvdx_cmd_rendec_put_bytes(struct msvdx_cmd_writer *w, const uint8_t *bytes, uint32_t count);
bool msvdx_cmd_rendec_chunk_end(struct msvdx_cmd_writer *w);
bool msvdx_cmd_rendec_end(struct msvdx_cmd_writer *w);

bool msvdx_cmd_skip_begin(struct msvdx_cmd_writer *w, uint32_t skip_cond);
bool msvdx_cmd_skip_end(struct msvdx_cmd_writer *w);

/* Chains descriptors for [src_gpu_va, +size_bytes), and with emit_cmd appends the profile's LLDMA
 * or SLLDMA command. *out_desc_va (may be NULL) is the first descriptor's VA. */
bool msvdx_cmd_lldma_build(struct msvdx_cmd_writer *w, enum msvdx_lldma_kind kind,
                           uint32_t src_gpu_va, uint32_t size_bytes, uint32_t dest_byte_offset,
                           bool emit_cmd, uint32_t *out_desc_va);

/* desc_va is a chain already built in this command BO. */
bool msvdx_cmd_emit_slldma_va(struct msvdx_cmd_writer *w, uint32_t desc_va);

/* Emits SR_SETUP and the bitstream's LLDMA. bitstream_chain appends a segment and adds its size to
 * SR_SETUP's byte count. */
bool msvdx_cmd_bitstream_begin(struct msvdx_cmd_writer *w, uint32_t src_gpu_va, uint32_t size_bytes,
                               uint32_t bit_offset, uint32_t sr_flags);
bool msvdx_cmd_bitstream_chain(struct msvdx_cmd_writer *w, uint32_t src_gpu_va,
                               uint32_t size_bytes);

/* Closes the slice and appends its render message. extra_flags holds the slice's codec flags;
 * msvdx_cmd_finalize_picture sets the batch ones. */
bool msvdx_cmd_end_slice(struct msvdx_cmd_writer *w, uint32_t context_id, uint32_t operating_mode,
                         uint16_t first_mb, uint16_t last_mb, uint32_t extra_flags);

/* Sets HOST_INT on the last message of a submission, NO_RESPONSE on the others, and FIRST_SLICE on
 * the first when picture_start (false for the later parts of a split picture). Returns the message
 * count, 0 on error or without a message. */
uint32_t msvdx_cmd_finalize_picture(struct msvdx_cmd_writer *w, bool picture_start);
#endif
