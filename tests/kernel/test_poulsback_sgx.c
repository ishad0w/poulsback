// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX core outside a running engine (poulsback_sgx.c) over a register file, for each core's
 * profile: the exact order of the register writes and holds of each step, the empty directory's
 * life, which side acknowledges an event, and GPU_INFO. */
#include <stdio.h>
#include <string.h>

#include "../../kernel/engine/poulsback_sgx.c"
#include "poulsback_code_check.h"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "sgx check %u line %d: %s\n", checks, __LINE__, #x);                   \
        }                                                                                          \
    } while (0)

#define HOLD 0xffff0000U /* a hold in the record, its microseconds as the value */
struct step {
    u32 offset, value;
};
static u32 regs[0x1000 / sizeof(u32)];
static struct step steps[32];
static unsigned count, logs, refuse_page, allocated, locked, captured, routed;
static bool engine_takes;
static struct page directory;
static const struct psb_ops sgx535 = {&poulsback_sgx535}, sgx545 = {&poulsback_sgx545};
static struct drm_psb_private owner = {.sgx_reg = (u8 *)regs, .ops = &sgx535};
static struct drm_device *const dev = &owner.dev;

static void record(u32 offset, u32 value)
{
    if (count < sizeof(steps) / sizeof(steps[0]))
        steps[count] = (struct step){offset, value};
    count++;
}
/* What a reset sets in BIF_CTRL. */
static u32 reset_ctrl;
static u32 offset_of(const void *address)
{
    return (u32)((const u8 *)address - (const u8 *)regs);
}
u32 readl(const void *address)
{
    return regs[offset_of(address) / 4U];
}
void writel(u32 value, void *address)
{
    u32 offset = offset_of(address);

    record(offset, value);
    regs[offset / 4U] = value;
    if (offset == REG_BIF_CTRL && (value & BIF_CTRL_CLEAR_FAULT))
        regs[REG_BIF_INT_STAT / 4U] = 0;
    if (offset == REG_SOFT_RESET && value)
        regs[REG_BIF_CTRL / 4U] |= reset_ctrl;
}
void udelay(unsigned long us)
{
    record(HOLD, (u32)us);
}
void usleep_range(unsigned long min, unsigned long max)
{
    CHECK(max == 2U * min);
    record(HOLD, (u32)min);
}
struct page *alloc_page(unsigned gfp)
{
    CHECK(gfp == (GFP_KERNEL | __GFP_DMA32 | __GFP_ZERO));
    if (refuse_page)
        return NULL;
    allocated++;
    memset(&directory, 0, sizeof(directory));
    return &directory;
}
void __free_page(struct page *page)
{
    CHECK(page == &directory && allocated == 1 && !regs[REG_BIF_BASE0 / 4U]);
    allocated--;
}
uint64_t page_to_phys(struct page *page)
{
    CHECK(page == &directory);
    return 0x34567000U;
}
void clflush_cache_range(void *address, unsigned size)
{
    CHECK(address == directory.words && size == PAGE_SIZE);
    directory.flushed = true;
}
void sgx_log(struct drm_device *d, const char *format, ...)
{
    CHECK(d == dev && format);
    logs++;
}
unsigned long poulsback_engine_irq_lock(void)
{
    CHECK(!locked++);
    return 0x200UL;
}
void poulsback_engine_irq_unlock(unsigned long flags)
{
    CHECK(flags == 0x200UL && locked-- == 1);
}
bool poulsback_engine_irq_route_locked(struct drm_device *d, u32 first, u32 second)
{
    CHECK(d == dev && locked && first == EV_TWOD_COMPLETE && second == ENGINE_HOST_ENABLE2);
    routed++;
    return engine_takes;
}
void poulsback_engine_irq_capture_locked(struct drm_device *d, u32 first, u32 second)
{
    CHECK(d == dev && locked && first == EV_TWOD_COMPLETE && second == ENGINE_HOST_ENABLE2);
    captured++;
}

static void begin(void)
{
    memset(regs, 0, sizeof(regs));
    count = logs = 0;
}
#define EXPECT(...)                                                                                \
    do {                                                                                           \
        static const struct step want[] = {__VA_ARGS__};                                           \
        CHECK(count == sizeof(want) / sizeof(want[0]) && !memcmp(steps, want, sizeof(want)));      \
    } while (0)

