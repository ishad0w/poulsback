// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_s3.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The module's table (poulsback_msvdx_hw_check_state): four directory bases,
 * MMU_CONTROL0, RENDEC_BASE_ADDR0/1, RENDEC_BUFFER_SIZE. Values read
 * on the Dell. */
#define IRQ_STATUS 0x0608u
#define PD 0x1db6b000u
#define BASE0 0x0874u
#define BASE1 0x0878u
#define SIZE 0x0870u
#define DIR2 0x069cu
#define CTRL0 0x0680u
#define GOOD0 0x4a000000u
static const struct msvdx_s3_reg table[] = {
    {0x0694u, 0xfffff000u, PD, false}, {0x0698u, 0xfffff000u, PD, false},
    {DIR2, 0xfffff000u, PD, false},    {0x06a0u, 0xfffff000u, PD, false},
    {CTRL0, 0xfffffff6u, 0, false},    {BASE0, ~0u, GOOD0, true},
    {BASE1, ~0u, 0x4a200000u, true},   {SIZE, ~0u, 0x00800200u, true},
};
#define NREGS (sizeof(table) / sizeof(table[0]))

/* Fake reader: a register returns its script in order, then its last entry
 * forever; an unscripted register returns its programmed value. */
struct script {
    uint32_t reg, vals[6], n, pos, reads;
};
static struct script scripts[4];
static unsigned nscripts, waits, irq_reads, clock_reads, checks;
static struct msvdx_s3_history hist;
#define MIN_NS (60ull * 1000000000ull)
static uint64_t clock_ns = 600u * MIN_NS;
static uint32_t irq_vals[4], irq_n, irq_pos, table_reads[NREGS];

static uint32_t fake_read(void *ctx, uint32_t reg)
{
    unsigned i;
    (void)ctx;
    if (reg == IRQ_STATUS) {
        ++irq_reads;
        assert(irq_n);
        return irq_vals[irq_pos < irq_n ? irq_pos++ : irq_n - 1];
    }
    for (i = 0; i < NREGS; ++i)
        if (table[i].reg == reg)
            ++table_reads[i];
    for (i = 0; i < nscripts; ++i)
        if (scripts[i].reg == reg) {
            struct script *s = &scripts[i];
            ++s->reads;
            return s->vals[s->pos < s->n ? s->pos++ : s->n - 1];
        }
    for (i = 0; i < NREGS; ++i)
        if (table[i].reg == reg)
            return table[i].want | (reg == 0x0694u ? 1u : 0u); /* invalidate bit: masked */
    assert(0);
    return 0;
}
static void fake_wait(void *ctx)
{
    (void)ctx;
    ++waits;
}
static uint64_t fake_now(void *ctx)
{
    (void)ctx;
    ++clock_reads;
    return clock_ns;
}
static const struct msvdx_s3_io io = {fake_read, fake_wait, fake_now, NULL, IRQ_STATUS};

static void reset(void)
{
    memset(scripts, 0, sizeof(scripts));
    memset(table_reads, 0, sizeof(table_reads));
    nscripts = waits = irq_reads = clock_reads = 0;
    irq_n = irq_pos = 0;
}
static void script(uint32_t reg, unsigned n, const uint32_t *vals)
{
    struct script *s = &scripts[nscripts++];
    s->reg = reg;
    s->n = n;
    memcpy(s->vals, vals, n * sizeof(*vals));
}
static void irq(unsigned n, const uint32_t *vals)
{
    irq_n = n;
    memcpy(irq_vals, vals, n * sizeof(*vals));
}
static unsigned reads_of(uint32_t reg)
{
    unsigned i;
    for (i = 0; i < nscripts; ++i)
        if (scripts[i].reg == reg)
            return scripts[i].reads;
    return 0;
}
/* count is the device's recovery total; earlier recoveries' times stay in hist. */
static enum msvdx_s3_verdict run(uint32_t ref, uint32_t *count, struct msvdx_s3_diff *d)
{
    enum msvdx_s3_verdict v;
    ++checks;
    hist.recovered = *count;
    v = msvdx_s3_check(&io, table, NREGS, ref, &hist, d);
    *count = hist.recovered;
    assert(clock_reads == (d->window || v == MSVDX_S3_RECOVERED ? 1u : 0u));
    return v;
}

/* The IRQ path as a device recorded it: handler entry 0x04504021, INTERRUPT_STATUS after the
 * mismatch 0x05500021, 0x0874 read 0 and re-read 0 before the programmed value. */
