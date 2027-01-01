// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The MSVDX firmware loader (poulsback_msvdx_fw.c) and state rule S3
 * (poulsback_msvdx_hw.c) on CPU stand-ins
 * ([msvdx-mocks](msvdx-mocks/msvdx_kernel_mocks.h) over vm-mocks): the real
 * map, reset, MMU set-up, upload, reload and suspend against a register model
 * with the MTX RAM window, the core register port and a boot that answers with
 * the signature; no firmware runs. After a load every register S3 compares
 * reads what the host programmed, an unload compares equal and powers off, and
 * a register lost after the boot is caught: the unload refuses (-EIO), keeps
 * the unit powered and names the register. */
#include "msvdx_kernel_mocks.h"

#include "../../kernel/video/poulsback_msvdx_hw.c"
#include "../../kernel/video/poulsback_msvdx_fw.c"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "msvdx-hw check %u line %d: %s\n", checks, __LINE__, #x);              \
        }                                                                                          \
    } while (0)

/* The register model: plain storage, except MSVDX_CONTROL's soft reset, which
 * completes at once, INTERRUPT_CLEAR, which clears its bits in
 * INTERRUPT_STATUS, MMU_MEM_REQ, which shows the reads modelled below, and
 * rendec_zero_reads reads of RENDEC_BASE_ADDR0 that return 0 and raise
 * INTERRUPT_STATUS bit 24 (a timed-out read), then the
 * rendec_script reads (a value, and whether it raises bit 24), and the MTX
 * ports below. Every write but the MTX RAM's words is logged with its offset
 * and value. */
static u32 regs[sizeof(mock_mmio_window) / 4];
#define REG(offset) regs[(offset) / 4U]
#define MAX_LOG 4096
static struct {
    u32 offset, value;
} log_[MAX_LOG];
static unsigned writes, rendec_zero_reads, rendec_n, rendec_pos;
static struct {
    u32 value;
    bool timeout;
} rendec_script[2];

/* requester_reads: reads a DMA channel has in flight; MMU_MEM_REQ shows them
 * and, with the MMU paused, they finish after each read of it. late_read: one
 * more such read, which the count shows only at the late_read-th read of
 * MMU_MEM_REQ. A channel soft reset while any is in flight or not yet shown
 * drops them from the count but not from the bus: orphaned_reads (seen
 * on device: the count below 0 after resets that read 0). */
static unsigned requester_reads, late_read, orphaned_reads;
/* held_reads: reads the paused MMU holds (after an MMU fault); they finish
 * only when it resumes. */
static unsigned held_reads;
/* memreq_bias: a count below 0 the counter keeps (seen as 0xf5),
 * added to what MMU_MEM_REQ shows, 8 bits. */
static unsigned memreq_bias;
/* The write of this offset (0: none) leaves a count that does not end. */
static unsigned bias_after;

/* The MTX: its RAM by region (code, data) and word, through the RAM window at
 * the bank and address MTX_RAM_CTRL selects; its PC, through the core register
 * port; and its start, which boots only from the image's first instruction. */
static unsigned boots, boot_write;
#define MODEL_REGION_BYTES 32768U
static unsigned model_bank_exp = 10;
#define MODEL_BANK_BYTES (4U << model_bank_exp)
static u32 mtx_ram[2][MODEL_REGION_BYTES / 4U], mtx_pc;
/* Words moved through the window, and those at an address outside their bank or
 * against the window's direction. */
static unsigned ram_writes, ram_reads, ram_misrouted;
/* Faults, 0 for none: the RAM window stays busy from the ram_busy_at-th word on
 * (1: before the first), the ram_corrupt_at-th word written is stored with one
 * bit changed, the core register port never answers, or the boot writes this
 * signature (NO_SIGNATURE: none). */
#define NO_SIGNATURE 1U
static struct {
    unsigned ram_busy_at, ram_corrupt_at;
    bool core_reg_stuck;
    u32 signature;
} fault;

static u32 *mtx_ram_word(bool read)
{
    static u32 nowhere;
    u32 ctrl = REG(MSVDX_MTX_RAM_CTRL), at = ctrl & MSVDX_MTX_RAM_CTRL_ADDR_MASK;
    u32 id = ctrl >> MSVDX_MTX_RAM_CTRL_ID_SHIFT;
    bool data = id >= 0x18U;

    if (ctrl & MSVDX_MTX_RAM_CTRL_AUTOINC)
        REG(MSVDX_MTX_RAM_CTRL) += 4U;
    if (at >= MODEL_REGION_BYTES || id != (data ? 0x18U : 0x10U) + at / MODEL_BANK_BYTES ||
        read != !!(ctrl & MSVDX_MTX_RAM_CTRL_READ)) {
        ram_misrouted++;
        return &nowhere;
    }
    return &mtx_ram[data][at / 4U];
}

static void mtx_start(void)
{
    boot_write = writes;
    if (mtx_pc != MSVDX_FW_CODE_BASE)
        return;
    boots++;
    if (fault.signature != NO_SIGNATURE)
        REG(MSVDX_COMMS_SIGNATURE) = fault.signature ? fault.signature : MSVDX_FW_SIGNATURE;
}

/* Reads of INTERRUPT_STATUS since the last kick. */
static unsigned status_reads;

/* Every access in order; a write's offset has bit 31 set, a read's value stays 0. */
#define TRACE_WRITE 0x80000000U
static struct access {
    u32 offset, value;
} trace[65536];
static unsigned accesses;

static u32 last_access;

static void trace_access(u32 offset, u32 value)
{
    last_access = offset;
    if (accesses < ARRAY_SIZE(trace))
        trace[accesses] = (struct access){offset, value};
    accesses++;
}

/* The DEAD_FROM-th access (0: none), a read, and every later read give all ones; what followed. */
static unsigned dead_from, dead_reads, dead_writes;
static u32 dead_at;

/* The AT-th access (0: none), a read, gets VALUE. */
static struct {
    unsigned at;
    u32 value, reg;
} wrong;

static u32 mock_mmio_read(u32 offset)
{
    trace_access(offset, 0);
    if (wrong.at && accesses == wrong.at) {
        wrong.reg = offset;
        return wrong.value;
    }
    if (dead_from && accesses >= dead_from) {
        if (accesses == dead_from)
            dead_at = offset;
        dead_reads += accesses > dead_from;
        return U32_MAX;
    }
    status_reads += offset == MSVDX_INTERRUPT_STATUS;
    if (offset == MSVDX_MTX_RAM_STAT)
        return fault.ram_busy_at && ram_writes + ram_reads + 1U >= fault.ram_busy_at
                   ? 0
                   : MSVDX_MTX_RAM_STAT_READY;
    if (offset == MSVDX_MTX_RAM_DATA) {
        ram_reads++;
        return *mtx_ram_word(true);
    }
    if (offset == MSVDX_MMU_MEM_REQ) {
        u32 shown;

        if (held_reads && !(REG(MSVDX_MMU_CONTROL0) & MSVDX_MMU_CTRL0_PAUSE))
            held_reads = 0;
        if (late_read && !--late_read)
            requester_reads++;
        shown = (held_reads + requester_reads + memreq_bias) & MSVDX_MMU_MEM_REQ_READS;
        if (REG(MSVDX_MMU_CONTROL0) & MSVDX_MMU_CTRL0_PAUSE)
            requester_reads = 0;
        return shown;
    }
    if (offset == MSVDX_RENDEC_BASE_ADDR0 && rendec_zero_reads) {
        rendec_zero_reads--;
        REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_S3_SYS_COMMAND_TIMEOUT;
        return 0;
    }
    if (offset == MSVDX_RENDEC_BASE_ADDR0 && rendec_pos < rendec_n) {
        if (rendec_script[rendec_pos].timeout)
            REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_S3_SYS_COMMAND_TIMEOUT;
        return rendec_script[rendec_pos++].value;
    }
    return REG(offset);
}

/* MMU_CONTROL0 as the core's reset leaves it, and its bits that no write clears; both 0: the reset
 * leaves it as it was. */
static u32 mmu_after_reset, mmu_stuck;

/* The VDC clock-gating word at the first register write after map(). */
static u32 gating_at_first_write;

