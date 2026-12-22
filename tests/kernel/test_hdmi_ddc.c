// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The Oak Trail HDMI DDC engine (poulsback_hdmi_ddc.h) against a model of the
 * 080d I2C unit: whole E-DDC reads of 1, 63, 64, 65, 128 and 256 bytes from
 * every segment, with the last full chunk signalled by FULL and DONE or by
 * DONE alone; a bus error mid-read; a silent bus; a stuck bus and its soft
 * reset. Every read keeps the bytes past its length, HPD's HISR and HICR bit
 * and leaves the unit idle with its I2C enables off. */
#include "../../kernel/display/poulsback_hdmi_ddc.h"

#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "hdmi-ddc check %u line %d: %s\n", checks, __LINE__, #x);              \
        }                                                                                          \
    } while (0)

/* The unit: an EDID of four 128-byte blocks behind segments 0 and 1. */
static struct model {
    uint8_t edid[512];
    uint32_t hicr, hisr, hcr, icrh;
    unsigned int busy_polls; /* ICRL reads that still see a busy bus */
    int reset_clears;        /* a soft reset frees the bus */
    int last_full;           /* the last full chunk raises FULL with DONE */
    int error_at;            /* chunk index that raises ERROR, or -1 */
    int silent;              /* never answers */
    unsigned int len, pos, chunk, slept_us, hisr_clears_hpd, resets;
    uint32_t start; /* the first byte of the transfer */
} m;

static void chunk_status(void)
{
    unsigned int left = m.len - m.pos;
    m.hisr &= ~POULSBACK_HDMI_I2C_BITS;
    if (m.silent)
        return;
    if (m.error_at == (int)m.chunk) {
        m.hisr |= POULSBACK_HDMI_I2C_ERROR;
        return;
    }
    if (left > 64)
        m.hisr |= POULSBACK_HDMI_I2C_FULL;
    else if (left == 64 && m.last_full)
        m.hisr |= POULSBACK_HDMI_I2C_FULL | POULSBACK_HDMI_I2C_DONE;
    else
        m.hisr |= POULSBACK_HDMI_I2C_DONE;
}

static uint32_t model_read(void *ctx, uint32_t reg)
{
    (void)ctx;
    if (reg == POULSBACK_HDMI_ICRL) {
        if (m.busy_polls) {
            m.busy_polls--;
            return POULSBACK_HDMI_ICRL_BUSY;
        }
        return 0;
    }
    if (reg == POULSBACK_HDMI_HISR)
        return m.hisr;
    if (reg == POULSBACK_HDMI_HICR)
        return m.hicr;
    if (reg == POULSBACK_HDMI_HI2CHCR)
        return m.hcr;
    if (reg >= POULSBACK_HDMI_HI2CRDB0 && reg < POULSBACK_HDMI_HI2CRDB0 + 64) {
        unsigned int i, at = m.pos + (reg - POULSBACK_HDMI_HI2CRDB0);
        uint32_t v = 0;
        for (i = 0; i < 4; i++)
            v |= (uint32_t)m.edid[(m.start + at + i) & 511] << (8 * i);
        return v;
    }
    CHECK(!"read of an unmodelled register");
    return 0;
}

static void model_write(void *ctx, uint32_t reg, uint32_t v)
{
    (void)ctx;
    if (reg == POULSBACK_HDMI_HISR) {
        CHECK(!(v & ~POULSBACK_HDMI_I2C_BITS));
        if (v & 1)
            m.hisr_clears_hpd++;
        m.hisr &= ~v;
        return;
    }
    if (reg == POULSBACK_HDMI_ICRH) {
        if ((v & POULSBACK_HDMI_ICRH_RESET) && m.reset_clears)
            m.busy_polls = 0;
        m.resets += !!(v & POULSBACK_HDMI_ICRH_RESET);
        m.icrh = v;
        return;
    }
    if (reg == POULSBACK_HDMI_HI2CHCR) {
        if ((v & POULSBACK_HDMI_HCR_GO) && !(m.hcr & POULSBACK_HDMI_HCR_GO)) {
            CHECK((v & 0x0cu) == POULSBACK_HDMI_HCR_EDDC_READ);
            CHECK(m.icrh == POULSBACK_HDMI_ICRH_RUN);
            CHECK((m.hicr & POULSBACK_HDMI_I2C_BITS) == POULSBACK_HDMI_I2C_BITS);
            m.len = v >> 20;
            m.start = ((v >> 12) & 0xff) * 256 + ((v >> 4) & 0xff);
            m.pos = m.chunk = 0;
            chunk_status();
        } else if ((v & POULSBACK_HDMI_HCR_NEXT) && !(m.hisr & POULSBACK_HDMI_I2C_FULL)) {
            m.pos += 64;
            m.chunk++;
            chunk_status();
            v &= ~POULSBACK_HDMI_HCR_NEXT;
        } else if (v & POULSBACK_HDMI_HCR_NEXT) {
            CHECK(!"next chunk requested before FULL was cleared");
        }
        m.hcr = v;
        return;
    }
    CHECK(!"write of an unmodelled register");
}

static void model_hicr(void *ctx, uint32_t clear, uint32_t set)
{
    (void)ctx;
    CHECK(!((clear | set) & 1));
    m.hicr = (m.hicr & ~clear) | set;
}