static void test_clocks_and_identity(void)
{
    begin();
    poulsback_sgx_clocks(dev, true);
    EXPECT({0x0008U, 0}, {0x0000U, 0x00111111U});
    begin();
    poulsback_sgx_clocks(dev, false);
    EXPECT({0x0000U, 0x00111111U});
    begin();
    CHECK(!poulsback_sgx_known(dev));
    regs[0x010U / 4U] = 0x01130000U;
    CHECK(!poulsback_sgx_known(dev) && logs == 2); /* no revision matches a 0 */
    regs[0x014U / 4U] = 0x00010201U;
    CHECK(poulsback_sgx_known(dev) && !count && logs == 2);
    /* HW-TNC-003: a core of another revision names itself in the log. */
    regs[0x014U / 4U] = 0x00010205U;
    CHECK(!poulsback_sgx_known(dev) && !count && logs == 3);
}

/* GPU_INFO answers from the profile and the probe's reading, touches no register and refuses every nonzero input word. */
static void test_gpu_info(const struct psb_ops *ops, struct poulsback_gpu_info want)
{
    const struct poulsback_gpu_info query = {.abi = POULSBACK_GPU_INFO_ABI};
    struct poulsback_gpu_info info = query;

    owner.ops = ops;
    owner.sgx_revision = want.core_revision;
    begin();
    CHECK(!poulsback_gpu_info_ioctl(dev, &info, NULL) && !memcmp(&info, &want, sizeof(want)));
    for (unsigned i = 0; i < sizeof(info) / sizeof(__u32); i++) {
        struct poulsback_gpu_info bad = query, before;
        ((__u32 *)&bad)[i] ^= 0x80000000U;
        before = bad;
        CHECK(poulsback_gpu_info_ioctl(dev, &bad, NULL) == -EINVAL &&
              !memcmp(&bad, &before, sizeof(bad)));
    }
    CHECK(!count);
    owner.ops = &sgx535;
}

/* HW-BOOT-005: the BIF pauses before the soft reset; a pending fault is cleared while it is paused,
 * counted once; the BIF ends unpaused with no bypass. */
static void test_reset(void)
{
    begin();
    owner.bif_reset_fault_clears = 0;
    regs[REG_BIF_CTRL / 4U] = 0x0001ff20U;
    poulsback_sgx_reset(dev);
    EXPECT({0x0c78U, 0}, {0x0c7cU, 0}, {0x0c00U, 0x20U}, {0x0c00U, 0x22U}, {HOLD, 10},
           {0x0080U, 0x7fU}, {HOLD, 1000}, {0x0080U, 0}, {0x0c00U, 0x32U}, {HOLD, 1000},
           {0x0c00U, 0x20U}, {0x0c88U, 0xd0000000U});
    CHECK(!owner.bif_reset_fault_clears && !logs);
    begin();
    regs[REG_BIF_INT_STAT / 4U] = 0x10U;
    poulsback_sgx_reset(dev);
    EXPECT({0x0c78U, 0}, {0x0c7cU, 0}, {0x0c00U, 0}, {0x0c00U, 0x2U}, {HOLD, 10}, {0x0c00U, 0x12U},
           {HOLD, 10}, {0x0c00U, 0x2U}, {HOLD, 10}, {0x0080U, 0x7fU}, {HOLD, 1000}, {0x0080U, 0},
           {0x0c00U, 0x12U}, {HOLD, 1000}, {0x0c00U, 0}, {0x0c88U, 0xd0000000U});
    CHECK(owner.bif_reset_fault_clears == 1 && logs == 1);
}

static void test_context0(void)
{
    begin();
    refuse_page = 1;
    CHECK(poulsback_sgx_init(dev) == -ENOMEM && !owner.sgx_empty_pd);
    poulsback_sgx_fini(dev); /* nothing was installed */
    refuse_page = 0;
    CHECK(!poulsback_sgx_init(dev) && directory.flushed && !count);
    regs[REG_BIF_CTRL / 4U] = 0x20U;
    poulsback_sgx_bases(dev);
    EXPECT({0x0c84U, 0x34567000U}, {0x0c00U, 0x28U}, {0x0c00U, 0x20U}, {0x0ab8U, 0x20000000U},
           {0x0cacU, 0x30000000U});
    count = 0;
    poulsback_sgx_fini(dev);
    EXPECT({0x0c84U, 0}, {0x0c00U, 0x28U}, {0x0c00U, 0x20U});
    CHECK(!owner.sgx_empty_pd && !allocated);
}

