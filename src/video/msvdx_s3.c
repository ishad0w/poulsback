// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_s3.h"

/* A RENDEC register that reads 0 while SYS_COMMAND_TIMEOUT is set may be a timed-out read, so it is
 * read again; two consecutive reads of the programmed value recover it. With the bit already set in
 * the reference no re-read can tell, and the register stays unread. Any other mismatch is a
 * HOLD. */
enum s3_reread { S3_REREAD_HOLD, S3_REREAD_OK, S3_REREAD_UNREAD };

static enum s3_reread s3_reread(const struct msvdx_s3_io *io, const struct msvdx_s3_reg *r,
                                uint32_t irq_ref, struct msvdx_s3_diff *diff)
{
    uint32_t got, good = 0;

    if (!r->reread || diff->got || irq_ref == MSVDX_S3_NO_REFERENCE ||
        !(io->read(io->ctx, io->irq_status) & MSVDX_S3_SYS_COMMAND_TIMEOUT))
        return S3_REREAD_HOLD;
    if (irq_ref & MSVDX_S3_SYS_COMMAND_TIMEOUT)
        return S3_REREAD_UNREAD;
    while (diff->rereads < MSVDX_S3_REREADS) {
        io->wait(io->ctx);
        got = io->read(io->ctx, r->reg);
        diff->rereads++;
        if (got == r->want) {
            if (++good == 2u)
                return S3_REREAD_OK;
        } else if (got) {
            return S3_REREAD_HOLD;
        } else {
            good = 0;
        }
    }
    return S3_REREAD_UNREAD;
}

static bool s3_window_trips(const struct msvdx_s3_history *h, uint64_t now_ns,
                            struct msvdx_s3_diff *diff)
{
    const uint32_t ring = MSVDX_S3_WINDOW_EVENTS - 1u;
    uint32_t i;

    if (h->recovered < ring || now_ns - h->at_ns[h->recovered % ring] > MSVDX_S3_WINDOW_NS)
        return false;
    for (i = 0; i < ring; ++i)
        diff->window_ns[i] = h->at_ns[(h->recovered + i) % ring];
    diff->window_ns[ring] = now_ns;
    return true;
}

enum msvdx_s3_verdict msvdx_s3_check(const struct msvdx_s3_io *io, const struct msvdx_s3_reg *regs,
                                     uint32_t count, uint32_t irq_ref,
                                     struct msvdx_s3_history *history, struct msvdx_s3_diff *diff)
{
    bool reread = false, unread = false;
    struct msvdx_s3_diff first;
    uint32_t i, got;
    uint64_t now_ns;

    for (i = 0; i < count; ++i) {
        got = io->read(io->ctx, regs[i].reg);
        if ((got & regs[i].mask) == (regs[i].want & regs[i].mask))
            continue;
        *diff = (struct msvdx_s3_diff){.reg = regs[i].reg, .want = regs[i].want, .got = got};
        /* At most one recovered or unread register per check. */
        if (reread)
            return MSVDX_S3_HOLD;
        switch (s3_reread(io, &regs[i], irq_ref, diff)) {
        case S3_REREAD_HOLD:
            return MSVDX_S3_HOLD;
        case S3_REREAD_UNREAD:
            unread = true;
            first = *diff;
            break;
        case S3_REREAD_OK:
            break;
        }
        reread = true;
    }
    if (!reread)
        return MSVDX_S3_MATCH;
    if (unread) {
        *diff = first;
        return MSVDX_S3_UNREAD;
    }
    /* diff names the recoverable register: any later mismatch returned above. */
    now_ns = io->now_ns(io->ctx);
    if (s3_window_trips(history, now_ns, diff)) {
        diff->window = true;
        return MSVDX_S3_HOLD;
    }
    history->at_ns[history->recovered % (MSVDX_S3_WINDOW_EVENTS - 1u)] = now_ns;
    history->recovered++;
    return MSVDX_S3_RECOVERED;
}

enum msvdx_s3_drain_verdict msvdx_s3_after_drain(const struct msvdx_s3_io *io,
                                                 struct msvdx_s3_diff *diff)
{
    uint32_t got[2], i;
    bool zero = false;

    diff->rereads = 0;
    if (io->read(io->ctx, io->irq_status) & MSVDX_S3_SYS_COMMAND_TIMEOUT)
        return MSVDX_S3_DRAIN_HOLD;
    for (i = 0; i < 2u; ++i) {
        io->wait(io->ctx);
        got[i] = io->read(io->ctx, diff->reg);
        diff->rereads++;
        if (got[i] == diff->want)
            continue;
        diff->got = got[i];
        if (got[i])
            return MSVDX_S3_DRAIN_HOLD;
        zero = true;
    }
    if (!zero)
        return MSVDX_S3_DRAIN_RECOVERED;
    return (io->read(io->ctx, io->irq_status) & MSVDX_S3_SYS_COMMAND_TIMEOUT)
               ? MSVDX_S3_DRAIN_UNREADABLE
               : MSVDX_S3_DRAIN_HOLD;
}