static void mock_mmio_write(u32 offset, u32 value)
{
    trace_access(offset | TRACE_WRITE, value);
    dead_writes += dead_from && accesses > dead_from;
    if (!writes)
        gating_at_first_write = mock_vdc_clockgating;
    if (offset == MSVDX_MTX_RAM_DATA) {
        *mtx_ram_word(false) = value ^ (++ram_writes == fault.ram_corrupt_at ? 1U : 0U);
        return;
    }
    if (writes < MAX_LOG) {
        log_[writes].offset = offset;
        log_[writes].value = value;
    }
    writes++;
    if (bias_after && offset == bias_after)
        memreq_bias = 1;
    if (offset == MSVDX_MTX_KICKI)
        status_reads = 0;
    if (offset == MSVDX_CONTROL) {
        if ((value & MSVDX_CONTROL_SOFT_RESET) && (mmu_after_reset | mmu_stuck))
            REG(MSVDX_MMU_CONTROL0) = mmu_after_reset | mmu_stuck;
        value &= ~MSVDX_CONTROL_SOFT_RESET;
    }
    if (offset == MSVDX_MMU_CONTROL0)
        value |= mmu_stuck;
    if (offset == MSVDX_INTERRUPT_CLEAR)
        REG(MSVDX_INTERRUPT_STATUS) &= ~value;
    if (offset >= MSVDX_DMAC_COUNT_CH0 &&
        offset < MSVDX_DMAC_COUNT_CH0 + MSVDX_DMAC_CHANNELS * MSVDX_DMAC_CHANNEL_SPAN &&
        (offset - MSVDX_DMAC_COUNT_CH0) % MSVDX_DMAC_CHANNEL_SPAN == 0 &&
        (value & MSVDX_DMAC_COUNT_SRST)) {
        orphaned_reads += requester_reads + (late_read ? 1U : 0U);
        requester_reads = late_read = 0;
    }
    if (offset == MSVDX_MTX_RW_REQUEST && !fault.core_reg_stuck) {
        if (value == MSVDX_MTX_REG_PC)
            mtx_pc = REG(MSVDX_MTX_RW_DATA);
        value |= MSVDX_MTX_RW_DREADY;
    }
    if (offset == MSVDX_MTX_SOFT_RESET)
        mtx_pc = 0;
    REG(offset) = value;
    if (offset == MSVDX_MTX_ENABLE && (value & MSVDX_MTX_ENABLE_BIT))
        mtx_start();
}

void poulsback_vm_peek(struct poulsback_vm *vm, u64 va, u32 *pde, u32 *pte)
{
    (void)vm;
    (void)va;
    *pde = 0;
    *pte = 0;
}

static struct drm_device drm = {.dev = NULL};

/* MSVDX_MTX_RAM_BANK: COUNT banks of 4 << BANK bytes, the last of 4 << LAST. */
#define RAM_WORD(bank, count, last) ((last) << 24 | (bank) << 16 | (count) << 8)

static void map(struct poulsback_msvdx_hw *hw)
{
    memset(regs, 0, sizeof(regs));
    memset(hw, 0, sizeof(*hw));
    writes = 0;
    REG(MSVDX_MTX_RAM_BANK) = RAM_WORD(model_bank_exp, 8U, model_bank_exp);
    REG(MSVDX_CORE_ID) = 0x0303807fU;
    REG(MSVDX_CORE_REV) = 0x00010009U;
    CHECK(poulsback_msvdx_hw_map(&drm, hw) == 0);
}

static void reload(struct poulsback_msvdx_hw *hw)
{
    CHECK(poulsback_msvdx_hw_reload_fw(&drm, hw, true) == 0);
    CHECK(hw->fw_ready);
}

/* The host's directory is in all four bases, invalidated once between the last of them and the boot;
 * the load writes no MMU register after it. */
static void check_bound_at_boot(const struct poulsback_msvdx_hw *hw)
{
    const u32 bases[] = {MSVDX_MMU_DIR_LIST_BASE0, MSVDX_MMU_DIR_LIST_BASE1,
                         MSVDX_MMU_DIR_LIST_BASE2, MSVDX_MMU_DIR_LIST_BASE3};
    unsigned i, j, invalidated = 0;

    CHECK(writes <= MAX_LOG);
    for (i = 0; i < ARRAY_SIZE(bases); i++)
        CHECK(REG(bases[i]) == hw->msvdx_pd_phys);
    CHECK(REG(MSVDX_MMU_BANK_INDEX) == 0 && REG(MSVDX_MMU_CONTROL0) == 0);
    for (i = 0; i < writes; i++) {
        for (j = 0; j < ARRAY_SIZE(bases); j++) {
            if (log_[i].offset != bases[j])
                continue;
            CHECK(i < boot_write);
            invalidated = 0;
        }
        if (log_[i].offset == MSVDX_MMU_CONTROL0) {
            CHECK(i < boot_write);
            invalidated += !!(log_[i].value & MSVDX_MMU_CTRL0_INVALDC);
        }
    }
    CHECK(invalidated == 1);
}

static void unload_clean(struct poulsback_msvdx_hw *hw)
{
    unsigned errors = mock_drm_errors, offs = mock_power_offs;
    poulsback_msvdx_hw_unmap(&drm, hw, false);
    CHECK(mock_drm_errors == errors);
    CHECK(mock_power_offs == offs + 1);
    CHECK(!hw->mapped && !hw->power_on && !hw->fw_ready);
}

/* An unload (suspend) with one register changed refuses: the error names the
 * register, the unit stays powered and ready, and nothing is reset. */
static void check_unload_refused(struct poulsback_msvdx_hw *hw, u32 reg, u32 got, u32 want)
{
    char line[160];
    unsigned errors = mock_drm_errors, offs = mock_power_offs, w;
    struct msvdx_s3_diff diff = {0};

    CHECK(poulsback_msvdx_hw_check_state(hw, &diff, MSVDX_S3_NO_REFERENCE, false) == MSVDX_S3_HOLD);
    CHECK(diff.reg == reg && diff.got == got && diff.want == want);
    w = writes;
    CHECK(poulsback_msvdx_hw_suspend(&drm, hw) == -EIO);
    CHECK(mock_drm_errors == errors + 1);
    (void)snprintf(line, sizeof(line),
                   "MSVDX state check before suspend: reg 0x%04x = 0x%08x, programmed 0x%08x\n",
                   reg, got, want);
    CHECK(strcmp(mock_drm_last_error, line) == 0);
    CHECK(mock_power_offs == offs);
    CHECK(hw->power_on && hw->fw_ready);
    /* Only the clock enable the check itself writes. */
    CHECK(writes == w + 1 && log_[w].offset == MSVDX_MAN_CLK_ENABLE);
}

/* The loader puts every word of the shipped image at its place in the MTX RAM
 * and nothing else there, reads each back, leaves the RAM window as it found
 * it and starts the MTX once at the code base, twice on one unit. BANK_EXP: the RAM bank size,
 * 4 << BANK_EXP bytes, at which the upload changes banks. */
static void test_upload(unsigned bank_exp)
{
    const u32 text = ARRAY_SIZE(poulsback_msvdx_fw_text),
              data = ARRAY_SIZE(poulsback_msvdx_fw_data);
    const u32 at = (POULSBACK_MSVDX_FW_DATA_ADDR - MSVDX_FW_DATA_BASE) / 4U;
    const unsigned usual = model_bank_exp;
    struct poulsback_msvdx_hw hw;
    unsigned load, i, others;

    model_bank_exp = bank_exp;

    map(&hw);
    for (load = 0; load < 2; load++) {
        const unsigned before = boots;

        memset(mtx_ram, 0xee, sizeof(mtx_ram));
        ram_writes = ram_reads = ram_misrouted = 0;
        REG(MSVDX_MTX_RAM_CTRL) = 0x01200344U;
        REG(MSVDX_COMMS_MSG_COUNTER) = 7;
        CHECK(poulsback_msvdx_hw_reload_fw(&drm, &hw, true) == 0);
        CHECK(hw.fw_ready && boots == before + 1 && mtx_pc == MSVDX_FW_CODE_BASE);
        CHECK(ram_writes == text + data && ram_reads == text + data && !ram_misrouted);
        for (i = others = 0; i < ARRAY_SIZE(mtx_ram[0]); i++) {
            others += mtx_ram[0][i] != (i < text ? poulsback_msvdx_fw_text[i] : 0xeeeeeeeeU);
            others += mtx_ram[1][i] !=
                      (i >= at && i - at < data ? poulsback_msvdx_fw_data[i - at] : 0xeeeeeeeeU);
        }
        CHECK(!others);
        CHECK(REG(MSVDX_MTX_RAM_CTRL) == 0x01200344U);
        CHECK(REG(MSVDX_COMMS_MSG_COUNTER) == 0);
        CHECK(REG(MSVDX_FE_WDT_CM0) == MSVDX_FE_WDT_CM0_INIT &&
              REG(MSVDX_BE_WDT_CM0) == MSVDX_BE_WDT_CM0_INIT);
        CHECK(hw.ram_bank_bytes == MODEL_BANK_BYTES);
    }
    unload_clean(&hw);
    model_bank_exp = usual;
}

/* One load with the faults set: it returns ERROR and does not mark the unit
 * ready, and the MTX has started only if STARTED (a fault of the boot itself). */
static void upload_refused(struct poulsback_msvdx_hw *hw, int error, bool started)
{
    const unsigned before = boots;

    ram_writes = ram_reads = 0;
    hw->fw_ready = false;
    CHECK(poulsback_msvdx_hw_reload_fw(&drm, hw, true) == error);
    CHECK(!hw->fw_ready && boots == before + started);
    CHECK(REG(MSVDX_HOST_INTERRUPT_ENABLE) == 0);
    CHECK(started || !(REG(MSVDX_MTX_ENABLE) & MSVDX_MTX_ENABLE_BIT));
    memset(&fault, 0, sizeof(fault));
}