static void test_events(void)
{
    begin();
    poulsback_sgx_events(dev, true);
    EXPECT({0x0110U, 0x10U}, {0x0130U, 0x08000000U});
    count = 0;
    poulsback_sgx_events(dev, false);
    EXPECT({0x0130U, 0});
    for (unsigned taken = 0; taken < 2; taken++) {
        begin();
        engine_takes = taken;
        captured = routed = 0;
        regs[REG_EVENT_STATUS / 4U] = EV_TWOD_COMPLETE;
        regs[REG_EVENT_STATUS2 / 4U] = ENGINE_HOST_ENABLE2;
        poulsback_sgx_service(dev);
        CHECK(routed == 1 && !locked && captured == !taken && logs == !taken);
        if (taken)
            CHECK(!count); /* the engine owns the acknowledge */
        else
            EXPECT({0x0134U, 0x08000000U}, {0x0114U, 0x10U});
    }
}

/* SGX545: its own identity, clock and reset words; no BIF pause, 2D base or host event, and a
 * pending fault, cleared by the same pulse after the reset, is not counted. */
static void test_sgx545(void)
{
    owner.ops = &sgx545;
    begin();
    poulsback_sgx_clocks(dev, false);
    EXPECT({0x0004U, 0x00aaaaaaU}, {0x0000U, 0x0000a6aaU});
    begin();
    CHECK(!poulsback_sgx_known(dev) && logs == 1);
    /* another revision is refused, as on the SGX535 */
    regs[0x01cU / 4U] = 0x01150000U;
    for (u32 revision = 0x0001000cU; revision < 0x00010010U; revision++) {
        logs = 0;
        regs[0x020U / 4U] = revision;
        CHECK(poulsback_sgx_known(dev) == (revision == 0x0001000dU) &&
              logs == (revision != 0x0001000dU) && owner.sgx_revision == revision);
    }
    regs[0x01cU / 4U] = 0x01130000U;
    CHECK(!poulsback_sgx_known(dev) && !count);
    begin();
    owner.bif_reset_fault_clears = 0;
    regs[REG_BIF_INT_STAT / 4U] = 0x10U;
    poulsback_sgx_reset(dev);
    EXPECT({0x0c78U, 0}, {0x0c7cU, 0}, {0x0c00U, 0}, {0x0080U, 0x3fU}, {HOLD, 1000}, {0x0080U, 0},
           {0x0c00U, 0x10U}, {HOLD, 1000}, {0x0c00U, 0});
    CHECK(!owner.bif_reset_fault_clears && !logs);
    /* The reset lets requesters skip the page tables: not one of them does afterwards. */
    begin();
    reset_ctrl = 0x8120U;
    poulsback_sgx_reset(dev);
    EXPECT({0x0c78U, 0}, {0x0c7cU, 0}, {0x0c00U, 0}, {0x0080U, 0x3fU}, {HOLD, 1000}, {0x0080U, 0},
           {0x0c00U, 0x30U}, {HOLD, 1000}, {0x0c00U, 0x20U});
    reset_ctrl = 0;
    begin();
    poulsback_sgx_events(dev, true);
    EXPECT({0x0110U, 0}, {0x0130U, 0});
    owner.ops = &sgx535;
}

int main(void)
{
    test_clocks_and_identity();
    test_reset();
    test_context0();
    test_events();
    test_sgx545();
    test_gpu_info(&sgx535, (struct poulsback_gpu_info){.abi = 1,
                                                       .caps = POULSBACK_GPU_CAP_ENGINE |
                                                               POULSBACK_GPU_CAP_2D,
                                                       .core_id = 0x01130000U,
                                                       .core_revision = 0x00010201U});
    test_gpu_info(&sgx545, (struct poulsback_gpu_info){.abi = 1,
                                                       .caps = POULSBACK_GPU_CAP_ENGINE,
                                                       .core_id = 0x01150000U,
                                                       .core_revision = 0x0001000dU});
    for (u32 w = 0; w < 4; w++)
        CHECK(poulsback_gpu_code_bank(&poulsback_sgx535, w, false) == 3 + 2 * w &&
              poulsback_gpu_code_bank(&poulsback_sgx535, w, true) == 4 + 2 * w &&
              poulsback_gpu_code_bank(&poulsback_sgx545, w, false) == 10 + w &&
              poulsback_gpu_code_bank(&poulsback_sgx545, w, true) == w);
    CHECK(poulsback_sgx535.layout == &poulsback_vm_sgx535 &&
          poulsback_sgx545.layout == &poulsback_vm_sgx545);
    CHECK(poulsback_sgx535.code == &poulsback_code_sgx535 &&
          poulsback_sgx545.code == &poulsback_code_sgx545);
    printf("sgx: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
