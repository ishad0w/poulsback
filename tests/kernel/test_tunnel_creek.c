// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes Tunnel Creek's own display bodies (poulsback_tunnel_creek.c) and its table of hooks
 * against the registers of its two display functions: the FIFO setup by the pipes that run
 * (HW-TNC-007), the LVDS port word from the panel's sync polarities and depth (HW-TNC-006),
 * which outputs the load makes, and pipe B's mode set and DPMS (HW-TNC-009): the PLL and the port
 * on the second function alone, the timings on both, nothing written before the PLL is locked. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psb_intel_reg.h"
typedef uint32_t u32;
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define POULSBACK_ERRSITE(error) (error)
#define PAGE_MASK (~4095UL)
#define _PSB_VSYNC_PIPEA_FLAG (1U << 7)
#define _MDFLD_PIPEB_EVENT_FLAG (1U << 4)
#define POULSBACK_OVERLAY_TUNNEL_CREEK 3
#define DRM_MODE_FLAG_PHSYNC (1U << 0)
#define DRM_MODE_FLAG_NHSYNC (1U << 1)
#define DRM_MODE_FLAG_PVSYNC (1U << 2)
#define DRM_MODE_FLAG_NVSYNC (1U << 3)

struct drm_display_mode {
    int clock;
    u32 flags;
    int crtc_hdisplay, crtc_hblank_start, crtc_hblank_end, crtc_hsync_start, crtc_hsync_end;
    int crtc_htotal, crtc_vdisplay, crtc_vblank_start, crtc_vblank_end, crtc_vsync_start;
    int crtc_vsync_end, crtc_vtotal;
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
    void *aux_pdev, *gmbus;
};
struct drm_crtc;
struct drm_framebuffer;
struct drm_crtc_helper_funcs {
    int (*mode_set_base)(struct drm_crtc *crtc, int x, int y, struct drm_framebuffer *old_fb);
};
/* The core's profile and the decoder's record, of which the chip's table takes the addresses alone. */
static const struct poulsback_gpu {
    int unused;
} poulsback_sgx535;
static const struct poulsback_msvdx_platform {
    int unused;
} poulsback_msvdx_tunnel_creek;
/* The hooks that Tunnel Creek has: a further one in its table does not compile here. */
struct psb_ops {
    const char *name;
    const struct poulsback_gpu *gpu;
    const struct poulsback_msvdx_platform *msvdx;
    int pipes, lvds_mask, sdvo_mask, sgx_offset;
    u32 vblank_irq[2], max_vblank_count, pgetbl_mask;
    int vblank_late;
    bool no_xrgb1555, plane_surf, lvds_center, center_timings, pfit_mode;
    int overlay;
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
enum { WRITE, SETTLE, BASE, LUT, VBLANK_WAIT, VBLANK_ON, VBLANK_OFF };
static u32 regs[2][0x72000 / 4];
static struct {
    int kind, function;
    u32 reg, value;
} events[200];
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
static int happened(int kind)
{
    for (unsigned int i = 0; i < event_count; i++)
        if (events[i].kind == kind)
            return (int)i;
    return -1;
}

/* Pipe B's PLL: a new word leaves the last mode's lock bit standing until the posted write has
 * settled; then the lock takes lock_after status reads (negative: it never comes). */
static bool pll_posted, pll_settled;
static int lock_after, lock_reads;
/* Status reads until pipe B follows its enable, on the graphics function alone; stuck: never. */
static unsigned int pipe_steps;
static bool pipe_stuck;
/* The SDVO link stays unset, whatever is written. */
static bool link_stuck;
static u32 reg_read(int function, u32 reg)
{
    /* Both pipes are read under the FIFO's lock. */
    assert(reg != PIPEACONF || owner.poulsback_fifo_lock.held);
    if (function == AUX && reg == DPLL_B)
        pll_posted = true;
    if (reg == DPLL_TEST) {
        assert(function == AUX && pll_settled);
        return lock_after >= 0 && lock_reads++ >= lock_after ? 1U << 16 : 0;
    }
    if (function == GFX && reg == PIPEBCONF && pipe_steps && !--pipe_steps) {
        REG(GFX, PIPEBCONF) &= ~(u32)PIPECONF_ACTIVE;
        if (REG(GFX, PIPEBCONF) & PIPEACONF_ENABLE)
            REG(GFX, PIPEBCONF) |= PIPECONF_ACTIVE;
    }
    return REG(function, reg);
}
static void reg_write(int function, u32 reg, u32 value)
{
    event(WRITE, function, reg, value);
    assert(reg != DSPARB || owner.poulsback_fifo_lock.held);
    if (reg == DPLL_B || reg == FPB0) {
        assert(function == AUX);
        pll_posted = pll_settled = false;
        lock_reads = 0;
    }
    if (function == GFX && reg == PIPEBCONF) {
        pipe_steps = pipe_stuck ? 0 : 3;
        value = (value & ~(u32)PIPECONF_ACTIVE) | (REG(GFX, PIPEBCONF) & PIPECONF_ACTIVE);
    }
    if (function == AUX && reg == 0x7000 && link_stuck)
        value = 0x60;
    REG(function, reg) = value;
}
#define REG_READ(reg) ((void)dev, reg_read(GFX, (reg)))
#define REG_WRITE(reg, value) ((void)dev, reg_write(GFX, (reg), (value)))
#define REG_READ_AUX(reg) ((void)dev, reg_read(AUX, (reg)))
#define REG_WRITE_AUX(reg, value) ((void)dev, reg_write(AUX, (reg), (value)))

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
static void tnc_chip_teardown(struct drm_device *dev)
{
    (void)dev;
}
static unsigned int warns, infos, errors, sdvo_inits;
static bool sdvo_starts;
#define drm_warn(dev, ...) ((void)(dev), warns++)
#define drm_info(dev, ...) ((void)(dev), infos++)
#define drm_err(dev, ...) ((void)(dev), errors++)
#define drm_dbg_kms(dev, ...) ((void)(dev))
static bool psb_intel_sdvo_init(struct drm_device *dev, int reg)
{
    assert(dev == &owner.dev && reg == SDVOB);
    sdvo_inits++;
    return sdvo_starts;
}

struct drm_framebuffer {
    int unused;
};
struct drm_crtc {
    struct drm_device *dev;
    const struct drm_crtc_helper_funcs *helper_private;
};
struct gma_crtc {
    struct drm_crtc base;
    struct drm_display_mode saved_mode, saved_adjusted_mode;
};
#define to_gma_crtc(c) container_of(c, struct gma_crtc, base)
#define drm_mode_copy(to, from) (*(to) = *(from))
struct gma_clock_t {
    int n, m, p1, p;
};

/* The search itself is oaktrail_crtc.c's (test_display_modeset.c runs it). */
static struct gma_clock_t divisors;
static int pll_target;
static void oaktrail_sdvo_pll(struct drm_crtc *crtc, int target, struct gma_clock_t *best)
{
    (void)crtc;
    pll_target = target;
    *best = divisors;
}
static bool power_refused;
static int power_refs;
static bool gma_power_begin(struct drm_device *dev, bool force)
{
    assert(dev == &owner.dev && force);
    power_refs += !power_refused;
    return !power_refused;
}
static void gma_power_end(struct drm_device *dev)
{
    assert(dev == &owner.dev);
    power_refs--;
}
static int fitter_pipe;
static int oaktrail_panel_fitter_pipe(struct drm_device *dev)
{
    assert(dev == &owner.dev);
    return fitter_pipe;
}
static void msleep(unsigned int ms)
{
    assert(ms == 1);
}
static void udelay(unsigned int us)
{
    assert(us >= 150 && pll_posted);
    pll_settled = true;
    event(SETTLE, AUX, DPLL_B, 0);
}
static bool plane_shown;
static bool gma_crtc_plane_shown(struct drm_crtc *crtc)
{
    (void)crtc;
    return plane_shown;
}
static void gma_crtc_load_lut(struct drm_crtc *crtc)
{
    (void)crtc;
    event(LUT, GFX, 0, 0);
}
static void gma_wait_for_vblank(struct drm_device *dev)
{
    assert(dev == &owner.dev);
    event(VBLANK_WAIT, GFX, 0, 0);
}
static void drm_crtc_vblank_on(struct drm_crtc *crtc)
{
    (void)crtc;
    event(VBLANK_ON, GFX, 0, 0);
}
static void drm_crtc_vblank_off(struct drm_crtc *crtc)
{
    (void)crtc;
    event(VBLANK_OFF, GFX, 0, 0);
}
#define DRM_MODE_DPMS_ON 0
#define DRM_MODE_DPMS_OFF 3

#include "tunnel-creek.current.inc"

static void reset(void)
{
    memset(regs, 0, sizeof(regs));
    memset(&owner, 0, sizeof(owner));
    memset(connectors, 0, sizeof(connectors));
    connector_count = event_count = lvds_inits = 0;
    pll_posted = pll_settled = power_refused = plane_shown = pipe_stuck = false;
    lock_after = lock_reads = fitter_pipe = 0;
    pipe_steps = warns = infos = errors = sdvo_inits = 0;
    sdvo_starts = true;
    link_stuck = false;
    REG(AUX, 0x7000) = 0x50;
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
    assert(tnc_chip_ops.lvds_mask == 1);
    assert(tnc_chip_ops.chip_setup == tnc_chip_setup && tnc_chip_ops.init_pm == psb_init_pm);
    assert(tnc_chip_ops.sgx_power == psb_chip_sgx_power);
    assert(tnc_chip_ops.crtc_helper == &oaktrail_helper_funcs);
    assert(tnc_chip_ops.sdvo_mask == 2 && tnc_chip_ops.chip_teardown == tnc_chip_teardown);
}

/* The LVDS always. The SDVO port only with the second function and its GMBUS, whether or not the
 * firmware has set up the link, but not with a link in any other state; each way to no HDMI but the GMBUS's, which the chip setup names, has
 * its line, and none writes a register. */
static void outputs(void)
{
    static const struct {
        bool aux, gmbus, starts;
        u32 link;
        unsigned int inits, warns, infos;
    } rows[] = {
        {true, true, true, 0x50, 1, 0, 0},  {true, true, false, 0x50, 1, 1, 0},
        {true, true, true, 0x60, 1, 0, 0},  {true, true, true, 0, 0, 1, 0},
        {true, true, true, 0x40, 0, 1, 0},  {true, true, true, 0xffffffffU, 0, 1, 0},
        {true, false, true, 0x50, 0, 0, 0}, {false, false, true, 0x50, 0, 1, 0},
    };

    for (unsigned int i = 0; i < ARRAY_SIZE(rows); i++) {
        reset();
        owner.aux_pdev = rows[i].aux ? &owner : NULL;
        owner.gmbus = rows[i].gmbus ? &owner : NULL;
        sdvo_starts = rows[i].starts;
        REG(AUX, 0x7000) = rows[i].link;
        assert(!tnc_chip_ops.output_init(&owner.dev) && lvds_inits == 1 && !event_count);
        assert(sdvo_inits == rows[i].inits && warns == rows[i].warns && infos == rows[i].infos);
    }
}

static int base_error;
static int set_base(struct drm_crtc *crtc, int x, int y, struct drm_framebuffer *old_fb)
{
    (void)crtc;
    assert(x == 3 && y == 4 && !old_fb);
    event(BASE, GFX, 0, 0);
    if (!base_error)
        REG(GFX, DSPBCNTR) = 0x18000000U;
    return base_error;
}
static const struct drm_crtc_helper_funcs crtc_funcs = {.mode_set_base = set_base};
static struct gma_crtc pipe_b = {.base = {&owner.dev, &crtc_funcs}};
/* 1920x1080 at 60 Hz with a smaller source, so that the source size and the timings differ. */
static struct drm_display_mode hd = {148500, 0,    1920, 1920, 2200, 2008, 2052,
                                     2200,   1080, 1080, 1125, 1084, 1089, 1125};
static struct drm_display_mode source = {.crtc_hdisplay = 1280, .crtc_vdisplay = 720};

static int set_mode(void)
{
    int ret = tnc_sdvo_mode_set(&pipe_b.base, &source, &hd, 3, 4, NULL);

    assert(!power_refs);
    return ret;
}

static void mode_set(void)
{
    static const struct {
        u32 reg, value;
    } timings[] = {
        {PIPEBSRC, 1279U << 16 | 719},  {HTOTAL_B, 2199U << 16 | 1919},
        {HBLANK_B, 2199U << 16 | 1919}, {HSYNC_B, 2051U << 16 | 2007},
        {VTOTAL_B, 1124U << 16 | 1079}, {VBLANK_B, 1124U << 16 | 1079},
        {VSYNC_B, 1088U << 16 | 1083},
    };
    int last;

    /* The firmware's divisors for 148.5 MHz; its low two bits stay; the lock comes late. */
    divisors = (struct gma_clock_t){.n = 6, .m = 93, .p1 = 1, .p = 10};
    reset();
    REG(AUX, DPLL_B) = 0xffffffffU;
    lock_after = 5;
    assert(!set_mode() && pll_target == 148500);
    assert(REG(AUX, FPB0) == 0x0020005bU && REG(AUX, DPLL_B) == 0xd0010003U);
    assert(!REG(GFX, FPB0) && !REG(GFX, DPLL_B) && !REG(AUX, DSPBCNTR));
    assert(REG(GFX, VGACNTRL) == VGA_DISP_DISABLE && written(GFX, PFIT_CONTROL, 0) < 0);
    /* The PLL off, its divisors, then its word twice; it settles before its lock is read. */
    last = written(AUX, DPLL_B, 2);
    assert(written(AUX, DPLL_B, 0) < written(AUX, FPB0, 0) &&
           written(AUX, FPB0, 0) < written(AUX, DPLL_B, 1) && written(AUX, DPLL_B, 3) < 0);
    assert(!(events[written(AUX, DPLL_B, 0)].value & DPLL_VCO_ENABLE));
    assert(events[written(AUX, DPLL_B, 1)].value == events[last].value);
    assert(last < happened(SETTLE));
    for (unsigned int i = 0; i < ARRAY_SIZE(timings); i++)
        for (int function = GFX; function <= AUX; function++) {
            assert(REG(function, timings[i].reg) == timings[i].value);
            assert(written(function, timings[i].reg, 0) > happened(SETTLE));
            assert(written(function, timings[i].reg, 0) < happened(BASE));
        }
    assert(REG(GFX, DSPBCNTR) == 0x59000000U && written(GFX, DSPBCNTR, 0) > happened(BASE));
    assert(pipe_b.saved_mode.crtc_hdisplay == 1280 && pipe_b.saved_adjusted_mode.clock == 148500);

    /* A slower clock runs the link at a multiple of it; a panel fitter on pipe B goes off. */
    reset();
    fitter_pipe = 1;
    REG(GFX, PFIT_CONTROL) = 0x80000000U;
    hd.clock = 65000;
    divisors.m = 81;
    assert(!set_mode() && pll_target == 130000 && REG(AUX, DPLL_B) == 0xd0010010U);
    assert(REG(AUX, FPB0) == 0x0020004fU && !REG(GFX, PFIT_CONTROL));

    /* A PLL that does not lock: an error, no timings, no plane. */
    reset();
    lock_after = -1;
    assert(set_mode() == -EIO && errors == 1 && happened(BASE) < 0);
    for (unsigned int i = 0; i < ARRAY_SIZE(timings); i++)
        assert(written(GFX, timings[i].reg, 0) < 0 && written(AUX, timings[i].reg, 0) < 0);
    assert(written(GFX, DSPBCNTR, 0) < 0);

    /* No divisors near the clock (0.46 %), or none at all: nothing is written. */
    static const struct gma_clock_t misses[] = {{6, 82, 1, 10}, {0, 0, 0, 0}};
    for (unsigned int i = 0; i < ARRAY_SIZE(misses); i++) {
        reset();
        divisors = misses[i];
        assert(set_mode() == -EINVAL && !event_count);
    }
    divisors = (struct gma_clock_t){.n = 6, .m = 81, .p1 = 1, .p = 10};
    reset();
    power_refused = true;
    assert(!set_mode() && !event_count);
    /* A framebuffer that cannot be shown: its error, and the plane's word as it was. */
    reset();
    base_error = -EINVAL;
    assert(set_mode() == -EINVAL && written(GFX, DSPBCNTR, 0) < 0);
    base_error = 0;
}

/* HW-TNC-014: the whole set-up, write for write. {0, 0} ends a table. */
struct link_write {
    u32 reg, value;
};
static const struct link_write link_begin[] = {{SDVOB, 0},     {0x6102c, 0},   {0x61170, 0},
                                               {0x6102c, 0xf}, {0x7000, 0x40}, {0, 0}};
static const struct link_write link_round[] = {{0x7000, 0x51},
                                               {0x7000, 0x50},
                                               {0x7014, 0x4800},
                                               {0x700c, 0xbb4ff},
                                               {0x61170, 0x20022160},
                                               {0x7010, 0x06000200},
                                               {0, 0}};
static const struct link_write link_pulse[] = {
    {0x700c, 0x08000}, {0x700c, 0x8b400}, {0x700c, 0x8b4ff}, {0, 0}};
static const struct link_write link_end[] = {
    {0x7000, 0x51},        {0x7000, 0x50},        {0x7010, 0x02000200},
    {0x7014, 0x4000},      {0x61170, 0x20022160}, {0x7010, 0x02000200},
    {0x7014, 0x0800},      {0x7014, 0x4800},      {0x7014, 0},
    {0x7000, 0x40},        {0x7000, 0x50},        {0x7014, 0x4000},
    {0x61170, 0x20022160}, {SDVOB, 0x60000080},   {0, 0}};

static bool link_register(u32 reg)
{
    return (reg >= 0x7000 && reg < 0x7100) || reg == 0x6102c || reg == 0x61170 || reg == SDVOB;
}
/* The writes of a table follow each other from the event AT on; the place after them. */
static unsigned int follow(unsigned int at, const struct link_write *writes)
{
    for (; writes->reg; writes++, at++) {
        assert(at < event_count && events[at].kind == WRITE && events[at].function == AUX);
        assert(events[at].reg == writes->reg && events[at].value == writes->value);
    }
    return at;
}
/* No write to the link or its port, on either function. */
static bool link_untouched(void)
{
    for (unsigned int i = 0; i < event_count; i++)
        if (events[i].kind == WRITE && link_register(events[i].reg))
            return false;
    return true;
}

/* A link that the firmware left unset is set up after the PLL's lock and before the timings, on the
 * second function alone. One that is set up, or in a state nobody has seen, or whose pipe still runs,
 * gets no write at all. One that does not take it: an error and no picture. */
static void link_setup(void)
{
    static const u32 running[] = {PIPECONF_ACTIVE, PIPEACONF_ENABLE};
    unsigned int at, first = 0;

    hd.clock = 148500;
    divisors = (struct gma_clock_t){.n = 6, .m = 93, .p1 = 1, .p = 10};
    reset();
    REG(AUX, 0x7000) = 0x60;
    /* The encoder's mode set comes first: its port word is back at the end, without its enable. */
    REG(AUX, SDVOB) = 0x60000080U | SDVO_ENABLE;
    assert(!set_mode() && infos == 1 && !errors);
    while (!(events[first].kind == WRITE && link_register(events[first].reg)))
        assert(++first < event_count);
    assert((int)first > happened(SETTLE));
    at = follow(first, link_begin);
    for (int round = 0; round < 2; round++) {
        at = follow(at, link_round);
        for (int pulse = 0; pulse < 6; pulse++)
            at = follow(at, link_pulse);
    }
    at = follow(at, link_end);
    assert(at - first == 67 && written(AUX, HTOTAL_B, 0) > (int)at - 1);
    for (; at < event_count; at++)
        assert(events[at].kind != WRITE || !link_register(events[at].reg));
    /* The next mode finds it. */
    event_count = 0;
    assert(!set_mode() && link_untouched() && happened(BASE) >= 0 && infos == 1);

    for (u32 strange = 0; strange <= 0x100; strange++) {
        if (strange == 0x50 || strange == 0x60)
            continue;
        reset();
        REG(AUX, 0x7000) = strange == 0x100 ? 0xffffffffU : strange;
        assert(set_mode() == -EIO && link_untouched() && errors == 1 && happened(BASE) < 0);
    }
    for (unsigned int i = 0; i < ARRAY_SIZE(running); i++) {
        reset();
        REG(AUX, 0x7000) = 0x60;
        REG(GFX, PIPEBCONF) = running[i];
        assert(set_mode() == -EBUSY && link_untouched() && happened(BASE) < 0);
    }
    reset();
    link_stuck = true;
    REG(AUX, 0x7000) = 0x60;
    assert(set_mode() == -EIO && happened(BASE) < 0 && written(AUX, HTOTAL_B, 0) < 0);
    assert(errors == 1 && !infos);
}

/* Pipe B on: the pipe on both functions, active, then the FIFO, the plane if it shows something
 * and, after the bit that makes it safe, the palette. */
static void pipe_on(void)
{
    for (int shown = 0; shown < 2; shown++) {
        reset();
        plane_shown = shown;
        REG(GFX, DSPBSURF) = 0x00123000U;
        REG(GFX, DSPCHICKENBIT) = 0x3;
        tnc_sdvo_dpms(&pipe_b.base, DRM_MODE_DPMS_ON);
        assert(REG(GFX, PIPEBCONF) == (PIPEACONF_ENABLE | PIPECONF_ACTIVE) && !errors);
        assert(REG(AUX, PIPEBCONF) == PIPEACONF_ENABLE);
        assert(REG(GFX, DSPARB) == 0x3f80 && written(GFX, DSPARB, 0) > written(AUX, PIPEBCONF, 0));
        assert(!!(REG(GFX, DSPBCNTR) & DISPLAY_PLANE_ENABLE) == shown);
        if (shown)
            assert(written(GFX, DSPBSURF, 0) > written(GFX, DSPBCNTR, 0) &&
                   REG(GFX, DSPBSURF) == 0x00123000U);
        assert(REG(GFX, DSPCHICKENBIT) == 0x43 && happened(LUT) > written(GFX, DSPCHICKENBIT, 0));
        assert(happened(VBLANK_ON) > happened(LUT));
        /* On again: the pipe is not touched. */
        event_count = 0;
        tnc_sdvo_dpms(&pipe_b.base, DRM_MODE_DPMS_ON);
        assert(written(GFX, PIPEBCONF, 0) < 0 && written(AUX, PIPEBCONF, 0) < 0);
        assert(written(GFX, DSPBCNTR, 0) < 0);
    }
}

/* Off: the plane and one vblank, then the pipe, on the second function last; the PLL keeps running. */
static void pipe_off(void)
{
    reset();
    REG(AUX, DPLL_B) = 0xd0010000U;
    REG(GFX, DSPBCNTR) = 0x59000000U | DISPLAY_PLANE_ENABLE;
    REG(GFX, PIPEBCONF) = PIPEACONF_ENABLE | PIPECONF_ACTIVE;
    REG(AUX, PIPEBCONF) = PIPEACONF_ENABLE;
    tnc_sdvo_dpms(&pipe_b.base, DRM_MODE_DPMS_OFF);
    assert(happened(VBLANK_OFF) == 0 && REG(GFX, DSPBCNTR) == 0x59000000U);
    assert(written(GFX, DSPBCNTR, 0) < written(GFX, DSPBSURF, 0));
    assert(written(GFX, DSPBSURF, 0) < happened(VBLANK_WAIT));
    assert(happened(VBLANK_WAIT) < written(GFX, PIPEBCONF, 0));
    assert(written(GFX, PIPEBCONF, 0) < written(AUX, PIPEBCONF, 0));
    assert(!REG(GFX, PIPEBCONF) && !REG(AUX, PIPEBCONF) && !errors);
    assert(REG(AUX, DPLL_B) == 0xd0010000U && written(GFX, DSPARB, 0) < 0);
    /* Off again: no plane, so no vblank to wait for on a pipe that stands still. */
    event_count = 0;
    tnc_sdvo_dpms(&pipe_b.base, DRM_MODE_DPMS_OFF);
    assert(happened(VBLANK_WAIT) < 0 && written(GFX, PIPEBCONF, 0) < 0);
}

/* A pipe B that never follows its enable: one error each way, and the sequence goes on to its end. */
static void pipe_stands(void)
{
    reset();
    pipe_stuck = true;
    tnc_sdvo_dpms(&pipe_b.base, DRM_MODE_DPMS_ON);
    assert(errors == 1 && REG(GFX, PIPEBCONF) == PIPEACONF_ENABLE && happened(VBLANK_ON) > 0);
    reset();
    pipe_stuck = true;
    REG(GFX, PIPEBCONF) = PIPEACONF_ENABLE | PIPECONF_ACTIVE;
    REG(AUX, PIPEBCONF) = PIPEACONF_ENABLE;
    tnc_sdvo_dpms(&pipe_b.base, DRM_MODE_DPMS_OFF);
    assert(errors == 1 && REG(GFX, PIPEBCONF) == PIPECONF_ACTIVE && !REG(AUX, PIPEBCONF));
}

int main(void)
{
    fifo();
    lvds_port();
    hooks();
    outputs();
    mode_set();
    link_setup();
    pipe_on();
    pipe_off();
    pipe_stands();
    puts("tunnel-creek: PASS");
    return 0;
}
