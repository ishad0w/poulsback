// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* tools/check-display-gtt.py executes callbacks extracted from the integration-patched Linux source. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "poulsback_display_vblank.h"
typedef uint32_t u32;
typedef int64_t ktime_t;
#define BIT(n) (1U << (n))
#define EBUSY 16
#define EINVAL 22
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define PIPEACONF 1
#define PIPEBCONF 2
#define PIPECCONF 3
#define PIPEAFRAMEHIGH 4
#define PIPEBFRAMEHIGH 5
#define PIPECFRAMEHIGH 6
#define PIPEAFRAMEPIXEL 7
#define PIPEBFRAMEPIXEL 8
#define PIPECFRAMEPIXEL 9
#define PSB_INT_MASK_R 10
#define PSB_INT_ENABLE_R 11
#define PIPEACONF_ENABLE 0x80000000U
#define PIPE_FRAME_HIGH_MASK 0xffffU
#define PIPE_FRAME_HIGH_SHIFT 0
#define PIPE_FRAME_LOW_MASK 0xff000000U
#define PIPE_FRAME_LOW_SHIFT 24
#define PIPE_PIXEL_MASK 0xffffffU
/* gma500's own bits (psb_intel_reg.h, psb_drv.h): the extracted code uses these names */
#define PIPE_VBLANK_INTERRUPT_ENABLE (1U << 17)
#define _MDFLD_PIPEB_EVENT_FLAG (1U << 4)
#define _PSB_VSYNC_PIPEA_FLAG (1U << 7)
#define _PSB_VSYNC_PIPEB_FLAG (1U << 5)
#define min(a, b) ((a) < (b) ? (a) : (b))
struct psb_offset {
    u32 htotal, vblank, hsync;
};
struct drm_device {
    void *dev;
    unsigned int num_crtcs;
};
struct drm_psb_private {
    struct drm_device dev;
    bool poulsback_sleeping;
    unsigned int irqmask_lock;
    u32 vdc_irq_mask, pipestat[3], poulsback_vblank_count[3], poulsback_vblank_disable_pending;
    struct psb_offset regmap[3];
};
struct drm_crtc {
    struct drm_device *dev;
    unsigned int index;
    int pipe;
};
struct drm_display_mode {
    int crtc_htotal, crtc_vtotal, crtc_vblank_start, crtc_vblank_end;
};
static struct drm_psb_private owner;
static u32 regs[64];
static unsigned int reads, writes, refs;
static bool seal_on_lock, reconcile, oaktrail, tunnel_creek;
#define IS_MRST(dev) ((void)(dev), oaktrail)
#define IS_TNC(dev) ((void)(dev), tunnel_creek)
static struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    assert(dev == &owner.dev);
    return &owner;
}
#define to_gma_crtc(crtc) (crtc)
static void lock(unsigned int *l)
{
    assert(!*l);
    if (seal_on_lock) {
        owner.poulsback_sleeping = true;
        seal_on_lock = false;
    }
    *l = 1;
}
static void unlock(unsigned int *l)
{
    assert(*l);
    *l = 0;
}
#define local_irq_save(f) ((f) = 0)
#define local_irq_restore(f) ((void)(f))
#define spin_lock_irqsave(l, f) ((f) = 0, lock(l))
#define spin_unlock_irqrestore(l, f) ((void)(f), unlock(l))
static bool gma_power_begin(struct drm_device *dev, bool force)
{
    assert(dev == &owner.dev && !force && !owner.irqmask_lock);
    refs++;
    return true;
}
static void gma_power_end(struct drm_device *dev)
{
    assert(dev == &owner.dev && refs && !owner.irqmask_lock);
    refs--;
}
static u32 read_reg(u32 reg)
{
    assert(owner.irqmask_lock && (!owner.poulsback_sleeping || reconcile));
    reads++;
    return regs[reg];
}
static void write_reg(u32 value, u32 reg)
{
    assert(owner.irqmask_lock && (!owner.poulsback_sleeping || reconcile));
    writes++;
    regs[reg] = value;
}
#define REG_READ(r) read_reg(r)
#define PSB_RVDC32(r) ((void)dev_priv, read_reg(r))
#define PSB_WVDC32(v, r) ((void)dev_priv, write_reg(v, r))
#define dev_err(...) ((void)0)
static u32 gma_pipeconf(unsigned int pipe)
{
    return PIPEACONF + pipe;
}
static u32 gma_pipestat(unsigned int pipe)
{
    return 20 + pipe;
}
static void gma_enable_pipestat(struct drm_psb_private *p, unsigned int pipe, u32 m)
{
    assert(p->irqmask_lock);
    p->pipestat[pipe] |= m;
    write_reg(p->pipestat[pipe], gma_pipestat(pipe));
}
static void gma_disable_pipestat(struct drm_psb_private *p, unsigned int pipe, u32 m)
{
    assert(p->irqmask_lock);
    p->pipestat[pipe] &= ~m;
    write_reg(p->pipestat[pipe], gma_pipestat(pipe));
}
static ktime_t ktime_get(void)
{
    assert(owner.irqmask_lock);
    return 1;
}
#include "sleep-vblank.current.inc"
int main(void)
{
    struct drm_crtc c = {.dev = &owner.dev, .index = 0, .pipe = 0};
    struct drm_display_mode mode = {100, 100, 90, 100};
    int v, h;
    unsigned int before;
    u32 count;
    owner.dev.num_crtcs = 2;
    owner.regmap[0] = (struct psb_offset){30, 31, 34};
    regs[PIPEACONF] = PIPEACONF_ENABLE;
    regs[PIPEAFRAMEHIGH] = 1;
    /* 1024x600 in 1200x624: the count goes on one line before the vblank starts. */
    regs[owner.regmap[0].htotal] = (1200 - 1) << 16 | (1024 - 1);
    regs[owner.regmap[0].vblank] = (624 - 1) << 16 | (600 - 1);
    regs[PIPEAFRAMEPIXEL] = 0x02000000 | (599 * 1200 - 1);
    count = gma_crtc_get_vblank_counter(&c);
    assert(count == 258 && !refs);
    regs[PIPEAFRAMEPIXEL]++;
    count = gma_crtc_get_vblank_counter(&c);
    assert(count == 259 && !refs);
    before = reads + writes;
    seal_on_lock = true;
    assert(gma_crtc_get_vblank_counter(&c) == count && reads + writes == before && !refs);
    assert(!psb_intel_crtc_get_scanout_position(&c, false, &v, &h, NULL, NULL, &mode) &&
           reads + writes == before);
    assert(gma_crtc_enable_vblank(&c) == -EBUSY && reads + writes == before);
    owner.vdc_irq_mask = _PSB_VSYNC_PIPEA_FLAG;
    owner.pipestat[0] = PIPE_VBLANK_INTERRUPT_ENABLE;
    regs[gma_pipestat(0)] = PIPE_VBLANK_INTERRUPT_ENABLE | 0x41;
    gma_crtc_disable_vblank(&c);
    assert(owner.poulsback_vblank_disable_pending == 1 && reads + writes == before);
    assert(!gma_irq_unseal(&owner.dev, false) && owner.poulsback_sleeping &&
           reads + writes == before);
    reconcile = true;
    assert(gma_irq_unseal(&owner.dev, true));
    reconcile = false;
    assert(!owner.poulsback_sleeping && !owner.poulsback_vblank_disable_pending &&
           !(owner.pipestat[0] & PIPE_VBLANK_INTERRUPT_ENABLE));
    assert(!(regs[gma_pipestat(0)] & PIPE_VBLANK_INTERRUPT_ENABLE) &&
           !(regs[gma_pipestat(0)] & 0xffff));
    assert(!(owner.vdc_irq_mask & _PSB_VSYNC_PIPEA_FLAG));
    assert(gma_crtc_enable_vblank(&c) == 0 && !refs);
    /* Pipe B counts by its own registers: 1280x720 in 1650x750, one pixel before its count goes on
     * and past the pixel where pipe A's does. */
    owner.regmap[1] = (struct psb_offset){32, 33, 35};
    regs[owner.regmap[1].htotal] = (1650 - 1) << 16 | (1280 - 1);
    regs[owner.regmap[1].vblank] = (750 - 1) << 16 | (720 - 1);
    regs[PIPEBFRAMEHIGH] = 2;
    regs[PIPEBFRAMEPIXEL] = 0x03000000 | (719 * 1650 - 1);
    /* Pipe B: IIR bit 5 on Poulsbo, bit 4 on Oak Trail (HW-GMA600-013). */
    c.index = c.pipe = 1;
    regs[PIPEBCONF] = PIPEACONF_ENABLE;
    assert(gma_crtc_get_vblank_counter(&c) == 515 && !refs);
    /* On every other chip the count goes on at the start of that line. */
    regs[owner.regmap[0].hsync] = regs[owner.regmap[1].hsync] = 1429U << 16 | (1390 - 1);
    regs[PIPEBFRAMEPIXEL]++;
    assert(gma_crtc_get_vblank_counter(&c) == 516 && !refs);
    /* HW-TNC-012: Tunnel Creek's pipe B waits for the vblank at the hsync start of that line, which
     * is still the frame before for both readers; its pipe A has no such place. */
    struct drm_display_mode hd = {1650, 750, 720, 750};
    tunnel_creek = true;
    regs[PIPEBFRAMEPIXEL] = 0x03000000 | (719 * 1650 + 1389);
    assert(gma_crtc_get_vblank_counter(&c) == 515);
    assert(psb_intel_crtc_get_scanout_position(&c, false, &v, &h, NULL, NULL, &hd) && v == 719);
    regs[PIPEBFRAMEPIXEL]++;
    assert(gma_crtc_get_vblank_counter(&c) == 516);
    assert(psb_intel_crtc_get_scanout_position(&c, false, &v, &h, NULL, NULL, &hd) && v < 0);
    struct drm_display_mode panel = {1200, 624, 600, 624};
    c.index = c.pipe = 0;
    assert(regs[PIPEAFRAMEPIXEL] == (0x02000000 | 599 * 1200));
    assert(gma_crtc_get_vblank_counter(&c) == 259 && !refs);
    assert(psb_intel_crtc_get_scanout_position(&c, false, &v, &h, NULL, NULL, &panel) && v < 0);
    tunnel_creek = false;
    assert(gma_crtc_get_vblank_counter(&c) == 259 && !refs);
    c.index = c.pipe = 1;
    for (int chip = 0; chip < 2; chip++) {
        oaktrail = chip;
        assert(gma_crtc_enable_vblank(&c) == 0);
        assert(owner.vdc_irq_mask == (_PSB_VSYNC_PIPEA_FLAG | (chip ? BIT(4) : BIT(5))));
        gma_crtc_disable_vblank(&c);
        assert(owner.vdc_irq_mask == _PSB_VSYNC_PIPEA_FLAG && !refs);
    }
    puts("sleep vblank callbacks: PASS");
    return 0;
}
