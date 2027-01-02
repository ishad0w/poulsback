// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The microkernel's event task as the engine loads it (poulsback_mk_image.h), run word by word with
 * the driver's own packets (poulsback_mk_ring.h) on a model of one USE instance, the microkernel's
 * pages and the SGX's registers. The decoder below is apart from tools/usse_*.py and refuses every
 * bit it does not know. No timing, caches or second task: a store, a fence and a register access
 * take effect in the task's order. In place of a second task the model holds the SGX545's image to
 * its mutex: only the task that has it touches memory or a register. */
#include "../../kernel/engine/poulsback_mk_ring.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct image {
    unsigned core; /* 535 or 545, whose words these are */
    struct poulsback_mk_image image;
    /* before a raster */
    struct sgx535_engine121_action begin[2];
    unsigned begins;
};

#define EVENT_TASK 0x100U /* in the resident code; event.pds starts it there */
static const struct image images[] = {
    {.core = 535,
     .image = {.use = poulsback_mk_resident_use,
               .use_bytes = sizeof(poulsback_mk_resident_use),
               .events = POULSBACK_MK_PDS_ENABLE_BASE,
               .host = ENGINE_HOST_ENABLE_MK,
               .r3d_free = 0x00400000U},
     .begin = {{SGX535_ENGINE121_WRITE, REG_SOFT_RESET, SOFT_RESET_ISP_TSP, 0},
               {SGX535_ENGINE121_WRITE, REG_SOFT_RESET, 0, 0}},
     .begins = 2},
    {.core = 545,
     .image = {.use = poulsback_mk_sgx545_use,
               .use_bytes = sizeof(poulsback_mk_sgx545_use),
               .events = EV_DONE,
               .host = 0x0200700eU,
               .r3d_free = EV_DPM_3D_MEM_FREE}},
};

#define TEMPORARIES 24U   /* what event.pds asks for */
#define REGISTERS 0x1001U /* up to the 2D port */
#define WAIT_BUDGET 0x40000U
#define STEPS (12U * WAIT_BUDGET)
#define IR1_PIXEL_END 0x10U
#define IR1_KICK 0x100U
#define IR1_TA_FINISHED 0x200U
#define IR1_MEMORY_FREE 0x400000U
#define TASK_SLOT 2U /* of USE pipe 0, the running event task's */

static unsigned checks;

static struct machine {
    const struct image *image;
    struct poulsback_mk_ctrl_page ctrl;
    struct poulsback_mk_scratch_page scratch;
    struct poulsback_mk_quad actions[POULSBACK_MK_BUF_SLOTS][POULSBACK_MK_ACT_MAX];
    uint32_t reg[REGISTERS];
    struct write {
        uint32_t offset, value;
    } writes[64];
    unsigned count;
    /* OFFSET takes VALUE at its READS-th read from now. */
    struct {
        uint32_t offset, value;
        unsigned reads;
    } later;
    uint32_t behind;           /* events that come right behind the next read of EVENT_STATUS */
    uint32_t reads[REGISTERS]; /* in the running task */
    /* One task's state. */
    uint32_t r[TEMPORARIES], pa[2], arriving[TEMPORARIES];
    bool known[TEMPORARIES], loading[TEMPORARIES], p[2], p_known[2];
    enum { STORED_NOTHING, STORED, FENCE_ISSUED } stores;
    bool alone; /* no other task is between its lock and its release */
    uint32_t pc;
} m;

static void fail(const char *what, int line)
{
    fprintf(stderr, "mk image of SGX%u, line %d, instruction 0x%x: %s\n", m.image->core, line,
            (unsigned)m.pc, what);
    for (unsigned i = 0; i < m.count; i++)
        fprintf(stderr, "  write 0x%03x = 0x%08x\n", (unsigned)m.writes[i].offset,
                (unsigned)m.writes[i].value);
    exit(1);
}
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x))                                                                                  \
            fail(#x, __LINE__);                                                                    \
    } while (0)