static void irq_path(void)
{
    static const uint32_t seq[] = {0, 0, GOOD0, GOOD0};
    static const uint32_t after[] = {0x05500021u};
    struct msvdx_s3_diff d;
    uint32_t count = 0;
    unsigned i;

    reset();
    script(BASE0, 4, seq);
    irq(1, after);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_RECOVERED);
    assert(count == 1 && d.reg == BASE0 && d.want == GOOD0 && d.got == 0 && d.rereads == 3);
    assert(waits == 3 && irq_reads == 1 && reads_of(BASE0) == 4);
    for (i = 0; i < NREGS; ++i) /* the check went on over every later register */
        assert(table_reads[i] == (table[i].reg == BASE0 ? 4u : 1u));
}

/* The reload path as a device recorded it: 0x0874 read 0, the first re-read already programmed.
 * The reference is the INTERRUPT_STATUS read before the loop: bit 24 clear
 * recovers, bit 24 already set (sticky from the failed job) leaves it unread
 * (measured: 0x0878, re-reads 0) for the reset's drain re-read. */
static void reload_path(void)
{
    static const uint32_t seq[] = {0, GOOD0, GOOD0};
    static const uint32_t after[] = {0x05500021u};
    struct msvdx_s3_diff d;
    uint32_t count = 5;

    reset();
    script(BASE0, 3, seq);
    irq(1, after);
    assert(run(0x04500021u, &count, &d) == MSVDX_S3_RECOVERED);
    assert(count == 6 && d.reg == BASE0 && d.rereads == 2 && waits == 2);

    reset();
    script(BASE0, 3, seq);
    irq(1, after);
    assert(run(0x05500021u, &count, &d) == MSVDX_S3_UNREAD);
    assert(count == 6 && d.reg == BASE0 && d.want == GOOD0 && d.got == 0 && d.rereads == 0);
    assert(waits == 0 && irq_reads == 1 && reads_of(BASE0) == 1);
}

static void holds(void)
{
    static const uint32_t zero[] = {0};
    static const uint32_t other[] = {0, 0x12345678u};
    static const uint32_t gap[] = {0, GOOD0, 0, GOOD0};
    static const uint32_t gone[] = {0xffffffffu};
    static const uint32_t wrong[] = {0x4a001000u, GOOD0, GOOD0};
    static const uint32_t raised[] = {0x05500021u};
    static const uint32_t clear[] = {0x04504021u};
    static const uint32_t pair[] = {0, GOOD0, GOOD0};
    static const uint32_t pair1[] = {0, 0x4a200000u, 0x4a200000u};
    static const uint32_t size[] = {0, 0x00800200u, 0x00800200u};
    struct msvdx_s3_diff d;
    uint32_t count = 0;

    /* The register stays 0 on all three re-reads (measured): unread,
     * and no recovery counted; the reset's drain re-read decides. */
    reset();
    script(BASE0, 1, zero);
    irq(1, raised);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_UNREAD);
    assert(d.reg == BASE0 && d.got == 0 && d.rereads == 3 && waits == 3 && count == 0);
    for (unsigned i = 0; i < NREGS; ++i) /* the check went on over every later register */
        assert(table_reads[i] == (table[i].reg == BASE0 ? 4u : 1u));
    /* Unread, then another register lost: HOLD. */
    reset();
    script(BASE0, 1, zero);
    script(BASE1, 1, zero);
    irq(1, raised);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_HOLD);
    assert(d.reg == BASE1 && count == 0);

    /* A re-read with another nonzero value holds at once. */
    reset();
    script(BASE0, 2, other);
    irq(1, raised);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_HOLD);
    assert(d.rereads == 1 && waits == 1 && reads_of(BASE0) == 2 && count == 0);

    /* Two programmed re-reads must be consecutive; else unread. */
    reset();
    script(BASE0, 4, gap);
    irq(1, raised);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_UNREAD);
    assert(d.rereads == 3 && count == 0);

    /* Bit 24 not raised after the mismatch: no re-read. */
    reset();
    script(BASE0, 3, pair);
    irq(1, clear);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_HOLD);
    assert(d.rereads == 0 && waits == 0 && reads_of(BASE0) == 1 && count == 0);

    /* Bit 24 already set at handler entry (sticky from an earlier event): no
     * re-read can tell, unread. */
    reset();
    script(BASE0, 3, pair);
    irq(1, raised);
    assert(run(0x05504021u, &count, &d) == MSVDX_S3_UNREAD);
    assert(d.rereads == 0 && irq_reads == 1 && count == 0);

    /* Suspend: no reference. */
    reset();
    script(BASE0, 3, pair);
    irq(1, raised);
    assert(run(MSVDX_S3_NO_REFERENCE, &count, &d) == MSVDX_S3_HOLD);
    assert(d.rereads == 0 && irq_reads == 0 && count == 0);

    /* MMU registers never re-read: DIR_LIST_BASE2 = 0 (measured), MMU_CONTROL0. */
    reset();
    script(DIR2, 1, zero);
    irq(1, raised);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_HOLD);
    assert(d.reg == DIR2 && d.got == 0 && d.rereads == 0 && irq_reads == 0 && count == 0);
    reset();
    {
        static const uint32_t paused_not[] = {0x00000004u};
        script(CTRL0, 1, paused_not);
    }
    irq(1, raised);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_HOLD);
    assert(d.reg == CTRL0 && irq_reads == 0 && count == 0);

    /* A second mismatching register, even an eligible one that would recover. */
    reset();
    script(BASE0, 3, pair);
    script(BASE1, 3, pair1);
    irq(1, raised);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_HOLD);
    assert(d.reg == BASE1 && d.got == 0 && count == 0);
    reset();
    script(BASE0, 3, pair);
    script(SIZE, 3, size);
    irq(1, raised);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_HOLD);
    assert(d.reg == SIZE && count == 0);

    /* A nonzero wrong first read is no timed-out read: HOLD without re-reads. */
    reset();
    script(BASE0, 3, wrong);
    irq(1, raised);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_HOLD);
    assert(d.got == 0x4a001000u && d.rereads == 0 && waits == 0 && irq_reads == 0);
    assert(reads_of(BASE0) == 1 && count == 0);

    /* An unreadable unit: every read all ones. */
    reset();
    script(BASE0, 1, gone);
    irq(1, gone);
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_HOLD);
    assert(d.got == 0xffffffffu && d.rereads == 0 && count == 0);
}

