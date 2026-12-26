// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes Tunnel Creek's own display bodies (poulsback_tunnel_creek.c) and its table of hooks
 * against the registers of its two display functions: the FIFO setup by the pipes that run
 * (HW-TNC-007), the LVDS port word from the panel's sync polarities and depth (HW-TNC-006),
 * and which outputs the load makes. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "psb_intel_reg.h"
typedef uint32_t u32;
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define POULSBACK_ERRSITE(error) (error)
#define DRM_MODE_FLAG_PHSYNC (1U << 0)
#define DRM_MODE_FLAG_NHSYNC (1U << 1)
#define DRM_MODE_FLAG_PVSYNC (1U << 2)
#define DRM_MODE_FLAG_NVSYNC (1U << 3)

struct drm_display_mode {
    int clock;
    u32 flags;
};
struct drm_device {
    int unused;
};
struct drm_encoder {
    struct drm_device *dev;
};
struct drm_connector {
    struct drm_encoder *encoder;
    struct {
        unsigned int bpc;
    } display_info;
};
struct psb_intel_mode_device {
    struct drm_display_mode *panel_fixed_mode;
};
typedef struct {
    bool held;
} spinlock_t;
struct drm_psb_private {
    struct drm_device dev;
    struct psb_intel_mode_device mode_dev;
    spinlock_t poulsback_fifo_lock;
};
struct drm_crtc_helper_funcs {
    int unused;
};
/* The hooks that Tunnel Creek has: a further one in its table does not compile here. */
struct psb_ops {
    const char *name;
    int pipes, crtcs, lvds_mask, sdvo_mask, sgx_offset;
    int (*chip_setup)(struct drm_device *dev);
    void (*chip_teardown)(struct drm_device *dev);
    void (*init_pm)(struct drm_device *dev);
    int (*sgx_power)(struct drm_device *dev, bool on);
    const struct drm_crtc_helper_funcs *crtc_helper;
    int (*output_init)(struct drm_device *dev);
};
#define to_drm_psb_private(d) container_of(d, struct drm_psb_private, dev)

/* The graphics function's registers and the second display function's (aux), and what happened. */
enum { GFX, AUX };
enum { WRITE };
static u32 regs[2][0x72000 / 4];
static struct {
    int kind, function;
    u32 reg, value;
} events[64];
static unsigned int event_count;
static struct drm_psb_private owner;
#define REG(function, reg) regs[function][(reg) / 4]

static void event(int kind, int function, u32 reg, u32 value)
{
    assert(event_count < ARRAY_SIZE(events));
    events[event_count].kind = kind;
    events[event_count].function = function;
    events[event_count].reg = reg;
    events[event_count++].value = value;
}
/* The place of the write number NTH (from 0) of REG, or -1. */
static int written(int function, u32 reg, unsigned int nth)
{
    for (unsigned int i = 0; i < event_count; i++)
        if (events[i].kind == WRITE && events[i].function == function && events[i].reg == reg &&
            !nth--)
            return (int)i;
    return -1;
}
static u32 reg_read(int function, u32 reg)
{
    /* Both pipes are read under the FIFO's lock. */
    assert(reg != PIPEACONF || owner.poulsback_fifo_lock.held);
    return REG(function, reg);
}
static void reg_write(int function, u32 reg, u32 value)
{
    event(WRITE, function, reg, value);
    assert(reg != DSPARB || owner.poulsback_fifo_lock.held);
    REG(function, reg) = value;
}
#define REG_READ(reg) ((void)dev, reg_read(GFX, (reg)))
#define REG_WRITE(reg, value) ((void)dev, reg_write(GFX, (reg), (value)))

#define spin_lock_irqsave(lock, flags)                                                             \
    do {                                                                                           \
        assert(!(lock)->held);                                                                     \
        (lock)->held = true;                                                                       \
        (flags) = 1;                                                                               \
    } while (0)
#define spin_unlock_irqrestore(lock, flags)                                                        \
    do {                                                                                           \
        assert((lock)->held && (flags) == 1);                                                      \
        (lock)->held = false;                                                                      \
    } while (0)

/* The connectors, in the order the iterator gives them. */
struct drm_connector_list_iter {
    unsigned int next;
    bool open;
};
static struct drm_connector connectors[3];
static unsigned int connector_count, iterators;
static void drm_connector_list_iter_begin(struct drm_device *dev,
                                          struct drm_connector_list_iter *iter)
{
    assert(dev == &owner.dev);
    *iter = (struct drm_connector_list_iter){0, true};
    iterators++;
}
static struct drm_connector *drm_connector_list_iter_next(struct drm_connector_list_iter *iter)
{
    assert(iter->open);
    return iter->next < connector_count ? &connectors[iter->next++] : NULL;
}
static void drm_connector_list_iter_end(struct drm_connector_list_iter *iter)
{
    iter->open = false;
    iterators--;
}
#define drm_for_each_connector_iter(connector, iter)                                               \
    while (((connector) = drm_connector_list_iter_next(iter)))