#define KNOWN(x)                                                                                   \
    do {                                                                                           \
        if (!(x))                                                                                  \
            fail("not modelled: " #x, __LINE__);                                                   \
    } while (0)

/* ---- the task ------------------------------------------------------------------------------- */

static uint32_t bits(uint32_t word, unsigned high, unsigned low)
{
    return word >> low & ((2U << (high - low)) - 1U);
}

static uint32_t *memory(uint32_t va)
{
    const uint32_t action = va - POULSBACK_MK_ACT_BUF_VA;

    KNOWN(!(va & 3U));
    if (!m.alone)
        fail("memory without the mutex", __LINE__);
    if (va - POULSBACK_MK_CTRL_VA < sizeof(m.ctrl))
        return (uint32_t *)&m.ctrl + (va - POULSBACK_MK_CTRL_VA) / 4U;
    if (va - POULSBACK_MK_SCRATCH_VA < sizeof(m.scratch))
        return (uint32_t *)&m.scratch + (va - POULSBACK_MK_SCRATCH_VA) / 4U;
    if (action < sizeof(m.actions))
        return (uint32_t *)m.actions + action / 4U;
    fail("an address outside the microkernel's pages", __LINE__);
    return NULL;
}

static uint32_t temporary(uint32_t number)
{
    KNOWN(number < TEMPORARIES);
    if (m.loading[number] || !m.known[number])
        fail("a temporary is read before its value has arrived", __LINE__);
    return m.r[number];
}

static void set_temporary(uint32_t number, uint32_t value)
{
    KNOWN(number < TEMPORARIES);
    KNOWN(!m.loading[number]);
    m.r[number] = value;
    m.known[number] = true;
}

static void load(uint32_t number, uint32_t value)
{
    KNOWN(number < TEMPORARIES);
    m.arriving[number] = value;
    m.loading[number] = true;
}

/* A source operand: its bank, whether it is one of the extended banks, and its number. */
static uint32_t source(uint32_t bank, bool extended, uint32_t number)
{
    switch (bank | (uint32_t)extended << 2) {
    case 0:
        return temporary(number);
    case 2:
        KNOWN(number < 2U);
        return m.pa[number];
    case 3:
        /* the SGX545's tasks load none */
        KNOWN(m.image->core == 535U && number < POULSBACK_MK_SA_WORDS);
        return m.ctrl.sa_init[number];
    case 5:
        KNOWN(number == (0x40U | 22U)); /* g22 */
        return TASK_SLOT;
    case 6:
        return number;
    default:
        fail("a source bank that is not modelled", __LINE__);
        return 0;
    }
}
static uint32_t source1(uint32_t low, uint32_t high)
{
    return source(bits(low, 31, 30), high >> 17 & 1U, bits(low, 13, 7));
}
static uint32_t source2(uint32_t low, uint32_t high)
{
    return source(bits(low, 29, 28), high >> 16 & 1U, bits(low, 6, 0));
}

/* The predicate field: 0 always, 1 and 2 p0 and p1, 5 and 6 their opposites. */
static bool runs(uint32_t field)
{
    if (!field)
        return true;
    KNOWN(field == 1U || field == 2U || field == 5U || field == 6U);
    const uint32_t number = (field - 1U) & 3U;
    KNOWN(m.p_known[number]);
    return m.p[number] == (field < 5U);
}

static uint32_t register_read(uint32_t index)
{
    uint32_t value;

    KNOWN(index < REGISTERS);
    if (!m.alone)
        fail("a register is read without the mutex", __LINE__);
    m.reads[index]++;
    if (index * 4U == m.later.offset && m.later.reads && !--m.later.reads)
        m.reg[index] = m.later.value;
    value = m.reg[index];
    if (index == REG_EVENT_STATUS / 4U) {
        m.reg[index] |= m.behind;
        m.behind = 0;
    }
    return value;
}

static void register_write(uint32_t index, uint32_t value)
{
    const uint32_t offset = index * 4U;

    KNOWN(index < REGISTERS && m.count < sizeof(m.writes) / sizeof(m.writes[0]));
    if (!m.alone && offset != REG_EVENT_STATUS) /* the host's interrupt comes behind the release */
        fail("a register is written without the mutex", __LINE__);
    m.writes[m.count++] = (struct write){offset, value};
    if (offset == REG_HOST_CLEAR) {
        m.reg[REG_EVENT_STATUS / 4U] &= ~value;
    } else if (offset == REG_EVENT_STATUS) {
        if (m.stores != STORED_NOTHING)
            fail("the host is told before the task's stores are fenced", __LINE__);
        m.reg[index] |= value;
    } else {
        m.reg[index] = value;
    }
}

static void bitwise(uint32_t low, uint32_t high)
{
    const uint32_t op = high >> 27;
    uint32_t a, b;

    KNOWN(!(high & 0x00d8f007U) && high >> 21 & 1U);
    if (!runs(bits(high, 26, 24)))
        return;
    a = source1(low, high);
    b = source2(low, high);
    if (high >> 16 & 1U && bits(low, 29, 28) == 2U) {
        /* 16 bits in three parts, rotated to the left */
        const uint32_t turn = bits(high, 10, 6);
        b |= bits(low, 20, 14) << 7 | bits(high, 5, 4) << 14;
        b = turn ? b << turn | b >> (32U - turn) : b;
    } else {
        KNOWN(!bits(low, 20, 14) && !bits(high, 10, 4));
    }
    if (high >> 11 & 1U)
        b = ~b;
    KNOWN(!(high >> 3 & 1U) || op == 10U);
    set_temporary(bits(low, 27, 21), op == 10U   ? (high >> 3 & 1U ? a | b : a & b)
                                     : op == 11U ? a ^ b
                                     : op == 12U ? a << (b & 31U)
                                                 : a >> (b & 31U));
}

static void test(uint32_t low, uint32_t high)
{
    const uint32_t sign = bits(high, 11, 10), zero = bits(high, 9, 8), number = bits(high, 3, 2);
    uint32_t value, a, b;

    KNOWN((high & 0x00f4f070U) == 0x1000U && high >> 7 & 1U);
    KNOWN(bits(low, 19, 18) == 3U && bits(low, 17, 14) < 3U && number < 2U && sign < 2U &&
          zero < 3U);
    if (!runs(bits(high, 26, 24)))
        return;
    a = source1(low, high);
    b = source2(low, high);
    value = bits(low, 17, 14) == 0U ? a & b : bits(low, 17, 14) == 1U ? a | b : a ^ b;
    if (low >> 20 & 1U) {
        KNOWN(!(high & 0x80003U));
        set_temporary(bits(low, 27, 21), value);
    }
    m.p[number] = (!sign || value >> 31) && (!zero || (value == 0U) == (zero == 1U));
    m.p_known[number] = true;
}

/* d = the low half of a * the low half of b + c, all without a sign */
static void multiply_add(uint32_t low, uint32_t high)
{
    KNOWN((high & 0x07fcffffU) == 0x00000080U || (high & 0x07fcffffU) == 0x00020080U);
    set_temporary(bits(low, 27, 21),
                  (temporary(bits(low, 20, 14)) & 0xffffU) * (source1(low, high) & 0xffffU) +
                      source2(low, high));
}

static void access_memory(uint32_t low, uint32_t high)
{
    const uint32_t bypass = m.image->core == 535U ? 1U << 19 : 1U << 1;
    const bool stores = high >> 27 == 30U, one = high >> 21 & 1U;
    const uint32_t mode = bits(high, 9, 8), count = bits(high, 15, 12) + 1U;
    const uint32_t base = bits(low, 20, 14), offset = bits(low, 13, 7);
    uint32_t va = temporary(base);

    if (!(high & bypass))
        fail("a load or store through the data cache", __LINE__);
    /* absolute, words, an immediate offset, a temporary as the base, counter 0 */
    KNOWN((high & 0x07de0cffU & ~bypass) == 0x00020000U && !(high & (bypass ^ 0x00080002U)));
    KNOWN(bits(low, 31, 30) == 2U);
    if (stores) {
        KNOWN(one && count == 1U && !mode && !(high >> 16 & 1U) && !bits(low, 29, 28));
        /* the host may take the count at once and set r3d_events for the next raster */
        if (m.image->core == 545U && m.stores != STORED_NOTHING &&
            memory(va + offset * 4U) == &m.scratch.r3d_done_seq)
            fail("a raster is counted before the task's stores are fenced", __LINE__);
        *memory(va + offset * 4U) = temporary(bits(low, 6, 0));
        m.stores = STORED;
        return;
    }
    KNOWN(high >> 16 & 1U && bits(low, 29, 28) == 2U && !bits(low, 6, 0));
    if (mode == 2U) { /* from the base on, which goes past what was read */
        KNOWN(one ? count == 1U && offset == 1U : !offset);
        m.r[base] = va + count * 4U;
    } else {
        KNOWN(!mode && one && count == 1U);
        va += offset * 4U;
    }
    for (uint32_t i = 0; i < count; i++)
        load(bits(low, 27, 21) + i, *memory(va + i * 4U));
}

static void control(uint32_t low, uint32_t high)
{
    const bool immediate = high >> 16 & 1U;
    uint32_t index;

    switch (bits(high, 26, 24)) {
    case 0: /* idf drc0, st */
        KNOWN(!low && high == 0xf8200000U);
        if (m.stores == STORED)
            m.stores = FENCE_ISSUED;
        return;
    case 1: /* wdf drc0 */
        KNOWN(!low && high == 0xf9200000U);
        if (m.stores == FENCE_ISSUED)
            m.stores = STORED_NOTHING;
        for (uint32_t i = 0; i < TEMPORARIES; i++)
            if (m.loading[i]) {
                m.loading[i] = false;
                set_temporary(i, m.arriving[i]);
            }
        return;
    case 4: /* limm */
        KNOWN((high & 0x00fc0e0fU) == 0x00200000U && !bits(low, 31, 28));
        set_temporary(bits(low, 27, 21),
                      bits(low, 20, 0) | bits(high, 8, 4) << 21 | bits(high, 17, 12) << 26);
        return;
    case 5: /* lock #0, release #0 */
        KNOWN(m.image->core == 545U && !(low & ~1U) && high == 0xfd200000U);
        if (m.alone != low)
            fail(low ? "a release without the lock" : "a second lock: the task waits for ever",
                 __LINE__);
        for (uint32_t i = 0; i < TEMPORARIES; i++)
            KNOWN(!m.loading[i]);
        if (m.stores != STORED_NOTHING)
            fail("the mutex is given back before the task's stores are fenced", __LINE__);
        m.alone = !low;
        return;
    case 6: /* ldr, str */
        KNOWN(!(high & 0x00d4ffffU));
        index = source2(low, high) | (immediate ? bits(low, 20, 14) << 7 : 0U);
        KNOWN(!immediate || bits(low, 29, 28) == 2U);
        if (high >> 19 & 1U)
            register_write(index, source1(low, high));
        else
            load(bits(low, 27, 21), register_read(index));
        return;
    default:
        fail("a control instruction that is not modelled", __LINE__);
    }
}

/* One instruction; false behind the task's last. */
static bool step(void)
{
    const bool narrow = m.image->core == 535U;
    const uint32_t target = narrow ? 0xfffU : 0x3ffffU;
    uint32_t words[2], low, high;

    KNOWN(m.pc < (m.image->image.use_bytes - EVENT_TASK) / 8U);
    memcpy(words, m.image->image.use + EVENT_TASK + m.pc * 8U, sizeof(words));
    low = words[0];
    high = words[1];
    m.pc++;
    switch (high >> 27) {
    case 5: /* mov.wm1 */
        KNOWN((high & 0x07fdffffU) == 0x00011000U && (low & 0x3000007fU) == 0x20000000U);
        set_temporary(bits(low, 27, 21), source1(low, high));
        return true;
    case 9:
        test(low, high);
        return true;
    case 10:
    case 11:
    case 12:
    case 13:
        bitwise(low, high);
        return true;
    case 21:
        multiply_add(low, high);
        return true;
    case 29:
    case 30:
        access_memory(low, high);
        return true;
    case 31:
        break;
    default:
        fail("an instruction that is not modelled", __LINE__);
    }
    if (bits(high, 21, 20)) {
        KNOWN(bits(high, 21, 20) == 2U);
        control(low, high);
        return true;
    }
    if ((high & ~0x07000000U) == 0xf8000040U) { /* br, from itself */
        KNOWN(!(low & ~target));
        if (runs(bits(high, 26, 24)))
            m.pc = (m.pc - 1U + low) & target;
        return true;
    }
    KNOWN(!low && high == 0xf8040140U); /* nop.end */
    return false;
}

/* One event task with these inputs; the writes it made are m.writes. */
static void task(uint32_t ir1)
{
    uint32_t steps = 0;

    memset(m.known, 0, sizeof(m.known));
    memset(m.loading, 0, sizeof(m.loading));
    memset(m.p_known, 0, sizeof(m.p_known));
    m.stores = STORED_NOTHING;
    memset(m.reads, 0, sizeof(m.reads));
    m.count = 0;
    m.pa[0] = 0;
    m.pa[1] = ir1;
    m.pc = 0;
    m.alone = m.image->core == 535U; /* its event tasks run one after the other */
    if (m.image->core == 545U) {
        /* The one phase opens first and names no other: lo 0, hi fa440700; then an empty one. */
        static const unsigned char phase[16] = {0, 0, 0, 0, 0x00, 0x07, 0x44, 0xfa,
                                                0, 0, 0, 0, 0x40, 0x01, 0x00, 0xf8};
        CHECK(!memcmp(m.image->image.use + EVENT_TASK, phase, sizeof(phase)));
        m.pc = 2;
    }
    while (step())
        KNOWN(++steps < STEPS);
    CHECK(m.stores == STORED_NOTHING && m.alone == (m.image->core == 535U));
}

/* ---- the host and the hardware ---------------------------------------------------------------- */

static void start(const struct image *image)
{
    memset(&m, 0, sizeof(m));
    m.image = image;
    poulsback_mk_ctrl_init(&m.ctrl);
    m.reg[POULSBACK_MK_REG_EVENT_PDS_ENABLE / 4U] = image->image.events;
    m.reg[REG_USE0_DM_SLOT / 4U] = 0xaaaaaaaaU | 3U << 2U * TASK_SLOT;
    m.reg[REG_USE1_DM_SLOT / 4U] = 0xaaaaaaaaU;
    m.reg[REG_USE0_SERV_PIXEL / 4U] = m.reg[REG_USE1_SERV_PIXEL / 4U] = 0x10000U;
}

static void command(uint32_t opcode, uint32_t flags, uint32_t arg0, uint32_t arg1)
{
    m.ctrl.slots[m.ctrl.ring.write_idx++ & POULSBACK_MK_RING_MASK] =
        (struct poulsback_mk_slot){opcode, flags, arg0, arg1};
}

static void event(uint32_t status, uint32_t ir1)
{
    m.reg[REG_EVENT_STATUS / 4U] |= status;
    task(ir1);
    CHECK(!(m.reg[REG_EVENT_STATUS / 4U] & status)); /* acknowledged, by its owner */
}

static unsigned host_interrupts(void)
{
    unsigned n = 0;

    for (unsigned i = 0; i < m.count; i++)
        n += m.writes[i].offset == REG_EVENT_STATUS && m.writes[i].value == EV_SW_EVENT;
    m.reg[REG_EVENT_STATUS / 4U] &= ~EV_SW_EVENT; /* as the host's handler */
    return n;
}

#define NO_WRITE 0xffffffffU /* an offset: nothing is written here */
static void check_writes(const struct write *want, unsigned count, int line)
{
    unsigned n = 0;
    bool same = true;

    checks++;
    for (unsigned i = 0; i < count; i++) {
        if (want[i].offset == NO_WRITE)
            continue;
        same = same && n < m.count && !memcmp(&m.writes[n], &want[i], sizeof(*want));
        n++;
    }
    if (!same || m.count != n)
        fail("the registers written, in their order", line);
}
#define WROTE(...)                                                                                 \
    check_writes((const struct write[]){__VA_ARGS__},                                              \
                 sizeof((const struct write[]){__VA_ARGS__}) / sizeof(struct write), __LINE__)
#define INTERRUPT {REG_EVENT_STATUS, EV_SW_EVENT}
/* Registers of no meaning to the microkernel. */
#define REG_A 0x0600U
#define REG_B 0x0604U
#define REG_C 0x0608U
#define TA_KICK 0x0200U
#define RASTER_KICK 0x0428U

static struct poulsback_mk_packer packer(unsigned slot)
{
    struct poulsback_mk_packer p;

    poulsback_mk_packer_init(&p, m.actions[slot], POULSBACK_MK_ACT_MAX);
    return p;
}

/* A job's Phase 1 and, behind it, Phase 2 in SLOT, as the driver packs them. Returns the quads of
 * Phase 1 and leaves those of Phase 2 in *RASTER. */
static uint32_t pack_job(unsigned slot, uint32_t mark, uint32_t *raster)
{
    const struct sgx535_engine121_action ta[] = {{SGX535_ENGINE121_WRITE, REG_A, mark, 0},
                                                 {SGX535_ENGINE121_WRITE, TA_KICK, 1, 0}},
                                         kick = {SGX535_ENGINE121_WRITE, RASTER_KICK, 1, 0};
    struct poulsback_mk_packer p = packer(slot);
    uint32_t first;

    CHECK(!poulsback_mk_packer_ta_finish(&p, &m.image->image, ta, 2));
    first = p.count;
    CHECK(!poulsback_mk_packer_r3d_begin(&p, m.image->begin, m.image->begins, 0, NULL) &&
          !poulsback_mk_packer_r3d_finish(&p, &m.image->image, &kick, 1));
    *raster = p.count - first;
    return first;
}
#define EVENTS (m.image->image.events) /* EVENT_PDS_ENABLE between jobs */
#define PHASE_1(mark)                                                                              \
    {REG_A, mark}, {REG_USE_CACHE, 1},                                                             \
        {POULSBACK_MK_REG_EVENT_PDS_ENABLE, EVENTS | EV_TA_FINISHED}, {TA_KICK, 1}
#define BEGIN(i)                                                                                   \
    {m.image->begins > (i) ? m.image->begin[i].offset : NO_WRITE, m.image->begin[i].value}
#define PHASE_2                                                                                    \
    {REG_HOST_CLEAR, EV_TA_FINISHED}, {REG_TE_TPCCONTROL, TPC_FLUSH},                              \
        {REG_HOST_CLEAR, EV_TPC_FLUSH}, {REG_DPM_CONTEXT_ID, 0}, BEGIN(0), BEGIN(1),               \
        {RASTER_KICK, 1}, {POULSBACK_MK_REG_EVENT_PDS_ENABLE, EVENTS},                             \
    {                                                                                              \
        REG_HOST_ENABLE, m.image->image.host                                                       \
    }

/* The TA ends; the flush that Phase 2 asks for is over at its third look. */
static void ta_finished(uint32_t ir1)
{
    m.later.offset = REG_EVENT_STATUS;
    m.later.value = m.reg[REG_EVENT_STATUS / 4U] | EV_TPC_FLUSH;
    m.later.reads = 3;
    event(EV_TA_FINISHED, ir1);
    memset(&m.later, 0, sizeof(m.later));
}

static void raster_end(void)
{
    event(EV_DONE, IR1_PIXEL_END | IR1_MEMORY_FREE);
}
/* The SGX545's image acknowledges with one write what it found in EVENT_STATUS. */
#define BY_STATUS (m.image->core == 545U)
#define ENDS_TAKEN                                                                                 \
    {REG_HOST_CLEAR, BY_STATUS ? EV_DONE : EV_PIXELBE_END},                                        \
    {                                                                                              \
        BY_STATUS ? NO_WRITE : REG_HOST_CLEAR, EV_DPM_3D_MEM_FREE                                  \
    }

/* ---- the checks ------------------------------------------------------------------------------- */

static void test_packets(void)
{
    static const struct sgx535_engine121_action list[] = {
        {SGX535_ENGINE121_WRITE, REG_A, 0x11, 0}, /* a pair */
        {SGX535_ENGINE121_WRITE, REG_B, 0x80000022, 0},
        {SGX535_ENGINE121_WRITE, REG_C, 0x0f0, 0}, /* a single one */
        {SGX535_ENGINE121_READBACK, REG_C, 0, 0},
        {SGX535_ENGINE121_WAIT_SET, 0x0118, 0, 0x5},
        {SGX535_SPM_SET_BITS, REG_C, 0x00f, 0},
        {SGX535_SPM_CLEAR_BITS, REG_C, 0x0c0, 0},
        {SGX535_ENGINE121_WAIT_CLEAR, REG_C, 0, 0x0c0},
        {SGX535_ENGINE121_WRITE, REG_USE_CACHE, 1, 0},
        {SGX535_ENGINE121_READBACK, REG_USE_CACHE, 0, 0},
        {SGX535_ENGINE121_WRITE, REG_A, 0x33, 0},
    };
    struct poulsback_mk_packer p = packer(3);

    CHECK(!poulsback_mk_packer_append(&p, list, sizeof(list) / sizeof(list[0])) &&
          !poulsback_mk_packer_flush(&p));
    m.later.offset = 0x0118;
    m.later.value = 0xd;
    m.later.reads = 4;
    command(POULSBACK_MK_CMD_EXEC_ACTIONS, POULSBACK_MK_FLAG_IRQ | POULSBACK_MK_FLAG_SLOT(3), 7,
            p.count);
    task(IR1_KICK);
    WROTE({REG_A, 0x11}, {REG_B, 0x80000022}, {REG_C, 0x0f0}, {REG_C, 0x0ff}, {REG_C, 0x03f},
          {REG_USE_CACHE, 1}, {REG_A, 0x33}, INTERRUPT);
    CHECK(m.reads[0x0118 / 4] == 4 && m.reads[REG_USE_CACHE / 4U] == 1);
    CHECK(m.reads[REG_C / 4U] == 4); /* the plain read, two changes and a wait */
    CHECK(m.ctrl.ring.read_idx == 1 && m.scratch.completed_cmds == 1 && m.scratch.last_seq == 7);
    CHECK(m.scratch.ta3d_jobs == 1 && m.scratch.kicks_served == 1 && !m.scratch.act_abort);
}

static void test_ta_then_raster(void)
{
    uint32_t raster, ta = pack_job(1, 0x51, &raster);

    command(POULSBACK_MK_CMD_EXEC_TA3D, POULSBACK_MK_FLAG_SLOT(1), ta, raster);
    task(IR1_KICK);
    WROTE(PHASE_1(0x51));
    CHECK(m.ctrl.ring.read_idx == 1 && m.scratch.ta_pending_count == raster);
    ta_finished(IR1_TA_FINISHED);
    WROTE(PHASE_2);
    CHECK(m.scratch.ta3d_jobs == 1 && !m.scratch.ta_pending_count && m.scratch.ta_irqs == 1);
    CHECK(m.reg[POULSBACK_MK_REG_EVENT_PDS_ENABLE / 4U] == EVENTS);

    /* The host took the event back meanwhile, as at an out of memory: no raster, and the
     * acknowledge is the host's. */
    command(POULSBACK_MK_CMD_EXEC_TA3D, POULSBACK_MK_FLAG_SLOT(1), ta, raster);
    task(IR1_KICK);
    m.reg[POULSBACK_MK_REG_EVENT_PDS_ENABLE / 4U] = EVENTS;
    m.reg[REG_EVENT_STATUS / 4U] |= EV_TA_FINISHED;
    task(IR1_TA_FINISHED);
    CHECK(!m.count && m.scratch.ta3d_jobs == 1);
    /* The SGX545's task leaves an event that is not its own alone; the next TA replaces the rest. */
    CHECK(m.scratch.ta_pending_count == (BY_STATUS ? raster : 0) && !m.scratch.pipe_ta_ready);
}

static void test_raster_end(void)
{
    raster_end();
    WROTE(ENDS_TAKEN, INTERRUPT);
    CHECK(m.scratch.r3d_done_seq == 1 && !m.scratch.r3d_events);
    host_interrupts();
    for (unsigned free_first = 0; free_first < 2; free_first++) {
        const uint32_t status[2] = {EV_PIXELBE_END, EV_DPM_3D_MEM_FREE};
        const uint32_t ir1[2] = {IR1_PIXEL_END, IR1_MEMORY_FREE};

        event(status[free_first], ir1[free_first]);
        CHECK(m.count == 1 && m.scratch.r3d_done_seq == 1 + free_first);
        CHECK(m.scratch.r3d_events == (BY_STATUS ? status[free_first] : ir1[free_first]));
        event(status[!free_first], ir1[!free_first]);
        CHECK(m.count == 2 && host_interrupts() == 1);
        CHECK(m.scratch.r3d_done_seq == 2 + free_first && !m.scratch.r3d_events);
    }
    CHECK(m.scratch.r3d_irqs == 5 && m.scratch.last_ir1 == IR1_PIXEL_END);

    /* A raster that frees no page, as poulsback_mk_r3d_no_free() tells it. */
    m.scratch.r3d_events = m.image->image.r3d_free;
    event(EV_PIXELBE_END, IR1_PIXEL_END);
    CHECK(m.scratch.r3d_done_seq == 4 && !m.scratch.r3d_events && host_interrupts() == 1);
}

/* IR1 without the bit of the event that started the task, as the SGX545 was seen to give it
 * (0x67000000): the event stands in EVENT_STATUS. */
static void test_event_without_its_bit(void)
{
    const uint32_t bare = 0x67000000U;
    uint32_t raster, ta = pack_job(1, 0x53, &raster);

    for (unsigned lost = 1; lost < 16; lost++) {
        const uint32_t done = m.scratch.r3d_done_seq;

        command(POULSBACK_MK_CMD_EXEC_TA3D, POULSBACK_MK_FLAG_SLOT(1), ta, raster);
        task(lost & 1U ? bare : IR1_KICK);
        WROTE(PHASE_1(0x53));
        ta_finished(lost & 2U ? bare : IR1_TA_FINISHED);
        WROTE(PHASE_2);
        event(EV_PIXELBE_END, lost & 4U ? bare : IR1_PIXEL_END);
        CHECK(m.scratch.r3d_done_seq == done && !host_interrupts());
        event(EV_DPM_3D_MEM_FREE, lost & 8U ? bare : IR1_MEMORY_FREE);
        CHECK(m.scratch.r3d_done_seq == done + 1U && host_interrupts() == 1);
    }
}

/* Both ends stand when the first one's task looks: it takes both. The task of the second, late or
 * not, changes nothing, also once the host has set the word for the next raster. */
static void test_both_ends_in_one_task(void)
{
    static const uint32_t ir1[2] = {IR1_PIXEL_END, IR1_MEMORY_FREE};

    for (unsigned first = 0; first < 2; first++) {
        m.scratch.r3d_events = 0;
        event(EV_DONE, ir1[first]);
        WROTE({REG_HOST_CLEAR, EV_DONE}, INTERRUPT);
        CHECK(m.scratch.r3d_done_seq == first + 1U && host_interrupts() == 1);
        m.scratch.r3d_events = m.image->image.r3d_free;
        task(ir1[!first]);
        CHECK(!m.count && m.scratch.r3d_done_seq == first + 1U && m.scratch.r3d_irqs == first + 1U);
        CHECK(m.scratch.r3d_events == m.image->image.r3d_free);
    }
}

/* The second end comes right behind the look at EVENT_STATUS: it is not acknowledged and its own
 * task takes it. */
static void test_end_behind_the_look(void)
{
    m.reg[REG_EVENT_STATUS / 4U] = EV_PIXELBE_END;
    m.behind = EV_DPM_3D_MEM_FREE;
    task(IR1_PIXEL_END | IR1_MEMORY_FREE);
    WROTE({REG_HOST_CLEAR, EV_PIXELBE_END});
    CHECK(m.reg[REG_EVENT_STATUS / 4U] == EV_DPM_3D_MEM_FREE && !m.scratch.r3d_done_seq);
    task(IR1_MEMORY_FREE);
    WROTE({REG_HOST_CLEAR, EV_DPM_3D_MEM_FREE}, INTERRUPT);
    CHECK(m.scratch.r3d_done_seq == 1 && !(m.reg[REG_EVENT_STATUS / 4U] & EV_DONE));
}

/* During a split scene the host has the events (EVENT_PDS_ENABLE 0): a kicked task leaves them. */
static void test_events_of_the_host(void)
{
    m.reg[POULSBACK_MK_REG_EVENT_PDS_ENABLE / 4U] = 0;
    m.reg[REG_EVENT_STATUS / 4U] = EV_DONE | EV_TA_FINISHED;
    command(POULSBACK_MK_CMD_NOP, 0, 1, 0);
    task(IR1_KICK);
    CHECK(!m.count && m.ctrl.ring.read_idx == 1 && !m.scratch.r3d_irqs && !m.scratch.ta_irqs);
    CHECK(m.reg[REG_EVENT_STATUS / 4U] == (EV_DONE | EV_TA_FINISHED));
}

/* A TA beside the raster of the job before it ends first: its own raster waits for that one's end. */
static void test_ta_beside_raster(void)
{
    uint32_t raster, ta = pack_job(0, 0x52, &raster);

    memmove(m.actions[0], &m.actions[0][ta - 1U], (raster + 1U) * sizeof(m.actions[0][0]));
    command(POULSBACK_MK_CMD_ARM_NEXT_3D, 0, raster, 1);
    task(IR1_KICK);
    WROTE({POULSBACK_MK_REG_EVENT_PDS_ENABLE, EVENTS | EV_TA_FINISHED}, {TA_KICK, 1});
    event(EV_TA_FINISHED, IR1_TA_FINISHED);
    WROTE({REG_HOST_CLEAR, EV_TA_FINISHED});
    CHECK(m.scratch.pipe_ta_ready == 1 && m.scratch.ta_pending_count == raster);
    m.reg[REG_EVENT_STATUS / 4U] |= EV_TPC_FLUSH;
    raster_end();
    WROTE(ENDS_TAKEN, PHASE_2, INTERRUPT);
    CHECK(!m.scratch.pipe_ta_ready && !m.scratch.pipe_wait_r3d_seq && m.scratch.ta3d_jobs == 1);
}

static void test_abort(void)
{
    const struct sgx535_engine121_action list[] = {{SGX535_ENGINE121_WAIT_SET, 0x0118, 0, 1},
                                                   {SGX535_ENGINE121_WRITE, REG_A, 1, 0}};
    struct poulsback_mk_packer p = packer(0);
    struct poulsback_mk_scratch_page before;

    CHECK(!poulsback_mk_packer_append(&p, list, 2) && !poulsback_mk_packer_flush(&p));
    command(POULSBACK_MK_CMD_EXEC_ACTIONS, 0, 1, p.count);
    task(IR1_KICK);
    WROTE({POULSBACK_MK_REG_EVENT_PDS_ENABLE, 0}, INTERRUPT);
    CHECK(m.reads[0x0118 / 4] == WAIT_BUDGET + 1U);
    CHECK(m.scratch.act_abort == 0xdead0001U && !m.scratch.completed_cmds);
    CHECK(m.ctrl.ring.read_idx == 1); /* the host that waits for it goes on */

    before = m.scratch;
    before.kicks_served++;
    command(POULSBACK_MK_CMD_EXEC_ACTIONS, POULSBACK_MK_FLAG_IRQ, 2, p.count);
    task(IR1_KICK | IR1_TA_FINISHED | IR1_PIXEL_END | IR1_MEMORY_FREE);
    CHECK(!m.count && m.ctrl.ring.read_idx == 1);
    CHECK(!memcmp(&before, &m.scratch, sizeof(before)));
}

static void test_ring(void)
{
    /* The indices and the slots wrap, and one task takes all commands. */
    m.ctrl.ring.write_idx = m.ctrl.ring.read_idx = 0xfffffffeU;
    for (uint32_t i = 0; i < 4; i++)
        command(POULSBACK_MK_CMD_PING, i == 2 ? POULSBACK_MK_FLAG_IRQ : 0, i, 0x40 + i);
    task(IR1_KICK);
    WROTE(INTERRUPT);
    CHECK(m.ctrl.ring.read_idx == 2 && m.scratch.completed_cmds == 4 && m.scratch.last_seq == 3);
    CHECK(m.scratch.ping_out0 == 0x5a5a0003U && m.scratch.ping_out1 == 0x43);

    /* An opcode it does not know is counted and passed over. */
    command(99, 0, 5, 6);
    command(POULSBACK_MK_CMD_NOP, 0, 8, 0);
    task(IR1_KICK);
    CHECK(!m.count && m.scratch.unknown_cmds == 1 && m.scratch.completed_cmds == 5);
    CHECK(m.ctrl.ring.read_idx == 4 && m.scratch.last_seq == 8);

    /* Without the kick's input the ring stays as it is, on the SGX545 only behind another event. */
    command(POULSBACK_MK_CMD_NOP, 0, 9, 0);
    event(EV_PIXELBE_END, IR1_PIXEL_END);
    CHECK(m.count == 1 && m.ctrl.ring.read_idx == 4);
    task(0);
    CHECK(!m.count && m.ctrl.ring.read_idx == (BY_STATUS ? 5 : 4));
}

static uint32_t chain(uint32_t id, uint32_t generation, uint32_t completion)
{
    const uint32_t slot = id & POULSBACK_MK_BUF_MASK;
    const uint32_t flags = POULSBACK_MK_CHAIN_FLAGS(id, generation) | POULSBACK_MK_FLAG_SLOT(slot);
    uint32_t raster, ta = pack_job(slot, id, &raster);

    command(POULSBACK_MK_CMD_CHAIN_TA3D, flags, ta | raster << 16, completion);
    return flags;
}

static void test_chain_start(void)
{
    uint32_t first = chain(1, 0, 1), second = chain(2, 0, 2);

    task(IR1_KICK);
    CHECK(!m.count && m.ctrl.ring.read_idx == 2 && m.scratch.chain_q_tail == 2);
    raster_end();
    WROTE(ENDS_TAKEN, PHASE_1(1), INTERRUPT);
    CHECK(m.scratch.chain_result[1] == (first | POULSBACK_MK_CHAIN_STARTED));
    CHECK(m.scratch.r3d_done_seq == 1 && m.scratch.chain_q_head == 1 && !m.scratch.chain_result[2]);
    ta_finished(IR1_TA_FINISHED);
    WROTE(PHASE_2);
    host_interrupts();
    raster_end();
    CHECK(m.scratch.chain_result[2] == (second | POULSBACK_MK_CHAIN_STARTED));
    CHECK(m.scratch.chain_started == 2 && m.scratch.chain_q_head == 2 && host_interrupts() == 1);
}

/* A shader of another task still runs, or an event is the host's: the job and the one behind it go
 * back to the host, and nothing starts. */
static void test_chain_decline(bool busy)
{
    uint32_t first = chain(1, 0, 1), second = chain(2, 0, 2);

    task(IR1_KICK);
    if (busy)
        m.reg[REG_USE1_DM_SLOT / 4U] = 0xaaaaaaabU;
    else
        m.reg[POULSBACK_MK_REG_EVENT_PDS_ENABLE / 4U] = 0;
    raster_end();
    WROTE(ENDS_TAKEN, INTERRUPT);
    CHECK(m.scratch.chain_decl_busy == busy && m.scratch.chain_decl_state == !busy);
    CHECK(m.scratch.chain_result[1] == (first | POULSBACK_MK_CHAIN_DROPPED));
    CHECK(m.scratch.chain_result[2] == (second | POULSBACK_MK_CHAIN_DROPPED));
    CHECK(m.scratch.chain_dropped == 2 && !m.scratch.chain_started);
    CHECK(m.scratch.chain_q_head == m.scratch.chain_q_tail && m.scratch.r3d_done_seq == 1);
}

static void test_chain_cancel(void)
{
    uint32_t queued = chain(1, 0, 1), late;

    task(IR1_KICK);
    m.ctrl.chain_gen = 1;
    raster_end();
    WROTE(ENDS_TAKEN, INTERRUPT);
    CHECK(m.scratch.chain_result[1] == (queued | POULSBACK_MK_CHAIN_DROPPED));
    CHECK(m.scratch.chain_q_head == 1 && m.scratch.r3d_done_seq == 1);
    host_interrupts();
    late = chain(2, 0, 2);
    task(IR1_KICK);
    WROTE(INTERRUPT);
    CHECK(m.scratch.chain_result[2] == (late | POULSBACK_MK_CHAIN_DROPPED));
    CHECK(m.scratch.chain_decl_cancel == 2 && m.scratch.chain_q_tail == 1);
}

static void test_chain_busy(void)
{
    test_chain_decline(true);
}
static void test_chain_event_taken(void)
{
    test_chain_decline(false);
}

/* Commands for units that the core has not, or has elsewhere: counted and passed over. */
static void test_no_chain(void)
{
    command(POULSBACK_MK_CMD_TWOD_STREAM, POULSBACK_MK_FLAG_IRQ, 1, 1);
    command(POULSBACK_MK_CMD_HWR_SAMPLE, 0, 1, 0);
    (void)chain(1, 0, 1);
    task(IR1_KICK);
    WROTE(INTERRUPT);
    CHECK(m.scratch.unknown_cmds == 3 && m.ctrl.ring.read_idx == 3 && !m.scratch.completed_cmds);
    CHECK(!m.scratch.chain_q_tail && !m.scratch.twod_active);
}

int main(void)
{
    static const struct {
        void (*run)(void);
        enum { ANY, SGX535, SGX545 } images;
    } tests[] = {
        {test_packets, ANY},
        {test_ta_then_raster, ANY},
        {test_raster_end, ANY},
        {test_ta_beside_raster, ANY},
        {test_abort, ANY},
        {test_ring, ANY},
        {test_chain_start, SGX535},
        {test_chain_busy, SGX535},
        {test_chain_event_taken, SGX535},
        {test_chain_cancel, SGX535},
        {test_no_chain, SGX545},
        {test_event_without_its_bit, SGX545},
        {test_both_ends_in_one_task, SGX545},
        {test_end_behind_the_look, SGX545},
        {test_events_of_the_host, SGX545},
    };

    for (unsigned i = 0; i < sizeof(images) / sizeof(images[0]); i++)
        for (unsigned k = 0; k < sizeof(tests) / sizeof(tests[0]); k++) {
            if (tests[k].images == (images[i].core == 535U ? SGX545 : SGX535))
                continue;
            start(&images[i]);
            tests[k].run();
        }
    printf("poulsback mk image: %u checks\n", checks);
    return 0;
}
