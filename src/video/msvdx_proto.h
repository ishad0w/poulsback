// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Interface contract: docs/internals/video/protocol.md

#ifndef MSVDX_PROTO_H
#define MSVDX_PROTO_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

/* Shared by the kernel and userspace. Byte spans may be unaligned, and a refusal writes nothing. */

#define MSVDX_INIT_ID 0x80u
#define MSVDX_RENDER_ID 0x81u
#define MSVDX_OOLD_ID 0x83u
#define MSVDX_TEST1_ID 0x84u
#define MSVDX_TEST2_ID 0x85u
#define MSVDX_COMPLETED_ID 0xc0u
#define MSVDX_DEBLOCK_REQUIRED_ID 0xc2u
#define MSVDX_TEST_RESPONSE_ID 0xc3u
#define MSVDX_ACK_ID 0xc4u
#define MSVDX_FAILED_ID 0xc5u
#define MSVDX_UNSUPPORTED_ID 0xc6u
#define MSVDX_PANIC_ID 0xc7u
#define MSVDX_TEST_BYTES 4u
#define MSVDX_INIT_BYTES 8u
#define MSVDX_RENDER_BYTES 32u
#define MSVDX_MAX_ENVELOPE_BYTES 32u
#define MSVDX_BUFFER_SIZE_MASK 0x0fffu
/* PTD bit 0 asks for an MMU invalidate. Our firmware ignores it: the host invalidates before it
 * feeds the job (kernel/video/fw/dispatch.s). */
#define MSVDX_PTD_INVALIDATE 1u
/* FW_VA_RENDER flags (the values of AOSP psb_video's open hwdefs/dxva_fw_flags.h). */
#define MSVDX_RENDER_FLAG_FIRST_SLICE 0x00000001u
#define MSVDX_RENDER_FLAG_H264_MBAFF 0x00000002u
#define MSVDX_RENDER_FLAG_LAST_SLICE 0x00000004u
#define MSVDX_RENDER_FLAG_DEBLOCK_ENABLE 0x00000400u
#define MSVDX_RENDER_FLAG_VLD 0x00000800u
#define MSVDX_RENDER_FLAG_NO_RESPONSE 0x00002000u
#define MSVDX_RENDER_FLAG_HOST_INT 0x00004000u
#define MSVDX_RENDER_FLAG_VC1_BITPLANE 0x00008000u
/* SR_SETUP as both the validator and our firmware (kernel/video/fw/ctrl.s) take it. Flags: RBDU
 * extract (bit 0) and the start-code check (bit 2). Operands: the bit offset, the byte count and
 * the bitstream list as an LLDMA command word. */
#define MSVDX_SR_SETUP_FLAGS 0x00000005u
#define MSVDX_SR_SETUP_OPERANDS 3u
#define MSVDX_HOST_RING_WORDS 100u
#define MSVDX_RING_MAX_WORDS 256u
/* Seven padding words at most, then the eight render words. */
#define MSVDX_RING_PLAN_WORDS 15u

enum msvdx_direction { MSVDX_HOST_TO_MTX = 1, MSVDX_MTX_TO_HOST = 2 };
enum msvdx_status {
    MSVDX_OK,
    MSVDX_ARGUMENT,
    MSVDX_LENGTH,
    MSVDX_UNSUPPORTED,
    MSVDX_DIRECTION,
    MSVDX_RANGE
};
enum msvdx_ring_status {
    MSVDX_RING_OK,
    MSVDX_RING_ARGUMENT,
    MSVDX_RING_INDEX,
    MSVDX_RING_PACKET,
    MSVDX_RING_FULL
};

struct msvdx_render_fields {
    uint16_t buffer_size;      /* bits 11:0 of the halfword at byte 2 */
    uint16_t buffer_size_high; /* bits 15:12 of that halfword, kept in place */
    uint32_t mmu_ptd, lldma_address, context, fence_value, operating_mode;
    uint16_t first_mb, last_mb; /* MB row << 8 | MB column */
    uint32_t flags;
};
struct msvdx_completed_fields {
    uint16_t header; /* bytes 2-3, carried uninterpreted */
    uint32_t fence_value, flags;
};
struct msvdx_deblock_fields {
    uint16_t header; /* bytes 2-3, carried uninterpreted */
    uint32_t context;
};
struct msvdx_failed_fields { /* command failed (0xc5) and hardware panic (0xc7) */
    uint16_t flags;
    uint32_t fence_value, irq_status;
};
struct msvdx_message {
    uint8_t message_id;
    union {
        struct msvdx_render_fields render;
        struct msvdx_completed_fields completed;
        struct msvdx_deblock_fields deblock;
        struct msvdx_failed_fields failed;
    } payload;
};