static unsigned int lvds_inits;
static void oaktrail_lvds_init(struct drm_device *dev, struct psb_intel_mode_device *mode_dev)
{
    assert(dev == &owner.dev && mode_dev == &owner.mode_dev);
    lvds_inits++;
}
static int tnc_chip_setup(struct drm_device *dev)
{
    (void)dev;
    return 0;
}
static void psb_init_pm(struct drm_device *dev)
{
    (void)dev;
}
static int psb_chip_sgx_power(struct drm_device *dev, bool on)
{
    (void)dev;
    (void)on;
    return 0;
}
static const struct drm_crtc_helper_funcs oaktrail_helper_funcs;

#include "tunnel-creek.current.inc"

static void reset(void)
{
    memset(regs, 0, sizeof(regs));
    memset(&owner, 0, sizeof(owner));
    memset(connectors, 0, sizeof(connectors));
    connector_count = event_count = lvds_inits = 0;
}

/* HW-TNC-007: the whole FIFO to the one pipe that runs, an even split for two; the priority bits
 * beside the firmware's; every watermark word. DSPCHICKENBIT is not its business. */
static void fifo(void)
{
    static const struct {
        bool a, b;
        u32 split;
    } rows[] = {{true, false, 0x3fff}, {false, true, 0x3f80}, {true, true, 0x3232}};
    static const struct {
        u32 reg, value;
    } words[] = {{DSPFW1, 0x3f8f0404}, {DSPFW2, 0x04040f04}, {DSPFW3, 0},
                 {DSPFW4, 0x04040404}, {DSPFW5, 0x04040404}, {DSPFW6, 0x78}};

    for (unsigned int i = 0; i < ARRAY_SIZE(rows); i++) {
        reset();
        memset(regs, 0xff, sizeof(regs));
        REG(GFX, PIPEACONF) = rows[i].a ? PIPEACONF_ENABLE : 0;
        REG(GFX, PIPEBCONF) = rows[i].b ? PIPEACONF_ENABLE : 0;
        REG(GFX, 0x20f8) = 0x80000005U;
        tnc_fifo(&owner.dev);
        assert(REG(GFX, DSPARB) == rows[i].split && REG(GFX, 0x20f8) == 0x800003f5U);
        for (unsigned int w = 0; w < ARRAY_SIZE(words); w++)
            assert(REG(GFX, words[w].reg) == words[w].value);
        assert(event_count == 8 && REG(GFX, DSPCHICKENBIT) == 0xffffffffU);
        assert(!owner.poulsback_fifo_lock.held);
        for (unsigned int e = 0; e < event_count; e++)
            assert(events[e].function == GFX);
    }
}

/* HW-TNC-006: the unlock word goes out first. A scaled mode is on the panel's timings but keeps its
 * own flags: the port takes the panel's. The depth is that of the encoder's own connector. */
static void lvds_port(void)
{
    static struct drm_display_mode panel = {.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC};
    static const struct drm_display_mode scaled = {.flags =
                                                       DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_PVSYNC};
    struct drm_encoder encoder = {&owner.dev}, other = {&owner.dev};

    for (int with_panel = 0; with_panel < 2; with_panel++)
        for (unsigned int bpc = 6; bpc <= 8; bpc += 2) {
            u32 want = 0x81000300U | (with_panel ? 0x00200000U : 0x00100000U) |
                       (bpc == 8 ? 0xc0U : 0x02000000U);

            reset();
            owner.mode_dev.panel_fixed_mode = with_panel ? &panel : NULL;
            connector_count = 3;
            connectors[0].encoder = &other;
            connectors[1].encoder = &encoder;
            connectors[1].display_info.bpc = bpc;
            connectors[0].display_info.bpc = connectors[2].display_info.bpc = 14 - bpc;
            assert(tnc_lvds_prepare(&encoder, &scaled) == want && !iterators);
            assert(event_count == 1 && written(GFX, PP_CONTROL, 0) == 0);
            assert(events[0].value == 0xabcd0000U);
        }
}

static void hooks(void)
{
    assert(tnc_chip_ops.sgx_offset == 0x80000 && tnc_chip_ops.pipes == 2);
    assert(tnc_chip_ops.crtcs == 2 && tnc_chip_ops.lvds_mask == 1);
    assert(tnc_chip_ops.chip_setup == tnc_chip_setup && tnc_chip_ops.init_pm == psb_init_pm);
    assert(tnc_chip_ops.sgx_power == psb_chip_sgx_power);
    assert(tnc_chip_ops.crtc_helper == &oaktrail_helper_funcs);
    assert(!tnc_chip_ops.sdvo_mask && !tnc_chip_ops.chip_teardown);
}

static void outputs(void)
{
    reset();
    assert(!tnc_chip_ops.output_init(&owner.dev) && lvds_inits == 1 && !event_count);
}

int main(void)
{
    fifo();
    lvds_port();
    hooks();
    outputs();
    puts("tunnel-creek: PASS");
    return 0;
}
