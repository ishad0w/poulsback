// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef MSVDX_S3_H
#define MSVDX_S3_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

/* MSVDX_INTERRUPT_STATUS CR_SYS_COMMAND_TIMEOUT_IRQ (msvdx_core_regs_io2.h:
 * mask 0x01000000, shift 24); sticky until the host writes it to INTERRUPT_CLEAR. */
#define MSVDX_S3_SYS_COMMAND_TIMEOUT 0x01000000u
/* irq_ref without a read of INTERRUPT_STATUS before the compare: every mismatch is a HOLD. */
#define MSVDX_S3_NO_REFERENCE 0xffffffffu
#define MSVDX_S3_REREADS 3u
#define MSVDX_S3_REREAD_GAP_US 20u
/* A HOLD at the MSVDX_S3_WINDOW_EVENTS-th recoverable mismatch within MSVDX_S3_WINDOW_NS. */
#define MSVDX_S3_WINDOW_EVENTS 4u
#define MSVDX_S3_WINDOW_NS (600ull * 1000000000ull)

/* reread marks a RENDEC register, the only kind a mismatch may read again. */
struct msvdx_s3_reg {
    uint32_t reg, mask, want;
    bool reread;
};

/* wait spaces the re-reads MSVDX_S3_REREAD_GAP_US apart; now_ns is a monotonic clock. */
struct msvdx_s3_io {
    uint32_t (*read)(void *ctx, uint32_t reg);
    void (*wait)(void *ctx);
    uint64_t (*now_ns)(void *ctx);
    void *ctx;
    uint32_t irq_status;
};

/* One device's recoveries: their count and the times of the last ones, a ring whose slot recovered
 * % (MSVDX_S3_WINDOW_EVENTS - 1) is the oldest once it is full. */
struct msvdx_s3_history {
    uint64_t at_ns[MSVDX_S3_WINDOW_EVENTS - 1u];
    uint32_t recovered;
};

/* The register that decided the verdict, with its first read in got. window: only the rate window
 * made it a HOLD, and window_ns holds the recoveries in it, this one last. */
struct msvdx_s3_diff {
    uint32_t reg, want, got, rereads;
    bool window;
    uint64_t window_ns[MSVDX_S3_WINDOW_EVENTS];
};

/* MSVDX_S3_UNREAD: one RENDEC register timed out, no re-read brought its value back twice, and
 * every other register matched. It is a HOLD, unless a soft reset follows: then
 * msvdx_s3_after_drain decides, after the reset's read drain. */
enum msvdx_s3_verdict {
    MSVDX_S3_MATCH,
    MSVDX_S3_RECOVERED,
    MSVDX_S3_HOLD,
    MSVDX_S3_UNREAD,
};

/* Safety rule S3 (docs/hardware/video-firmware.md, "Failures and safety"). irq_ref is
 * INTERRUPT_STATUS read before the compare, or MSVDX_S3_NO_REFERENCE. MSVDX_S3_RECOVERED records
 * the recovery in history. */
enum msvdx_s3_verdict msvdx_s3_check(const struct msvdx_s3_io *io, const struct msvdx_s3_reg *regs,
                                     uint32_t count, uint32_t irq_ref,
                                     struct msvdx_s3_history *history, struct msvdx_s3_diff *diff);

/* Reads the register of an MSVDX_S3_UNREAD twice more. The caller has stopped the writers, drained
 * the reads with the MMU paused and cleared SYS_COMMAND_TIMEOUT; the bit set again at the start is
 * a HOLD. diff->got keeps the last read that was not the programmed value. */
enum msvdx_s3_drain_verdict {
    MSVDX_S3_DRAIN_RECOVERED,  /* the programmed value both times */
    MSVDX_S3_DRAIN_UNREADABLE, /* a 0, and SYS_COMMAND_TIMEOUT set again */
    MSVDX_S3_DRAIN_HOLD,       /* another value, or a 0 without the bit */
};
enum msvdx_s3_drain_verdict msvdx_s3_after_drain(const struct msvdx_s3_io *io,
                                                 struct msvdx_s3_diff *diff);

#endif