/* A word of the RAM that reads all ones while the port answers is another word, not a unit that is
 * gone: the load fails, the port gets its control word back, and the next load works. */
static void test_upload_ones(void)
{
    const u32 image = ARRAY_SIZE(poulsback_msvdx_fw_text) + ARRAY_SIZE(poulsback_msvdx_fw_data);
    struct poulsback_msvdx_hw hw;
    unsigned at, seen;

    map(&hw);
    reload(&hw);
    accesses = 0;
    reload(&hw);
    for (at = seen = 0; seen < 3; at++)
        seen += trace[at].offset == MSVDX_MTX_RAM_DATA;
    REG(MSVDX_MTX_RAM_CTRL) = 0x01200344U;
    accesses = 0;
    wrong.at = at;
    wrong.value = U32_MAX;
    upload_refused(&hw, -EIO, false);
    CHECK(!hw.gone && ram_writes == image && ram_reads == 2 && wrong.reg == MSVDX_MTX_RAM_DATA);
    CHECK(REG(MSVDX_MTX_RAM_CTRL) == 0x01200344U);
    wrong.at = 0;
    reload(&hw);
    unload_clean(&hw);
}

/* Each on a unit that has booted before, so its signature is still there to be
 * taken for the new boot's. */
static void test_upload_faults(void)
{
    const unsigned text = ARRAY_SIZE(poulsback_msvdx_fw_text);
    const unsigned words = text + ARRAY_SIZE(poulsback_msvdx_fw_data);
    const unsigned word[] = {1, 2, MODEL_BANK_BYTES / 4U + 1U, text, text + 1U, words};
    struct poulsback_msvdx_hw hw;
    unsigned i;

    map(&hw);
    reload(&hw);

    /* A word that reads back wrong, in every chunk. */
    for (i = 0; i < ARRAY_SIZE(word); i++) {
        fault.ram_corrupt_at = word[i];
        upload_refused(&hw, -EIO, false);
        CHECK(ram_writes == words && ram_reads == word[i]);
    }
    /* The RAM window busy: before the first word, in the upload, in the
     * read-back. */
    for (i = 0; i < 2U * words; i += words / 2U) {
        fault.ram_busy_at = i + 1U;
        REG(MSVDX_MTX_RAM_CTRL) = 0x01200344U;
        upload_refused(&hw, -ETIMEDOUT, false);
        CHECK(ram_writes + ram_reads == i);
        /* A busy port does not get its control word back: the wait is the last access. */
        CHECK(last_access == MSVDX_MTX_RAM_STAT);
        CHECK(!i || REG(MSVDX_MTX_RAM_CTRL) != 0x01200344U);
    }
    fault.core_reg_stuck = true;
    upload_refused(&hw, -ETIMEDOUT, false);
    CHECK(ram_reads == words);
    /* The boot: no signature, or another one. */
    fault.signature = NO_SIGNATURE;
    upload_refused(&hw, -ETIMEDOUT, true);
    fault.signature = MSVDX_FW_SIGNATURE ^ 1U;
    upload_refused(&hw, -ETIMEDOUT, true);
    /* Banks the image does not fit, by one size too, or the loader does not know: no word is
     * moved. */
    for (i = 0; i < 3; i++) {
        const u32 exp[] = {4, 8, 14};

        REG(MSVDX_MTX_RAM_BANK) = exp[i] << MSVDX_MTX_RAM_BANK_SIZE_SHIFT;
        upload_refused(&hw, i == 2 ? -EIO : -EINVAL, false);
        CHECK(!ram_writes && !ram_reads);
    }
    REG(MSVDX_MTX_RAM_BANK) = model_bank_exp << MSVDX_MTX_RAM_BANK_SIZE_SHIFT;
    reload(&hw);
    unload_clean(&hw);
}

/* The RAM's size counts the banks and the last one's size only where the record says so. The first
 * case is a Cedarview board's: 69632 bytes. */
static void test_ram_size(void)
{
    static const struct {
        u32 bank, count, last;
        int counted; /* the load's result with the record's ram_banks */
    } cases[] = {{12, 5, 10, 0},       {10, 4, 10, 0},     {10, 10, 10, 0},
                 {11, 2, 11, 0},       {9, 7, 9, 0},       {10, 4, 9, 0},
                 {10, 4, 8, -EINVAL},  {9, 7, 8, -EINVAL}, {10, 3, 10, -EINVAL},
                 {10, 1, 10, -EINVAL}, {10, 0, 10, -EIO},  {10, 4, 14, -EIO}};
    const unsigned usual = model_bank_exp;
    static int vdc;

    for (unsigned i = 0; i < 2U * ARRAY_SIZE(cases); i++) {
        const unsigned c = i / 2U;
        const bool counted = i & 1U;
        const int error = counted ? cases[c].counted : 0;
        struct poulsback_msvdx_hw hw;

        mock_dev_priv = (struct drm_psb_private){
            .ops = counted ? &mock_cedarview_ops : &mock_tunnel_creek_ops, .vdc_reg = &vdc};
        model_bank_exp = cases[c].bank;
        map(&hw);
        REG(MSVDX_MTX_RAM_BANK) = RAM_WORD(cases[c].bank, cases[c].count, cases[c].last);
        if (error) {
            upload_refused(&hw, error, false);
            CHECK(!ram_writes && !ram_reads);
            CHECK(strstr(mock_drm_last_error,
                         error == -EIO ? "unknown layout" : "needs 14160 bytes") != NULL);
        } else {
            reload(&hw);
        }
        unload_clean(&hw);
    }
    model_bank_exp = usual;
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
}

/* The rings. A message that does not fit before the end is
 * padded and wraps; its words are stored first, then the write index, then the
 * kick. A full ring or a bad index stores nothing. A reply is taken only when
 * all its words are published, and a malformed one is refused; both leave the
 * read index. */
static void test_rings(void)
{
    const u8 msg[MSVDX_RENDER_BYTES] = {MSVDX_RENDER_BYTES, MSVDX_RENDER_ID};
    const u32 bad[] = {0, 3, 12U | 0xffU << 8};
    struct poulsback_msvdx_hw hw;
    struct msvdx_reply got = {0};
    unsigned w, i;

    map(&hw);
    reload(&hw);
    REG(MSVDX_COMMS_TO_MTX_RD) = REG(MSVDX_COMMS_TO_MTX_WRT) = MSVDX_TO_MTX_WORDS - 3U;
    w = writes;
    CHECK(poulsback_msvdx_hw_send_msg(&hw, msg, sizeof(msg)) == 0);
    CHECK(writes == w + 14U && log_[w].offset == MSVDX_MAN_CLK_ENABLE);
    for (i = 0; i < 11; i++)
        CHECK(log_[w + 1U + i].offset ==
              MSVDX_TO_MTX_RING + (MSVDX_TO_MTX_WORDS - 3U + i) % MSVDX_TO_MTX_WORDS * 4U);
    CHECK(log_[w + 1U].value == 12U && REG(MSVDX_TO_MTX_RING) == get_unaligned_le32(msg));
    CHECK(log_[w + 12U].offset == MSVDX_COMMS_TO_MTX_WRT && log_[w + 12U].value == 8U);
    CHECK(log_[w + 13U].offset == MSVDX_MTX_KICKI && log_[w + 13U].value == 1U);
    for (i = 0; i < 2; i++) {
        REG(MSVDX_COMMS_TO_MTX_RD) = i ? MSVDX_TO_MTX_WORDS : 9U;
        w = writes;
        CHECK(poulsback_msvdx_hw_send_msg(&hw, msg, sizeof(msg)) == (i ? -EIO : -EAGAIN));
        CHECK(writes == w + 1U && log_[w].offset == MSVDX_MAN_CLK_ENABLE);
    }

    CHECK(poulsback_msvdx_hw_pop_reply(&drm, &hw, &got) == 0);
    REG(MSVDX_TO_HOST_RING + (MSVDX_TO_HOST_WORDS - 1U) * 4U) = 12U | MSVDX_COMPLETED_ID << 8;
    REG(MSVDX_TO_HOST_RING) = 0x1234U;
    REG(MSVDX_TO_HOST_RING + 4U) = MSVDX_RENDER_FLAG_HOST_INT;
    REG(MSVDX_COMMS_TO_HOST_RD) = MSVDX_TO_HOST_WORDS - 1U;
    REG(MSVDX_COMMS_TO_HOST_WRT) = 1;
    CHECK(poulsback_msvdx_hw_pop_reply(&drm, &hw, &got) == 0);
    CHECK(REG(MSVDX_COMMS_TO_HOST_RD) == MSVDX_TO_HOST_WORDS - 1U);
    REG(MSVDX_COMMS_TO_HOST_WRT) = 2;
    CHECK(poulsback_msvdx_hw_pop_reply(&drm, &hw, &got) == 1);
    CHECK(got.kind == MSVDX_REPLY_COMPLETED && got.fence_value == 0x1234U &&
          got.status_flags == MSVDX_RENDER_FLAG_HOST_INT);
    CHECK(REG(MSVDX_COMMS_TO_HOST_RD) == 2U);
    for (i = 0; i < ARRAY_SIZE(bad); i++) {
        REG(MSVDX_TO_HOST_RING + 8U) = bad[i];
        REG(MSVDX_COMMS_TO_HOST_WRT) = 5;
        CHECK(poulsback_msvdx_hw_pop_reply(&drm, &hw, &got) == -EIO);
        CHECK(REG(MSVDX_COMMS_TO_HOST_RD) == 2U);
    }
    unload_clean(&hw);
}