static void model_sleep(void *ctx, unsigned int us)
{
    (void)ctx;
    m.slept_us += us;
}

static const struct poulsback_hdmi_ddc_io io = {
    .read = model_read, .write = model_write, .hicr = model_hicr, .sleep_us = model_sleep};

static void reset_model(void)
{
    unsigned int i;
    memset(&m, 0, sizeof(m));
    /* The two segments differ at every offset: a wrong segment reads other bytes. */
    for (i = 0; i < sizeof(m.edid); i++)
        m.edid[i] = (uint8_t)(i * 7 + 3 + (i >> 8) * 0x5a);
    m.hicr = 1; /* HPD enabled */
    m.hisr = 1; /* an HPD event pending */
    m.error_at = -1;
}

/* After any read: the unit stopped, its I2C status and enables cleared, HPD's
 * status and enable untouched. */
static void check_idle(void)
{
    CHECK(m.hcr == 0);
    CHECK((m.hisr & POULSBACK_HDMI_I2C_BITS) == 0);
    CHECK(m.hisr & 1);
    CHECK(m.hicr == 1);
    CHECK(m.hisr_clears_hpd == 0);
}

static void read_case(unsigned int len, uint8_t seg, uint8_t off, int last_full)
{
    uint8_t buf[300];
    unsigned int i, base = seg * 256u + off;
    reset_model();
    m.last_full = last_full;
    memset(buf, 0xa5, sizeof(buf));
    CHECK(poulsback_hdmi_ddc_read(&io, seg, off, buf, len) == 0 && m.start == base);
    for (i = 0; i < len; i++)
        CHECK(buf[i] == m.edid[(base + i) & 511]);
    for (i = len; i < sizeof(buf); i++)
        CHECK(buf[i] == 0xa5);
    check_idle();
}

/* i2c transfers as the DRM EDID reader sends them. */
static void message_cases(void)
{
    struct poulsback_hdmi_ddc_pointers p = {0, 0};
    uint8_t seg = 1, off = 0x80, block[128], two[2] = {0, 0};
    unsigned int i;
    reset_model();
    CHECK(poulsback_hdmi_ddc_message(&io, &p, 0x30, 0, &seg, 1) == 0);
    CHECK(poulsback_hdmi_ddc_message(&io, &p, 0x50, 0, &off, 1) == 0);
    CHECK(poulsback_hdmi_ddc_message(&io, &p, 0x50, 1, block, 128) == 0 && m.start == 384);
    for (i = 0; i < 128; i++)
        CHECK(block[i] == m.edid[384 + i]);
    /* A read without a new offset continues where the last one ended. */
    p = (struct poulsback_hdmi_ddc_pointers){0, 0};
    CHECK(poulsback_hdmi_ddc_message(&io, &p, 0x50, 1, block, 1) == 0);
    CHECK(poulsback_hdmi_ddc_message(&io, &p, 0x50, 1, block, 1) == 0);
    CHECK(block[0] == m.edid[1] && p.offset == 2);
    CHECK(poulsback_hdmi_ddc_message(&io, &p, 0x37, 1, block, 1) == -ENXIO);
    CHECK(poulsback_hdmi_ddc_message(&io, &p, 0x50, 0, two, 2) == -EOPNOTSUPP);
    CHECK(poulsback_hdmi_ddc_message(&io, &p, 0x30, 1, block, 1) == -EOPNOTSUPP);
    check_idle();
}

int main(void)
{
    static const unsigned int lens[] = {1, 63, 64, 65, 127, 128, 129, 256};
    uint8_t buf[300];
    unsigned int i, s;

    for (s = 0; s < 2; s++)
        for (i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
            read_case(lens[i], (uint8_t)s, 0, 0);
            read_case(lens[i], (uint8_t)s, 0x80, 1);
        }

    /* A bus error in the second chunk ends the read with -EIO. */
    reset_model();
    m.error_at = 1;
    CHECK(poulsback_hdmi_ddc_read(&io, 0, 0, buf, 128) == -EIO);
    check_idle();

    /* No answer: -ETIMEDOUT after the 50 ms wait. */
    reset_model();
    m.silent = 1;
    CHECK(poulsback_hdmi_ddc_read(&io, 0, 0, buf, 128) == -ETIMEDOUT);
    CHECK(m.slept_us == 50000);
    check_idle();

    /* A stuck bus: one soft reset frees it; a bus that stays stuck is
     * -EBUSY before the unit is started. */
    reset_model();
    m.busy_polls = 1000;
    m.reset_clears = 1;
    CHECK(poulsback_hdmi_ddc_read(&io, 0, 0, buf, 128) == 0 && m.resets == 1);
    check_idle();
    reset_model();
    m.busy_polls = 1000;
    CHECK(poulsback_hdmi_ddc_read(&io, 0, 0, buf, 128) == -EBUSY && m.resets == 1);
    CHECK(m.hcr == 0 && m.hicr == 1 && (m.hisr & 1));

    /* Lengths the unit cannot count are refused before any access. */
    reset_model();
    CHECK(poulsback_hdmi_ddc_read(&io, 0, 0, buf, 0) == 0);
    CHECK(poulsback_hdmi_ddc_read(&io, 0, 0, buf, POULSBACK_HDMI_DDC_MAX + 1) == -EINVAL);
    CHECK(m.resets == 0 && m.hcr == 0);

    message_cases();

    printf("hdmi-ddc: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