/* The rate window: a fourth recoverable event within 10 minutes of the oldest
 * of the last three recoveries is a HOLD (the module logs the ALERT with the
 * four times); spread wider, every event recovers. */
static enum msvdx_s3_verdict event_at(uint64_t at, uint32_t *count, struct msvdx_s3_diff *d)
{
    static const uint32_t seq[] = {0, 0, GOOD0, GOOD0};
    static const uint32_t after[] = {0x05500021u};

    reset();
    script(BASE0, 4, seq);
    irq(1, after);
    clock_ns = at;
    return run(0x04504021u, count, d);
}
static void window(void)
{
    const uint64_t t0 = 1000u * MIN_NS;
    struct msvdx_s3_diff d;
    uint32_t count = 0;

    memset(&hist, 0, sizeof(hist));
    assert(event_at(t0, &count, &d) == MSVDX_S3_RECOVERED);
    assert(event_at(t0 + 3u * MIN_NS, &count, &d) == MSVDX_S3_RECOVERED);
    assert(event_at(t0 + 6u * MIN_NS, &count, &d) == MSVDX_S3_RECOVERED && !d.window);
    assert(count == 3);
    assert(event_at(t0 + 9u * MIN_NS, &count, &d) == MSVDX_S3_HOLD);
    assert(d.window && d.reg == BASE0 && d.got == 0 && d.rereads == 3 && count == 3);
    assert(d.window_ns[0] == t0 && d.window_ns[1] == t0 + 3u * MIN_NS);
    assert(d.window_ns[2] == t0 + 6u * MIN_NS && d.window_ns[3] == t0 + 9u * MIN_NS);

    /* Exactly ten minutes is within the window. */
    memset(&hist, 0, sizeof(hist));
    count = 0;
    assert(event_at(t0, &count, &d) == MSVDX_S3_RECOVERED);
    assert(event_at(t0 + 3u * MIN_NS, &count, &d) == MSVDX_S3_RECOVERED);
    assert(event_at(t0 + 6u * MIN_NS, &count, &d) == MSVDX_S3_RECOVERED);
    assert(event_at(t0 + 10u * MIN_NS, &count, &d) == MSVDX_S3_HOLD && d.window);

    /* Four over eleven minutes recover; a fifth a minute later has three within ten. */
    memset(&hist, 0, sizeof(hist));
    count = 0;
    assert(event_at(t0, &count, &d) == MSVDX_S3_RECOVERED);
    assert(event_at(t0 + 3u * MIN_NS, &count, &d) == MSVDX_S3_RECOVERED);
    assert(event_at(t0 + 6u * MIN_NS, &count, &d) == MSVDX_S3_RECOVERED);
    assert(event_at(t0 + 11u * MIN_NS, &count, &d) == MSVDX_S3_RECOVERED && count == 4);
    assert(event_at(t0 + 12u * MIN_NS, &count, &d) == MSVDX_S3_HOLD && d.window);
    assert(d.window_ns[0] == t0 + 3u * MIN_NS && d.window_ns[3] == t0 + 12u * MIN_NS);

    /* A register that stays 0 is unread, no window event, and reads no clock. */
    reset();
    script(BASE0, 1, (const uint32_t[]){0});
    irq(1, (const uint32_t[]){0x05500021u});
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_UNREAD && !d.window && count == 4);
}