/* The first load and a reset's reload. */
static void test_boot_then_unload(void)
{
    struct poulsback_msvdx_hw hw;
    struct msvdx_s3_diff diff = {0};
    unsigned i, before = boots;

    map(&hw);
    for (i = 0; i < 2; i++) {
        reload(&hw);
        check_bound_at_boot(&hw);
        CHECK(poulsback_msvdx_hw_check_state(&hw, &diff, MSVDX_S3_NO_REFERENCE, false) ==
              MSVDX_S3_MATCH);
    }
    CHECK(boots == before + 2);
    unload_clean(&hw);
}

/* Every register S3 compares, changed after the boot, is caught; the bits the
 * comparison leaves out (the directory bases' page offset, BANK_INDEX,
 * MMU_CONTROL0's FLUSH, INVALDC and PAUSE) are not. */
static void test_lost_register_caught(void)
{
    const u32 compared[] = {MSVDX_MMU_DIR_LIST_BASE0, MSVDX_MMU_DIR_LIST_BASE1,
                            MSVDX_MMU_DIR_LIST_BASE2, MSVDX_MMU_DIR_LIST_BASE3,
                            MSVDX_RENDEC_BASE_ADDR0,  MSVDX_RENDEC_BASE_ADDR1,
                            MSVDX_RENDEC_BUFFER_SIZE};
    struct poulsback_msvdx_hw hw;
    struct msvdx_s3_diff diff = {0};
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(compared); i++) {
        u32 want;
        map(&hw);
        reload(&hw);
        want = REG(compared[i]);
        REG(compared[i]) = 0;
        check_unload_refused(&hw, compared[i], 0, want);
        REG(compared[i]) = want ^ 0x00100000U;
        check_unload_refused(&hw, compared[i], want ^ 0x00100000U, want);
        REG(compared[i]) = want;
        unload_clean(&hw);
    }

    map(&hw);
    reload(&hw);
    REG(MSVDX_MMU_CONTROL0) = 0x10U;
    check_unload_refused(&hw, MSVDX_MMU_CONTROL0, 0x10U, 0);
    REG(MSVDX_MMU_CONTROL0) = 0;
    REG(MSVDX_MMU_DIR_LIST_BASE2) = 0;
    check_unload_refused(&hw, MSVDX_MMU_DIR_LIST_BASE2, 0, hw.msvdx_pd_phys);

    REG(MSVDX_MMU_DIR_LIST_BASE2) = hw.msvdx_pd_phys | 0xfffU;
    REG(MSVDX_MMU_BANK_INDEX) = 0xffffffffU;
    REG(MSVDX_MMU_CONTROL0) = MSVDX_MMU_CTRL0_FLUSH_INVALDC | MSVDX_MMU_CTRL0_PAUSE;
    CHECK(poulsback_msvdx_hw_check_state(&hw, &diff, MSVDX_S3_NO_REFERENCE, false) ==
          MSVDX_S3_MATCH);
    unload_clean(&hw);
}

/* The RENDEC re-read on the real check: RENDEC_BASE_ADDR0 reads 0 twice while
 * bit 24 rises, then the programmed value. The check recovers, writes exactly
 * one INTERRUPT_CLEAR of bit 24 besides its clock enable, and counts it. With
 * bit 24 already set in the reference the same read holds and writes only the
 * clock enable. */
static void test_rendec_read_recovered(void)
{
    struct poulsback_msvdx_hw hw;
    struct msvdx_s3_diff diff = {0};
    unsigned w;
    u64 before;

    map(&hw);
    reload(&hw);
    REG(MSVDX_INTERRUPT_STATUS) = 0x04504021U;
    rendec_zero_reads = 2;
    w = writes;
    before = mock_now_ns;
    CHECK(poulsback_msvdx_hw_check_state(&hw, &diff, 0x04504021U, false) == MSVDX_S3_RECOVERED);
    CHECK(diff.reg == MSVDX_RENDEC_BASE_ADDR0 && diff.got == 0 && diff.rereads == 3);
    CHECK(hw.s3.recovered == 1 && hw.s3.at_ns[0] > before && hw.s3.at_ns[0] <= mock_now_ns);
    CHECK(writes == w + 2 && log_[w].offset == MSVDX_MAN_CLK_ENABLE);
    CHECK(log_[w + 1].offset == MSVDX_INTERRUPT_CLEAR &&
          log_[w + 1].value == MSVDX_S3_SYS_COMMAND_TIMEOUT);

    rendec_zero_reads = 1;
    w = writes;
    CHECK(poulsback_msvdx_hw_check_state(&hw, &diff, 0x05504021U, false) == MSVDX_S3_HOLD);
    CHECK(diff.reg == MSVDX_RENDEC_BASE_ADDR0 && diff.rereads == 0 && hw.s3.recovered == 1);
    CHECK(writes == w + 1 && log_[w].offset == MSVDX_MAN_CLK_ENABLE);
    REG(MSVDX_INTERRUPT_STATUS) = 0;
    unload_clean(&hw);
}

/* A reload of a running unit masks its interrupt source, then
 * asks the caller's admission (drain and final fault/HOLD check). */
static struct {
    unsigned calls, at_write;
    u32 enable_seen;
    int verdict;
} admit_rec;

static int admit_probe(void *ctx)
{
    (void)ctx;
    admit_rec.calls++;
    admit_rec.at_write = writes;
    admit_rec.enable_seen = REG(MSVDX_HOST_INTERRUPT_ENABLE);
    return admit_rec.verdict;
}

/* The caller's gate of the mask: refused once its unit
 * is in HOLD. */
static bool live_held;
static bool live_enter(void *ctx, unsigned long *flags)
{
    (void)ctx;
    *flags = 0;
    return !live_held;
}
static void live_exit(void *ctx, unsigned long flags)
{
    (void)ctx;
    (void)flags;
}
static const struct msvdx_live_gate live = {live_enter, live_exit, NULL};

/* A unit already in HOLD (its HOLD masked the source): the gate
 * refuses and the reload writes nothing, not even the mask, and asks no
 * admission. */
static void test_reload_already_held(void)
{
    struct poulsback_msvdx_hw hw;
    unsigned w, before;

    map(&hw);
    reload(&hw);
    memset(&admit_rec, 0, sizeof(admit_rec));
    live_held = true;
    w = writes;
    before = boots;
    CHECK(poulsback_msvdx_hw_reload_admitted(&drm, &hw, true, &live, admit_probe) == -EIO);
    live_held = false;
    CHECK(writes == w && !admit_rec.calls && boots == before);
    CHECK(REG(MSVDX_HOST_INTERRUPT_ENABLE) == MSVDX_IRQ_ENABLE_MASK);
    unload_clean(&hw);
}

/* HOLD wins: once the admission refuses, nothing past the mask is written: no
 * writer stop, soft reset, MMU set-up, upload or interrupt enable. */
static void test_reload_hold_wins(void)
{
    struct poulsback_msvdx_hw hw;
    unsigned w, before;

    map(&hw);
    reload(&hw);
    CHECK(REG(MSVDX_HOST_INTERRUPT_ENABLE) == MSVDX_IRQ_ENABLE_MASK);
    memset(&admit_rec, 0, sizeof(admit_rec));
    admit_rec.verdict = -EIO;
    w = writes;
    before = boots;
    CHECK(poulsback_msvdx_hw_reload_admitted(&drm, &hw, true, &live, admit_probe) == -EIO);
    CHECK(admit_rec.calls == 1 && admit_rec.enable_seen == 0);
    CHECK(admit_rec.at_write == w + 1 && log_[w].offset == MSVDX_HOST_INTERRUPT_ENABLE &&
          log_[w].value == 0);
    CHECK(writes == admit_rec.at_write && boots == before);
    CHECK(REG(MSVDX_HOST_INTERRUPT_ENABLE) == 0);
    unload_clean(&hw);
}

/* Admitted: the same mask first, then the whole reload, the source enabled
 * again at its end. A powered-off unit (after a suspend) takes no MMIO before
 * the admission. */
