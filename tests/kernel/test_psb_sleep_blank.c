// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* tools/check-display-gtt.py compiles psb_sleep_blank, which stops the
 * pipes a power cut left lit, and the panel wait it uses, over a model of both
 * pipes, their planes and PLLs and the panel sequencer. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "psb_intel_reg.h"

typedef uint32_t u32;
#include "psb-offset.current.inc"

#define U32_MAX UINT32_MAX
#define POULSBACK_ERRSITE(error) (error)

struct device {
    int unused;
};
struct drm_device {
    struct device *dev;
};
struct drm_psb_private {
    struct drm_device dev;
    const struct psb_offset *regmap;
};

static const struct psb_offset psb_map[2] = {
    {.cntr = DSPACNTR, .conf = PIPEACONF, .dpll = DPLL_A, .base = DSPABASE},
    {.cntr = DSPBCNTR, .conf = PIPEBCONF, .dpll = DPLL_B, .base = DSPBBASE},
};
#include "cdv-regmap.current.inc" /* cdv_regmap */
static const struct psb_offset *regmap = psb_map;
static struct device gfx;
static struct drm_psb_private owner = {.dev = {.dev = &gfx}};
static unsigned int checks;
static struct {
    u32 conf[2], cntr[2], base[2], dpll[2], sdvo[2], vga, pp_control, pp_status;
    bool conf_stuck[2], panel_frozen, panel_gone;
    u32 order[32];
    unsigned int writes, vblanks, logs, errors, sleeps;
} model;

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        assert(expr);                                                                              \
        checks++;                                                                                  \
    } while (0)

static struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    return &owner;
}

static u32 reg_read(u32 reg)
{
    if (reg == SDVOB || reg == SDVOC)
        return model.sdvo[reg == SDVOC];
    if (reg == PP_CONTROL)
        return model.pp_control;
    if (reg == PP_STATUS)
        return model.panel_gone ? U32_MAX : model.pp_status;
    for (int pipe = 0; pipe < 2; pipe++) {
        if (reg == regmap[pipe].conf)
            return model.conf[pipe];
        /* HW-DISP-001: an off pipe's plane registers are never read. */
        if (reg == regmap[pipe].cntr || reg == regmap[pipe].base) {
            CHECK(model.conf[pipe] & PIPEACONF_ENABLE);
            return reg == regmap[pipe].cntr ? model.cntr[pipe] : model.base[pipe];
        }
        if (reg == regmap[pipe].dpll)
            return model.dpll[pipe];
    }
    CHECK(false);
    return U32_MAX;
}

static void reg_write(u32 reg, u32 value)
{
    CHECK(model.writes < sizeof(model.order) / sizeof(model.order[0]));
    model.order[model.writes++] = reg;
    if (reg == PP_CONTROL) {
        model.pp_control = value;
        if (!model.panel_frozen)
            model.pp_status = value & POWER_TARGET_ON ? PP_ON : 0;
        return;
    }
    if (reg == SDVOB || reg == SDVOC) {
        /* The port stops before anything that feeds it. */
        CHECK(!model.vblanks && !model.vga);
        model.sdvo[reg == SDVOC] = value;
        return;
    }
    if (reg == VGACNTRL) {
        model.vga = value;
        return;
    }
    for (int pipe = 0; pipe < 2; pipe++) {
        if (reg == regmap[pipe].cntr) {
            model.cntr[pipe] = value;
            return;
        }
        if (reg == regmap[pipe].base) {
            CHECK(value == model.base[pipe]);
            return;
        }
        if (reg == regmap[pipe].conf) {
            /* The plane is off and latched before its pipe stops. */
            CHECK(!(model.cntr[pipe] & DISPLAY_PLANE_ENABLE) && model.vblanks == 1);
            if (!model.conf_stuck[pipe])
                model.conf[pipe] = value;
            return;
        }
        if (reg == regmap[pipe].dpll) {
            CHECK(model.vblanks == 2);
            model.dpll[pipe] = value;
            return;
        }
    }
    CHECK(false);
}

static void gma_wait_for_vblank(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    model.vblanks++;
}

static void udelay(unsigned long us)
{
    CHECK(us == 150);
}

static void usleep_range(unsigned long min, unsigned long max)
{
    CHECK(min == 1000 && max == 2000 && model.panel_frozen);
    model.sleeps++;
}

#define REG_READ(reg) ((void)dev, reg_read(reg))
#define REG_WRITE(reg, value) ((void)dev, reg_write((reg), (value)))
#define drm_info(dev, ...) ((void)(dev), (void)sizeof(printf(__VA_ARGS__)), model.logs++)
#define dev_err(dev, ...) ((void)(dev), (void)sizeof(printf(__VA_ARGS__)), model.errors++)
#include "psb-blank.current.inc"