static void match(void)
{
    struct msvdx_s3_diff d = {.reg = 1, .want = 2, .got = 3, .rereads = 4};
    uint32_t count = 7;

    reset();
    irq(1, (const uint32_t[]){0x05500021u});
    assert(run(0x04504021u, &count, &d) == MSVDX_S3_MATCH);
    assert(count == 7 && irq_reads == 0 && waits == 0);
}

/* The reset's drain re-read of an unread register (msvdx_s3_after_drain):
 * INTERRUPT_STATUS, the register twice, INTERRUPT_STATUS. */
static enum msvdx_s3_drain_verdict drain(unsigned n, const uint32_t *vals, uint32_t irq_before,
                                         uint32_t irq_after, struct msvdx_s3_diff *d)
{
    const uint32_t status[] = {irq_before, irq_after};

    reset();
    script(BASE0, n, vals);
    irq(2, status);
    *d = (struct msvdx_s3_diff){.reg = BASE0, .want = GOOD0, .got = 0, .rereads = 3};
    return msvdx_s3_after_drain(&io, d);
}

static void after_drain(void)
{
    static const uint32_t good[] = {GOOD0};
    static const uint32_t zero[] = {0};
    static const uint32_t late[] = {0, GOOD0};
    static const uint32_t other[] = {GOOD0, 0x4a001000u};
    static const uint32_t other0[] = {0, 0x4a001000u};
    struct msvdx_s3_diff d;

    /* The programmed value twice: recovered. */
    assert(drain(1, good, 0x04500021u, 0x04500021u, &d) == MSVDX_S3_DRAIN_RECOVERED);
    assert(d.rereads == 2 && waits == 2 && reads_of(BASE0) == 2 && irq_reads == 1);
    /* Another value: HOLD at that read, also after a 0. */
    assert(drain(2, other, 0x04500021u, 0x05500021u, &d) == MSVDX_S3_DRAIN_HOLD);
    assert(d.got == 0x4a001000u && d.rereads == 2);
    assert(drain(2, other0, 0x04500021u, 0x05500021u, &d) == MSVDX_S3_DRAIN_HOLD);
    assert(d.got == 0x4a001000u && irq_reads == 1);
    /* A 0 without bit 24 after the reads: HOLD. */
    assert(drain(1, zero, 0x04500021u, 0x04500021u, &d) == MSVDX_S3_DRAIN_HOLD);
    assert(d.got == 0 && d.rereads == 2 && irq_reads == 2);
    /* A 0 with bit 24 raised again: unreadable; one 0 is enough. */
    assert(drain(1, zero, 0x04500021u, 0x05500021u, &d) == MSVDX_S3_DRAIN_UNREADABLE);
    assert(d.got == 0 && d.rereads == 2 && irq_reads == 2);
    assert(drain(2, late, 0x04500021u, 0x05500021u, &d) == MSVDX_S3_DRAIN_UNREADABLE);
    /* Bit 24 still set before the reads (the clear did not take): HOLD, no read. */
    assert(drain(1, good, 0x05500021u, 0x05500021u, &d) == MSVDX_S3_DRAIN_HOLD);
    assert(reads_of(BASE0) == 0 && irq_reads == 1 && d.rereads == 0);
}

int main(void)
{
    match();
    irq_path();
    reload_path();
    holds();
    window();
    after_drain();
    puts("msvdx_s3: PASS S3 compare, RENDEC re-read rule, drain re-read and rate window");
    printf("cases=%u\n", checks);
    return 0;
}