static void test_reload_admitted(void)
{
    struct poulsback_msvdx_hw hw;
    unsigned w, before, i, soft_reset = 0;

    map(&hw);
    reload(&hw);
    memset(&admit_rec, 0, sizeof(admit_rec));
    w = writes;
    before = boots;
    CHECK(poulsback_msvdx_hw_reload_admitted(&drm, &hw, true, &live, admit_probe) == 0);
    CHECK(admit_rec.calls == 1 && admit_rec.enable_seen == 0 && admit_rec.at_write == w + 1);
    for (i = admit_rec.at_write; i < writes && i < MAX_LOG; i++)
        if (log_[i].offset == MSVDX_CONTROL && log_[i].value == MSVDX_CONTROL_SW_RESET_ALL)
            soft_reset++;
    CHECK(soft_reset == 1 && boots == before + 1 && hw.fw_ready);
    CHECK(REG(MSVDX_HOST_INTERRUPT_ENABLE) == MSVDX_IRQ_ENABLE_MASK);

    CHECK(poulsback_msvdx_hw_suspend(&drm, &hw) == 0 && !hw.power_on);
    memset(&admit_rec, 0, sizeof(admit_rec));
    w = writes;
    CHECK(poulsback_msvdx_hw_reload_admitted(&drm, &hw, true, &live, admit_probe) == 0);
    CHECK(admit_rec.calls == 1 && admit_rec.at_write == w && hw.power_on && hw.fw_ready);
    unload_clean(&hw);
}

/* The mask's read-back gives all ones: the unit is marked, nobody is asked, nothing follows. */
static void test_reload_gone(void)
{
    struct poulsback_msvdx_hw hw;

    map(&hw);
    reload(&hw);
    memset(&admit_rec, 0, sizeof(admit_rec));
    accesses = dead_reads = dead_writes = 0;
    dead_from = 2;
    CHECK(poulsback_msvdx_hw_reload_admitted(&drm, &hw, true, &live, admit_probe) == -EIO);
    CHECK(dead_at == MSVDX_HOST_INTERRUPT_ENABLE && accesses == 2 && hw.gone);
    CHECK(!admit_rec.calls);
    dead_from = 0;
    hw.gone = false;
    unload_clean(&hw);
}

/* S3 before a reload's reset, RENDEC_BASE_ADDR0 read 0 with bit 24 already
 * in the reference (seen on device): unread, and the reset re-reads it
 * after its read drain, between the MMU pause and the soft reset, with bit 24
 * cleared first. CASE 0: the programmed value twice, the reset goes on
 * (s3_drain_recovered); 1: another value, HOLD before the soft reset; 2: a 0
 * without bit 24, HOLD; 3: a 0 with bit 24 raised again, the reset goes on
 * (s3_unreadable_resets). The same read on a check no reset follows is a
 * HOLD (test_rendec_read_recovered). */
static struct poulsback_msvdx_hw *admit_hw;
static enum msvdx_s3_verdict admit_verdict;

static int admit_s3(void *ctx)
{
    struct msvdx_s3_diff diff = {0};

    (void)ctx;
    admit_verdict = poulsback_msvdx_hw_check_state(admit_hw, &diff, 0x05504021U, true);
    return admit_verdict == MSVDX_S3_HOLD ? -EIO : 0;
}

static void unread_case(int which)
{
    const u32 want = POULSBACK_VM_MSVDX_RENDEC_A_VA;
    const u32 values[4][2] = {{want, want}, {want, 0x4a001000U}, {0, 0}, {0, 0}};
    struct poulsback_msvdx_hw hw;
    unsigned w, i, errors, pause = 0, clear = 0, reset = 0, srst = 0;
    bool goes_on = which == 0 || which == 3;
    int ret;

    map(&hw);
    reload(&hw);
    admit_hw = &hw;
    rendec_zero_reads = 1;
    rendec_n = 2;
    rendec_pos = 0;
    for (i = 0; i < 2; i++) {
        rendec_script[i].value = values[which][i];
        rendec_script[i].timeout = which == 3;
    }
    w = writes;
    errors = mock_drm_errors;
    ret = poulsback_msvdx_hw_reload_admitted(&drm, &hw, true, &live, admit_s3);
    CHECK(admit_verdict == MSVDX_S3_UNREAD && rendec_pos == 2 && !hw.s3_unread_reg);
    for (i = w; i < writes && i < MAX_LOG; i++) {
        if (log_[i].offset == MSVDX_MMU_CONTROL0 && log_[i].value == MSVDX_MMU_CTRL0_PAUSE &&
            !clear)
            pause = i;
        if (log_[i].offset >= MSVDX_DMAC_COUNT_CH0 &&
            log_[i].offset < MSVDX_DMAC_COUNT_CH0 + MSVDX_DMAC_CHANNELS * MSVDX_DMAC_CHANNEL_SPAN &&
            (log_[i].value & MSVDX_DMAC_COUNT_SRST) && !clear)
            srst = i;
        if (log_[i].offset == MSVDX_INTERRUPT_CLEAR &&
            log_[i].value == MSVDX_S3_SYS_COMMAND_TIMEOUT && !clear)
            clear = i;
        if (log_[i].offset == MSVDX_CONTROL && log_[i].value == MSVDX_CONTROL_SW_RESET_ALL &&
            !reset)
            reset = i;
    }
    /* The re-read runs after drain B: past the writer stop's last channel
     * reset and the pause after it (not after drain A). */
    CHECK(srst && pause > srst && clear > pause);
    CHECK(hw.s3_drain_recovered == (which == 0) && hw.s3_unreadable_resets == (which == 3));
    if (goes_on) {
        CHECK(ret == 0 && reset > clear && hw.fw_ready && mock_drm_errors == errors);
    } else {
        CHECK(ret == -EIO && !reset && mock_drm_errors == errors + 1);
        CHECK(strstr(mock_drm_last_error, "after the read drain") != NULL);
    }
    rendec_n = 0;
    REG(MSVDX_INTERRUPT_STATUS) = 0;
    unload_clean(&hw);
}

/* A unit that is gone from the WHICH-th read of that settling on: INTERRUPT_STATUS, the register
 * twice, INTERRUPT_STATUS. No register there holds all ones, which would pass for bit 24: the unit
 * is marked and that read is the last access. */
static void unread_gone_case(unsigned which)
{
    struct poulsback_msvdx_hw hw;
    unsigned at = 0, dead;

    for (dead = 0; dead < 2; dead++) {
        const unsigned errors = mock_drm_errors;
        unsigned i, clears = 0;
        int ret;

        map(&hw);
        reload(&hw);
        admit_hw = &hw;
        rendec_zero_reads = 1;
        rendec_n = 2;
        rendec_pos = 0;
        for (i = 0; i < 2; i++) {
            rendec_script[i].value = 0;
            rendec_script[i].timeout = true;
        }
        accesses = dead_reads = dead_writes = 0;
        dead_from = dead ? at : 0;
        ret = poulsback_msvdx_hw_reload_admitted(&drm, &hw, true, &live, admit_s3);
        dead_from = 0;
        if (dead) {
            CHECK(ret == -EIO && hw.gone && accesses == at && !dead_writes);
            CHECK(dead_at == (which % 3U ? MSVDX_RENDEC_BASE_ADDR0 : MSVDX_INTERRUPT_STATUS));
            CHECK(!hw.s3_unreadable_resets && mock_drm_errors == errors + 1);
            CHECK(strstr(mock_drm_last_error, "(unit unreadable)") != NULL);
        } else {
            CHECK(!ret && !hw.gone && hw.s3_unreadable_resets == 1);
            for (i = 0; i < accesses && !clears; i++)
                clears = trace[i].offset == MSVDX_INTERRUPT_CLEAR; /* its read-back */
            at = i + 1U + which;
        }
        rendec_n = rendec_zero_reads = 0;
        REG(MSVDX_INTERRUPT_STATUS) = 0;
        hw.gone = false;
        unload_clean(&hw);
    }
}

/* The program counter's read waits up to 1 ms for the core register port, a look each
 * microsecond, and does not take the data of a port that is not ready. */
static void test_read_pc(void)
{
    struct poulsback_msvdx_hw hw;
    u64 begin;

    map(&hw);
    reload(&hw);
    accesses = 0;
    CHECK(poulsback_msvdx_hw_read_pc(&hw) == REG(MSVDX_MTX_RW_DATA) && accesses == 3);
    CHECK(last_access == MSVDX_MTX_RW_DATA);
    fault.core_reg_stuck = true;
    REG(MSVDX_MTX_RW_REQUEST) = 0;
    accesses = 0;
    begin = mock_now_ns;
    CHECK(poulsback_msvdx_hw_read_pc(&hw) == U32_MAX && last_access == MSVDX_MTX_RW_REQUEST);
    CHECK(mock_now_ns - begin >= 1000000U && mock_now_ns - begin <= 1002000U);
    CHECK(accesses > 400 && accesses < 600); /* the model takes a microsecond for a read, too */
    fault.core_reg_stuck = false;
    unload_clean(&hw);
}

/* One count of all ones at the start of the first drain: a chip with reset_pulse stops there, the
 * others wait as for any other count. */
static void test_drain_ones(const struct psb_ops *ops, bool pulse)
{
    static int vdc;
    struct poulsback_msvdx_hw hw;

    mock_dev_priv = (struct drm_psb_private){.ops = ops, .vdc_reg = &vdc};
    map(&hw);
    reload(&hw);
    accesses = 0;
    wrong.at = 3; /* after the clocks and the MMU's pause */
    wrong.value = U32_MAX;
    if (pulse) {
        CHECK(poulsback_msvdx_hw_reload_fw(&drm, &hw, true) == -EIO && hw.gone && accesses == 3);
        hw.gone = false;
    } else {
        reload(&hw);
        CHECK(!hw.gone);
    }
    CHECK(wrong.reg == MSVDX_MMU_MEM_REQ);
    wrong.at = 0;
    reload(&hw);
    unload_clean(&hw);
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
}