/* Both pipes' state as a console leaves it; bit n of lit is pipe n. */
static void reset(unsigned int lit, bool panel)
{
    memset(&model, 0, sizeof(model));
    for (unsigned int pipe = 0; pipe < 2; pipe++) {
        model.base[pipe] = 0x1000 * (pipe + 1);
        if (!(lit & (1U << pipe)))
            continue;
        model.conf[pipe] = PIPEACONF_ENABLE | 0x10;
        model.cntr[pipe] = DISPLAY_PLANE_ENABLE | 0x58000000;
        model.dpll[pipe] = DPLL_VCO_ENABLE | 0x20;
    }
    model.pp_control = panel ? POWER_TARGET_ON : 0;
    model.pp_status = panel ? PP_ON : 0;
}

/* An S3 wake: both pipes off. Two PIPECONF reads, nothing written or logged. */
static void nothing_lit(void)
{
    reset(0, true);
    CHECK(!psb_sleep_blank(&owner.dev));
    CHECK(!model.writes && !model.vblanks && !model.logs && (model.pp_status & PP_ON));
}

static void lit(unsigned int pipes, bool panel)
{
    unsigned int step = 0;

    reset(pipes, panel);
    CHECK(!psb_sleep_blank(&owner.dev));
    CHECK(model.logs == 1 && model.vblanks == 2 && !model.errors);
    if (panel)
        CHECK(model.order[step++] == PP_CONTROL && !(model.pp_status & PP_ON));
    CHECK(model.order[step++] == VGACNTRL && model.vga == VGA_DISP_DISABLE);
    for (unsigned int pipe = 0; pipe < 2; pipe++)
        if (pipes & (1U << pipe)) {
            CHECK(model.order[step++] == regmap[pipe].cntr);
            CHECK(model.order[step++] == regmap[pipe].base);
        }
    for (unsigned int pipe = 0; pipe < 2; pipe++)
        if (pipes & (1U << pipe))
            CHECK(model.order[step++] == regmap[pipe].conf && model.conf[pipe] == 0x10);
    for (unsigned int pipe = 0; pipe < 2; pipe++)
        if (pipes & (1U << pipe))
            CHECK(model.order[step++] == regmap[pipe].dpll && model.dpll[pipe] == 0x20);
    CHECK(step == model.writes);
    /* A second pass finds both pipes off. */
    CHECK(!psb_sleep_blank(&owner.dev) && step == model.writes);
}

/* A lit pipe without its plane or PLL: only what is on is written. */
static void pipe_alone(void)
{
    reset(1, false);
    model.cntr[0] = 0;
    model.dpll[0] = 0;
    CHECK(!psb_sleep_blank(&owner.dev));
    CHECK(model.writes == 2 && model.order[0] == VGACNTRL && model.order[1] == PIPEACONF);
}

/* A monitor on an SDVO port: both ports written twice, only the enable changed. */
static void sdvo(void)
{
    for (unsigned int port = 0; port < 2; port++) {
        static const u32 order[] = {SDVOB, SDVOC, SDVOB, SDVOC, VGACNTRL};

        reset(1, false);
        model.sdvo[port] = SDVO_ENABLE | 0x18;
        model.sdvo[!port] = 0x18;
        CHECK(!psb_sleep_blank(&owner.dev));
        CHECK(model.sdvo[0] == 0x18 && model.sdvo[1] == 0x18);
        CHECK(!memcmp(model.order, order, sizeof(order)));

        reset(1, false);
        model.sdvo[port] = U32_MAX;
        CHECK(psb_sleep_blank(&owner.dev) == -EIO && !model.writes);
    }
}

/* Scanout that cannot be proved stopped refuses the GTT restore after it. */
static void failures(void)
{
    reset(3, false);
    model.conf_stuck[1] = true;
    CHECK(psb_sleep_blank(&owner.dev) == -EIO && !(model.conf[0] & PIPEACONF_ENABLE));

    for (int pipe = 0; pipe < 2; pipe++) {
        reset(1U << !pipe, true);
        model.conf[pipe] = U32_MAX;
        CHECK(psb_sleep_blank(&owner.dev) == -EIO && !model.writes && !model.logs);
    }

    reset(1, true);
    model.pp_control = U32_MAX;
    CHECK(psb_sleep_blank(&owner.dev) == -EIO && !model.writes);

    /* The panel is still powered: its pipe is not stopped under it. */
    reset(2, true);
    model.panel_frozen = true;
    CHECK(psb_sleep_blank(&owner.dev) == -ETIMEDOUT && model.sleeps == 5000 && model.errors == 1);
    CHECK(model.writes == 1 && (model.conf[1] & PIPEACONF_ENABLE));

    reset(2, true);
    model.panel_gone = true;
    CHECK(psb_sleep_blank(&owner.dev) == -EIO && model.writes == 1);
}

int main(void)
{
    /* Cedarview's planes latch at their surface register, and its HDMI ports are Poulsbo's
     * SDVO ports. */
    assert(cdv_regmap[0].base == DSPASURF && cdv_regmap[1].base == DSPBSURF);
    for (unsigned int chip = 0; chip < 2; chip++) {
        owner.regmap = regmap = chip ? cdv_regmap : psb_map;
        nothing_lit();
        for (unsigned int pipes = 1; pipes < 4; pipes++) {
            lit(pipes, true);
            lit(pipes, false);
        }
        pipe_alone();
        sdvo();
        failures();
    }
    printf("psb sleep blank: %u checks, 0 failures\n", checks);
    return 0;
}