/* Writes exactly the envelope's size. The output may overlap the message. */
enum msvdx_status msvdx_message_encode(const struct msvdx_message *message,
                                       enum msvdx_direction direction, uint8_t *output,
                                       size_t capacity);
/* Takes exactly one whole envelope. The input may overlap the message. */
enum msvdx_status msvdx_message_decode(const uint8_t *input, size_t bytes,
                                       enum msvdx_direction direction,
                                       struct msvdx_message *message);

/* Writes the PTD word and the fence into COUNT render envelopes back to back; invalidate_first sets
 * MSVDX_PTD_INVALIDATE in the first one only. */
void msvdx_proto_stamp_renders(uint8_t *renders, uint32_t count, uint32_t ptd, uint32_t fence,
                               bool invalidate_first);

/* Indices count words. One word stays free, so a full ring never looks empty. An envelope that
 * would wrap follows a zero-filled padding envelope (ID 0); one write-index update publishes
 * both. */
struct msvdx_ring_plan {
    uint32_t read_snapshot, initial_write, final_write;
    uint32_t padding_words, word_count;
    uint32_t words[MSVDX_RING_PLAN_WORDS]; /* the first word_count go in from initial_write */
};
/* Generic ring planner for any valid 4-byte-aligned 4..32 B host->MTX envelope
 * on a firmware-reported ring of ring_words (194 with the built-in firmware,
 * up to MSVDX_RING_MAX_WORDS). Packet and plan may overlap. */
enum msvdx_ring_status msvdx_ring_plan_words(const uint8_t *packet, size_t bytes,
                                             uint32_t ring_words, uint32_t read_index,
                                             uint32_t write_index, struct msvdx_ring_plan *plan);

enum msvdx_reply_kind {
    MSVDX_REPLY_COMPLETED = 1,
    MSVDX_REPLY_DEBLOCK_REQUIRED,
    MSVDX_REPLY_TEST,
    MSVDX_REPLY_ACK,
    MSVDX_REPLY_FAILED,
    MSVDX_REPLY_UNSUPPORTED,
    MSVDX_REPLY_PANIC
};
struct msvdx_reply {
    enum msvdx_reply_kind kind;
    uint8_t message_id;
    uint8_t size_bytes;
    uint16_t header;
    /* The job's fence, except in HW_PANIC (msvdx_panic_reason). */
    uint32_t fence_value;
    uint32_t status_flags;
};
/* HW_PANIC byte 4 is no fence. Intel's firmware sends 0 there; ours sends why the job failed
 * (kernel/video/fw/ctrl.s ctrl_fail, reply.s fw_fatal): info << 8 | reason, the reason a ctrl.s
 * CTRL_E_* code, the info a bad token word >> 8, else 0. A timeout's info has the fields read below
 * (docs/hardware/video-firmware.md, "Slice engine"). */
#define MSVDX_PANIC_REASON_TIMEOUT 7u
#define MSVDX_PANIC_REASON_DECODE 9u
static inline uint32_t msvdx_panic_reason(uint32_t word)
{
    return word & 0xffu;
}
static inline uint32_t msvdx_panic_info(uint32_t word)
{
    return word >> 8;
}
static inline uint32_t msvdx_panic_wait_reg(uint32_t info)
{
    return info & 0xfffu;
}
static inline uint32_t msvdx_panic_wait_site(uint32_t info)
{
    return (info >> 12) & 0xfu;
}
static inline uint32_t msvdx_panic_slice_state(uint32_t info)
{
    return (info >> 16) & 0x3fu;
}
static inline uint32_t msvdx_panic_prev_pending(uint32_t info)
{
    return (info >> 23) & 1u;
}
/* The input may overlap the result. */
enum msvdx_status msvdx_proto_classify_reply(const uint8_t *input, size_t bytes,
                                             struct msvdx_reply *out);
#endif