/* Reads the paused MMU holds after an MMU fault (on the Dell,
 * 2 left each time): the reset goes ahead with them held, and the
 * MMU is never resumed before the soft reset. */
static void test_reset_held_reads(void)
{
    struct poulsback_msvdx_hw hw;
    unsigned w, i, resumed = 0, sw_reset = 0;

    map(&hw);
    reload(&hw);
    held_reads = 2;
    w = writes;
    reload(&hw);
    for (i = w; i < writes && i < MAX_LOG; i++) {
        if (log_[i].offset == MSVDX_CONTROL && (log_[i].value & MSVDX_CONTROL_SW_RESET_ALL) &&
            !sw_reset)
            sw_reset = i;
        if (log_[i].offset == MSVDX_MMU_CONTROL0 && !sw_reset &&
            !(log_[i].value & MSVDX_MMU_CTRL0_PAUSE))
            resumed++;
    }
    CHECK(sw_reset && !resumed);
    CHECK(hw.fw_ready && held_reads == 2U);
    held_reads = 0;
    unload_clean(&hw);
}

/* The reset pauses the MMU and drains every requester's reads, until
 * MSVDX_DRAIN_ZERO_READS reads in a row show none, before the S4 stop resets a
 * DMA channel, and pauses again after the stop, before the soft reset.
 * REQUESTER reads in flight and one the count shows only at its LATE-th read
 * all finish; none is orphaned. The parent order (stop, then pause and drain)
 * orphans them; a drain that ends after fewer zero reads orphans the late one
 * (LATE = 10 with none in flight pins the count of 10). */
static void test_reset_drains_before_stop(unsigned requester, unsigned late)
{
    struct poulsback_msvdx_hw hw;
    unsigned w, i, pause = 0, srst = 0, last_srst = 0, sw_reset = 0, pause_after = 0;

    map(&hw);
    reload(&hw);
    requester_reads = requester;
    late_read = late;
    orphaned_reads = 0;
    w = writes;
    reload(&hw);
    for (i = w; i < writes && i < MAX_LOG && !sw_reset; i++) {
        bool is_pause =
            log_[i].offset == MSVDX_MMU_CONTROL0 && (log_[i].value & MSVDX_MMU_CTRL0_PAUSE);
        if (!pause && is_pause)
            pause = i;
        if (log_[i].offset >= MSVDX_DMAC_COUNT_CH0 &&
            log_[i].offset < MSVDX_DMAC_COUNT_CH0 + MSVDX_DMAC_CHANNELS * MSVDX_DMAC_CHANNEL_SPAN &&
            (log_[i].value & MSVDX_DMAC_COUNT_SRST)) {
            if (!srst)
                srst = i;
            last_srst = i;
        }
        if (last_srst && i > last_srst && is_pause)
            pause_after = i;
        if (log_[i].offset == MSVDX_CONTROL && (log_[i].value & MSVDX_CONTROL_SW_RESET_ALL))
            sw_reset = i;
    }
    CHECK(pause && srst && pause < srst);
    CHECK(pause_after && sw_reset && pause_after < sw_reset);
    CHECK(orphaned_reads == 0 && requester_reads == 0 && late_read == 0);
    CHECK(hw.fw_ready);
    requester_reads = late_read = orphaned_reads = 0;
    unload_clean(&hw);
}

/* A drain that never reads 0 ends at its bound, is counted and logged,
 * and the reset goes on (no HOLD): reads the paused MMU holds after a fault
 * (both drains, the MMU never resumed) and a count below 0 that the counter
 * keeps (both drains, and the read after the soft reset). */
static void test_reset_drains_end_at_bound(void)
{
    struct poulsback_msvdx_hw hw;
    u64 t0, plain;

    map(&hw);
    reload(&hw);
    t0 = mock_now_ns;
    reload(&hw);
    plain = mock_now_ns - t0;
    CHECK(hw.drain_left == 0 && hw.reset_memreq_left == 0);
    held_reads = 2;
    t0 = mock_now_ns;
    reload(&hw);
    CHECK(hw.fw_ready && hw.drain_left == 2 && hw.reset_memreq_left == 1);
    /* Both drains wait out their bound (with the plain reload's own steps
     * taken out, about 2 ms) and none runs past it by more than a poll step. */
    CHECK(mock_now_ns - t0 - plain >= 3U * MSVDX_DRAIN_TIMEOUT_US * 500U &&
          mock_now_ns - t0 - plain <= 2U * (MSVDX_DRAIN_TIMEOUT_US + 20U) * 1000U);
    held_reads = 0;
    memreq_bias = 0xf3U;
    reload(&hw);
    CHECK(hw.fw_ready && hw.drain_left == 4 && hw.reset_memreq_left == 2);
    memreq_bias = 0;
    unload_clean(&hw);
}

/* Which HW_PANIC is HOLD. The word our firmware sends for an
 * expired DMA wait (test_msvdx_fw_image.py, the control fetch on channel 0's
 * IRQ_STAT 0x050c) is HOLD even right after the job's CMD_FAILED; a decode
 * error, another expired wait or a word without a reason there is a reset. */
static void test_panic_action(void)
{
    const u32 dma = (MSVDX_PANIC_SITE_DMA << 12 | 0x050cU) << 8 | MSVDX_PANIC_REASON_TIMEOUT;
    const u32 flush = (7U << 12 | 0x089cU) << 8 | MSVDX_PANIC_REASON_TIMEOUT;

    CHECK(poulsback_msvdx_hw_panic_action(dma, false, true, false) == MSVDX_PANIC_HOLD);
    CHECK(poulsback_msvdx_hw_panic_action(flush, false, true, false) == MSVDX_PANIC_RESET);
    CHECK(poulsback_msvdx_hw_panic_action(MSVDX_PANIC_REASON_DECODE, false, true, false) ==
          MSVDX_PANIC_RESET);
    CHECK(poulsback_msvdx_hw_panic_action(0, false, true, false) == MSVDX_PANIC_RESET);
    /* A job still active, or no CMD_FAILED before: HOLD whatever the word. */
    CHECK(poulsback_msvdx_hw_panic_action(flush, true, true, false) == MSVDX_PANIC_HOLD);
    CHECK(poulsback_msvdx_hw_panic_action(flush, false, false, false) == MSVDX_PANIC_HOLD);
    /* After an MMU fault ended the job: the DMA wait resets;
     * a job active or no ended job is still HOLD. */
    CHECK(poulsback_msvdx_hw_panic_action(dma, false, true, true) == MSVDX_PANIC_RESET);
    CHECK(poulsback_msvdx_hw_panic_action(dma, true, true, true) == MSVDX_PANIC_HOLD);
    CHECK(poulsback_msvdx_hw_panic_action(dma, false, false, true) == MSVDX_PANIC_HOLD);
}

/* A Lincroft reload: with the VDC owned and the display (PM_SSS) and decoder
 * (APM_STS) islands both on, it sets the clock-gating override bits in VDC
 * +0x2064 once, keeping the others; with either island off or unreadable, or
 * the VDC not owned, it writes nothing there. Returns the VDC writes made. */
static unsigned lincroft_gating(bool owned, u32 pm_sss, u32 apm_sts, u32 before)
{
    static int vdc;
    struct poulsback_msvdx_hw hw;
    unsigned w;

    mock_dev_priv = (struct drm_psb_private){
        .ops = &mock_oaktrail_ops, .vdc_reg = &vdc, .ospm_base = 0x400, .apm_base = 0x800};
    map(&hw);
    mock_pm_sss = pm_sss;
    mock_apm_sts = apm_sts;
    mock_vdc_clockgating = before;
    w = mock_vdc_writes;
    CHECK(poulsback_msvdx_hw_reload_fw(&drm, &hw, owned) == 0 && hw.fw_ready);
    w = mock_vdc_writes - w;
    CHECK(mock_vdc_clockgating == (w ? before | MSVDX_VDC_CLOCKGATING_DISABLE : before));
    unload_clean(&hw);
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
    return w;
}

static void test_lincroft_clock_gating(void)
{
    CHECK(lincroft_gating(true, 0, 0, 0x00f00000U) == 1);
    CHECK(lincroft_gating(true, 0, 0, MSVDX_VDC_CLOCKGATING_DISABLE) == 0);
    CHECK(lincroft_gating(false, 0, 0, 0) == 0);
    CHECK(lincroft_gating(true, 0x4U, 0, 0) == 0); /* display island off */
    CHECK(lincroft_gating(true, 0, 0x8U, 0) == 0); /* decoder island off */
    CHECK(lincroft_gating(true, U32_MAX, 0, 0) == 0);
    CHECK(lincroft_gating(true, 0, U32_MAX, 0) == 0);
}

/* Between messages only Poulsbo drops the clocks. A message's kick is a posted write:
 * the later chips read a register back after it, Poulsbo does not. */
static void test_message_clocks(const struct psb_ops *ops, bool poulsbo)
{
    const u32 idle = poulsbo ? MSVDX_CLK_MINIMAL : MSVDX_CLK_ALL;
    const u8 msg[MSVDX_RENDER_BYTES] = {MSVDX_RENDER_BYTES, MSVDX_RENDER_ID};
    struct poulsback_msvdx_hw hw;
    static int vdc;

    mock_dev_priv = (struct drm_psb_private){.ops = ops, .vdc_reg = poulsbo ? NULL : &vdc};
    map(&hw);
    reload(&hw);
    CHECK(REG(MSVDX_MAN_CLK_ENABLE) == idle);
    status_reads = 7;
    CHECK(poulsback_msvdx_hw_send_msg(&hw, msg, sizeof(msg)) == 0);
    CHECK(log_[writes - 1U].offset == MSVDX_MTX_KICKI && status_reads == !poulsbo);
    CHECK(REG(MSVDX_MAN_CLK_ENABLE) == MSVDX_CLK_ALL);
    REG(MSVDX_COMMS_TO_MTX_RD) = REG(MSVDX_COMMS_TO_MTX_WRT);
    REG(MSVDX_COMMS_FW_STATUS) = MSVDX_FW_STATUS_HW_IDLE;
    poulsback_msvdx_hw_set_idle_clocks(&hw);
    CHECK(REG(MSVDX_MAN_CLK_ENABLE) == idle);
    unload_clean(&hw);
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
}

/* HW-TNC-011: Tunnel Creek has Oak Trail's window without its 1280 stride and without power ports.
 * Cedarview has the window too. Its power call only looks at a port and is tested in
 * test_cedarview.c; the ops here leave it out.
 * GATE, the bits that open the gate: all of them read back on that chip, and none is reported missing.
 * The clock gating is off before the unit's first register write, whoever holds the display's
 * power; the clocks stay on after the boot; a second load writes no gating word again. */
static void test_no_power_call(const struct psb_ops *ops, u32 gate)
{
    static int vdc;
    struct poulsback_msvdx_hw hw;
    unsigned w = mock_vdc_writes, load;

    mock_dev_priv = (struct drm_psb_private){.ops = ops, .vdc_reg = &vdc};
    mock_vdc_clockgating = 0x00f00000U;
    mock_vdc_absent = 0x1ffffU & ~gate;
    mock_drm_warns = 0;
    map(&hw);
    CHECK(gating_at_first_write == (0x00f00000U | gate) && !mock_drm_warns);
    CHECK(hw.platform == ops->msvdx && hw.power_on);
    CHECK(hw.platform->mmio_base == 0x90000U && hw.platform->mmio_size == 0x10000U);
    CHECK(hw.platform->stride_mask == (POULSBACK_VIDEO_STRIDE_512 | POULSBACK_VIDEO_STRIDE_1024 |
                                       POULSBACK_VIDEO_STRIDE_2048 | POULSBACK_VIDEO_STRIDE_4096));
    for (load = 0; load < 2; load++) {
        CHECK(poulsback_msvdx_hw_reload_fw(&drm, &hw, false) == 0 && hw.fw_ready);
        CHECK(REG(MSVDX_MAN_CLK_ENABLE) == MSVDX_CLK_ALL);
        poulsback_msvdx_hw_set_idle_clocks(&hw);
        CHECK(REG(MSVDX_MAN_CLK_ENABLE) == MSVDX_CLK_ALL);
    }
    CHECK(mock_vdc_writes == w + 1 && !mock_drm_warns);
    unload_clean(&hw);
    /* A bit that does not stay is reported at each load, and the load goes on. */
    mock_vdc_clockgating = 0;
    mock_vdc_absent = 0x100;
    map(&hw);
    reload(&hw);
    CHECK(mock_drm_warns == 2 && mock_vdc_clockgating == (gate & ~0x100U));
    mock_vdc_absent = 0;
    unload_clean(&hw);
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
}

/* The fuse word is read before the unit's power and registers, only where the record names it. */
static void test_fuses(void)
{
    static const struct {
        const struct psb_ops *ops;
        u32 fuses;
        bool refused;
    } cases[] = {
        {&mock_poulsbo_ops, 3, false},      {&mock_oaktrail_ops, 3, false},
        {&mock_tunnel_creek_ops, 3, false}, {&mock_cedarview_ops, 0, false},
        {&mock_cedarview_ops, ~3U, false},  {&mock_cedarview_ops, 1, true},
        {&mock_cedarview_ops, 2, true},     {&mock_cedarview_ops, U32_MAX, true},
    };
    static int vdc;

    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        struct poulsback_msvdx_hw hw = {0};
        const unsigned ons = mock_power_ons;

        mock_dev_priv = (struct drm_psb_private){.ops = cases[i].ops, .vdc_reg = &vdc};
        mock_fuses = cases[i].fuses;
        mock_fuse_reads = 0;
        if (cases[i].refused) {
            writes = 0;
            mock_vdc_clockgating = 0;
            CHECK(poulsback_msvdx_hw_map(&drm, &hw) == -ENODEV);
            CHECK(!writes && !mock_vdc_clockgating && mock_power_ons == ons && !hw.regs);
            CHECK(strstr(mock_drm_line,
                         cases[i].fuses == 2 ? "standard definition" : "no video decoder") != NULL);
        } else {
            map(&hw);
            unload_clean(&hw);
        }
        CHECK(mock_fuse_reads == (cases[i].ops == &mock_cedarview_ops));
    }
    mock_fuses = 0;
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
}

/* The reset's accesses, reads included, from the load's first to the one that writes the directory
 * bank: the one write of the older chips, or Cedarview's pulse of the units before the core's bit. */
static unsigned expect_drain(struct access *e, unsigned n)
{
    e[n++] = (struct access){0x680 | TRACE_WRITE, 2};
    for (unsigned i = 0; i < 10; i++)
        e[n++] = (struct access){0x6D0, 0};
    return n;
}

/* Whatever the reset leaves in MMU_CONTROL0, the load clears. One of the low four bits or of the
 * bypass bits that stays refuses the load at that register's last read, before the RENDEC registers
 * and the image; with any other the load goes on, and the state check finds it later. */
static void test_mmu_control_stuck(const struct psb_ops *ops)
{
    static int vdc;
    struct poulsback_msvdx_hw hw;

    mock_dev_priv = (struct drm_psb_private){.ops = ops, .vdc_reg = &vdc};
    map(&hw);
    mmu_after_reset = 0x0F000000;
    reload(&hw);
    CHECK(!REG(MSVDX_MMU_CONTROL0));
    for (unsigned i = 0; i <= 32; i++) {
        const unsigned before = boots;
        const bool refused = i < 4 || (i >= 24 && i < 28) || i == 32;

        mmu_stuck = i < 32 ? 1U << i : 0x0F000000;
        hw.fw_ready = false;
        ram_writes = 0;
        if (!refused) {
            reload(&hw);
            CHECK(boots == before + 1 && REG(MSVDX_MMU_CONTROL0) == mmu_stuck);
            continue;
        }
        CHECK(poulsback_msvdx_hw_reload_fw(&drm, &hw, true) == -EIO && !hw.fw_ready && !hw.gone);
        CHECK(last_access == MSVDX_MMU_CONTROL0 && boots == before && !ram_writes);
    }
    mmu_stuck = mmu_after_reset = 0;
    reload(&hw);
    unload_clean(&hw);
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
}

static void test_reset_order(const struct psb_ops *ops, bool pulse)
{
    static int vdc;
    struct access e[128] = {{0x620 | TRACE_WRITE, 0x7F}};
    struct poulsback_msvdx_hw hw;
    unsigned n = 1, i;

    n = expect_drain(e, n);
    e[n++] = (struct access){0x000, 0};
    e[n++] = (struct access){0x000 | TRACE_WRITE, 2};
    e[n++] = (struct access){0x000, 0};
    e[n++] = (struct access){0x200 | TRACE_WRITE, 1};
    for (i = 0; i < 4; i++) {
        const u32 count = 0x504 + i * 0x20;

        e[n++] = (struct access){count, 0};
        e[n++] = (struct access){count | TRACE_WRITE, 0x80000};
        e[n++] = (struct access){count, 0};
        e[n++] = (struct access){count | TRACE_WRITE, 0};
        e[n++] = (struct access){(count + 8) | TRACE_WRITE, 0};
        e[n++] = (struct access){count, 0};
    }
    n = expect_drain(e, n);
    if (pulse) {
        e[n++] = (struct access){0x86C, 0};
        e[n++] = (struct access){0x86C | TRACE_WRITE, 0x09050000};
        e[n++] = (struct access){0x600 | TRACE_WRITE, 0xFFFFFEFF};
        e[n++] = (struct access){0x600, 0};
        e[n++] = (struct access){0x600 | TRACE_WRITE, 0};
        for (i = 0; i < 10; i++)
            e[n++] = (struct access){0x6D0, 0};
    }
    e[n++] = (struct access){0x600 | TRACE_WRITE, pulse ? 0x100 : 0x11110100};
    e[n++] = (struct access){0x600, 0};
    e[n++] = (struct access){0x6D0, 0};
    e[n++] = (struct access){0x610 | TRACE_WRITE, 0};
    e[n++] = (struct access){0x60C | TRACE_WRITE, U32_MAX};
    e[n++] = (struct access){0x60C, 0};
    if (pulse)
        e[n++] = (struct access){0x630, 0}; /* the model reads back what was written */
    e[n++] = (struct access){0x620 | TRACE_WRITE, 0x7F};
    e[n++] = (struct access){0x688 | TRACE_WRITE, 0};

    mock_dev_priv = (struct drm_psb_private){.ops = ops, .vdc_reg = &vdc};
    map(&hw);
    reload(&hw);
    accesses = 0;
    reload(&hw);
    for (i = 0; i < n; i++) {
        if (trace[i].offset == e[i].offset && trace[i].value == e[i].value)
            continue;
        fprintf(stderr, "reset access %u: 0x%x 0x%x, not 0x%x 0x%x\n", i, trace[i].offset,
                trace[i].value, e[i].offset, e[i].value);
        break;
    }
    CHECK(i == n);
    CHECK(REG(MSVDX_RENDEC_CONTROL1) == MSVDX_RENDEC_CONTROL1_INIT);
    unload_clean(&hw);
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
}

/* Under a reset by pulses, reads that do not end refuse it before the step they would meet: the DMA
 * channels' reset, the pulse, or, where they show only after it, the core's bit. */
static void test_reset_pulse_refused(void)
{
    static int vdc;
    static const struct {
        unsigned held;     /* reads left from the start */
        unsigned after;    /* or from the write of this offset on */
        bool stop, pulsed; /* what was reached */
    } cases[] = {{2, 0, false, false},
                 {0, MSVDX_MTX_SOFT_RESET, true, false},
                 {0, MSVDX_CONTROL, true, true}};

    for (unsigned c = 0; c < ARRAY_SIZE(cases); c++) {
        struct poulsback_msvdx_hw hw;
        bool stop = false, pulsed = false, core = false;
        unsigned i, w;

        mock_dev_priv = (struct drm_psb_private){.ops = &mock_cedarview_ops, .vdc_reg = &vdc};
        map(&hw);
        reload(&hw);
        hw.fw_ready = false;
        held_reads = cases[c].held;
        bias_after = cases[c].after;
        w = writes;
        CHECK(poulsback_msvdx_hw_reload_fw(&drm, &hw, true) == -EBUSY && !hw.fw_ready);
        for (i = w; i < writes; i++) {
            stop |= log_[i].offset == MSVDX_MTX_SOFT_RESET;
            pulsed |= log_[i].offset == MSVDX_CONTROL && log_[i].value == 0xFFFFFEFFU;
            core |= log_[i].offset == MSVDX_CONTROL && (log_[i].value & MSVDX_CONTROL_SOFT_RESET);
            CHECK(log_[i].offset != MSVDX_MMU_CONTROL0 || log_[i].value == MSVDX_MMU_CTRL0_PAUSE);
        }
        CHECK(stop == cases[c].stop && pulsed == cases[c].pulsed && !core);
        held_reads = bias_after = memreq_bias = 0;
        reload(&hw);
        unload_clean(&hw);
    }
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
}

/* A unit that is gone from any read of a load, a reload or an unload on: no write follows, none of
 * what is left (the unload's error path) touches it, and it is marked. A word of the RAM is told
 * apart by one read of the port's status. After the reset's clear of the interrupts, whose
 * read-back may be all ones, the core's ID tells on a record with reset_pulse, the next read on the
 * others; their drain waits as for any other count. */
static void test_unit_gone(const struct psb_ops *ops, unsigned bank_exp, bool pulse)
{
    const unsigned usual = model_bank_exp;
    static struct access was[ARRAY_SIZE(trace)];
    static u32 regs_were[ARRAY_SIZE(regs)];
    static int vdc;
    unsigned path, at, count, reads, bad;

    mock_dev_priv = (struct drm_psb_private){
        .ops = ops, .vdc_reg = &vdc, .ospm_base = 0x1000, .apm_base = 0x2000};
    model_bank_exp = bank_exp;
    for (path = 0; path < 4; path++) {
        struct poulsback_msvdx_hw clean;

        bad = count = reads = 0;
        if (path) {
            map(&clean);
            if (path > 1)
                reload(&clean);
            memcpy(regs_were, regs, sizeof(regs));
        }
        for (at = 0; !at || at <= count; at += at > 400 && at + 400 < count ? 97 : 1) {
            struct poulsback_msvdx_hw hw;
            bool read;
            int ret;

            dead_from = at;
            accesses = dead_reads = dead_writes = 0;
            if (path) {
                memcpy(regs, regs_were, sizeof(regs));
                hw = clean;
                ret = path == 3 ? poulsback_msvdx_hw_suspend(&drm, &hw)
                                : poulsback_msvdx_hw_reload_fw(&drm, &hw, true);
            } else {
                memset(&hw, 0, sizeof(hw));
                REG(MSVDX_CORE_ID) = 0x0303807fU;
                REG(MSVDX_CORE_REV) = 0x00010009U;
                ret = poulsback_msvdx_hw_map(&drm, &hw);
            }
            if (!at) {
                CHECK(!ret && !hw.gone);
                count = accesses;
                CHECK(count < ARRAY_SIZE(trace));
                memcpy(was, trace, count * sizeof(trace[0]));
            }
            read = at && !(was[at - 1U].offset & TRACE_WRITE);
            reads += read;
            if (read && dead_at == MSVDX_MMU_MEM_REQ && !pulse)
                dead_reads = 0;
            if (read && dead_at == MSVDX_INTERRUPT_CLEAR && !pulse)
                continue;
            if (read && !bad &&
                (!ret || dead_writes || dead_reads > 1U || (path && !hw.gone) ||
                 (dead_reads && dead_at != MSVDX_MTX_RAM_DATA &&
                  dead_at != MSVDX_INTERRUPT_CLEAR))) {
                fprintf(stderr, "path %u, gone at access %u (0x%x): %d, %u reads, %u writes\n",
                        path, at, dead_at, ret, dead_reads, dead_writes);
                bad++;
            }
            dead_from = 0;
            poulsback_msvdx_hw_unmap(&drm, &hw, true); /* as an unload in HOLD: nothing */
            if (path || !hw.regs)
                continue;
            hw_free_rendec(&hw);
            iounmap(hw.regs);
        }
        if (path) {
            hw_free_rendec(&clean);
            iounmap(clean.regs);
        }
        CHECK(!bad && reads);
    }
    model_bank_exp = usual;
    mock_dev_priv = (struct drm_psb_private){.ops = &mock_poulsbo_ops};
}

int main(void)
{
    test_unit_gone(&mock_poulsbo_ops, 10, false);
    test_unit_gone(&mock_oaktrail_ops, 10, false);
    test_unit_gone(&mock_tunnel_creek_ops, 10, false);
    test_unit_gone(&mock_cedarview_ops, 10, true);
    test_reset_order(&mock_poulsbo_ops, false);
    test_reset_order(&mock_oaktrail_ops, false);
    test_reset_order(&mock_tunnel_creek_ops, false);
    test_reset_order(&mock_cedarview_ops, true);
    test_mmu_control_stuck(&mock_poulsbo_ops);
    test_mmu_control_stuck(&mock_oaktrail_ops);
    test_mmu_control_stuck(&mock_tunnel_creek_ops);
    test_mmu_control_stuck(&mock_cedarview_ops);
    test_reset_pulse_refused();
    test_ram_size();
    test_fuses();
    for (unsigned i = 9; i <= 13; i++)
        test_upload(i);
    test_upload_faults();
    test_upload_ones();
    test_rings();
    test_message_clocks(&mock_poulsbo_ops, true);
    test_message_clocks(&mock_oaktrail_ops, false);
    test_message_clocks(&mock_tunnel_creek_ops, false);
    test_message_clocks(&mock_cedarview_ops, false);
    test_boot_then_unload();
    test_lost_register_caught();
    test_rendec_read_recovered();
    for (int i = 0; i < 4; i++)
        unread_case(i);
    for (int i = 0; i < 4; i++)
        unread_gone_case(i);
    test_reload_hold_wins();
    test_reload_admitted();
    test_reload_gone();
    test_read_pc();
    test_drain_ones(&mock_poulsbo_ops, false);
    test_drain_ones(&mock_oaktrail_ops, false);
    test_drain_ones(&mock_tunnel_creek_ops, false);
    test_drain_ones(&mock_cedarview_ops, true);
    test_reload_already_held();
    test_panic_action();
    test_reset_held_reads();
    test_reset_drains_before_stop(3, 3);
    test_reset_drains_before_stop(0, 10);
    test_reset_drains_end_at_bound();
    test_lincroft_clock_gating();
    test_no_power_call(&mock_tunnel_creek_ops, 0x101ff);
    test_no_power_call(&mock_cedarview_ops, 0x1ff);
    CHECK(mock_pages_live == 0);
    printf("msvdx-hw: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
