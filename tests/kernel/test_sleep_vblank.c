// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* tools/check-display-gtt.py executes callbacks extracted from kernel/gma500. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "poulsback_display_vblank.h"
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef int64_t ktime_t;
#define BIT(n) (1U << (n))
#define EIO 5
#define EAGAIN 11
#define EBUSY 16
#define EINVAL 22
#define POULSBACK_ERRSITE(error) (error)
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define PIPEACONF 58 /* the scan line is 8 below each */
#define PIPEBCONF 59
#define PIPECCONF 60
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
/* What psb_flip_arm needs of DRM and the workqueue. */
struct list_head {
    int linked;
};
struct work_struct {
    void (*run)(struct work_struct *work);
};
struct drm_pending_vblank_event {
    struct {
        struct list_head link;
    } base;
    u64 sequence;
};
struct psb_flip_release {
    struct work_struct work;
    struct drm_device *dev;
};
struct poulsback_display_flips {
    struct {
        struct work_struct *release;
        u64 target;
    } pending[2];
};
struct psb_ops {
    u32 vblank_irq[2];
    u32 max_vblank_count;
    int vblank_late;
    bool scan_lines;
};
static const struct psb_ops chips[] = {
    {
#include "psb-vblank.current.inc"
    },
    {
#include "oaktrail-vblank.current.inc"
    },
    {
#include "tnc-vblank.current.inc"
    },
    {
#include "cdv-vblank.current.inc"
    },
};
struct drm_device {
    void *dev;
    unsigned int num_crtcs;
    int event_lock;
};
struct drm_psb_private {
    struct drm_device dev;
    const struct psb_ops *ops;
    bool poulsback_sleeping;
    unsigned int irqmask_lock;
    u32 vdc_irq_mask, pipestat[3], poulsback_vblank_count[3], poulsback_vblank_disable_pending;
    struct psb_offset regmap[3];
    struct poulsback_display_flips poulsback_display_flips;
    unsigned int poulsback_display_users;
    int poulsback_display_wq;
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
static u32 read_order[8];
static bool seal_on_lock, reconcile;
/* The scan of cedarview_flips, in ticks of half a microsecond: each register read takes one. */
enum { LINE_TICKS = 41, SCAN_LINES = 822, SCAN_VISIBLE = 800, SCAN_FIRST = 7 };
static bool scanning;
static u64 ticks;
static unsigned int step_tick; /* where in line 799 the count steps */
static void scan_registers(void);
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
    read_order[reads++ % 8] = reg;
    if (scanning) {
        ticks++;
        scan_registers();
    }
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
    return scanning ? (ktime_t)ticks : 1;
}
static void udelay(unsigned int us)
{
    assert(owner.irqmask_lock && owner.ops->scan_lines);
    ticks += 2 * us;
}
static void psb_flip_release_work(struct work_struct *work)
{
    (void)work;
}
#define INIT_WORK(w, f) ((w)->run = (f))
#define spin_lock_irq(l) (assert(!*(l)), *(l) = 1)
#define spin_unlock_irq(l) (assert(*(l)), *(l) = 0)
static void list_del(struct list_head *link)
{
    assert(link->linked);
    link->linked = 0;
}
static u64 drm_crtc_vblank_count(struct drm_crtc *crtc);
static u64 drm_crtc_accurate_vblank_count(struct drm_crtc *crtc);
static void drm_crtc_arm_vblank_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *e);
static void drm_crtc_send_vblank_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *e);
static void drm_crtc_vblank_put(struct drm_crtc *crtc);
static void queue_work(int wq, struct work_struct *work);
/* The display owner's retirement date (poulsback_display_psb_source.c), under its own admission. */
struct poulsback_display_window {
    struct drm_device *dev;
};
struct poulsback_display_owner {
    struct poulsback_display_window window;
    unsigned int pipe;
};
static bool admitted;
static int poulsback_display_enter(struct poulsback_display_window *w, int *idx)
{
    assert(w->dev == &owner.dev && !admitted);
    admitted = true;
    *idx = 7;
    return 0;
}
static int poulsback_display_exit(struct poulsback_display_window *w, int idx, int ret)
{
    assert(w->dev == &owner.dev && admitted && idx == 7);
    admitted = false;
    return ret;
}
static u32 REGISTER_READ(struct drm_device *dev, u32 reg)
{
    assert(dev == &owner.dev && admitted && reg < sizeof(regs) / sizeof(regs[0]));
    return regs[reg];
}
#include "sleep-vblank.current.inc"
/* A replaced image, against the scan: 822 lines, 800 of them visible, from two frames before the
 * count's wrap. The plane takes the new base when the blank starts. The count of the other chips
 * steps after the blank (HW-DISP-004), Cedarview's on the last visible line. */
static void retirement(int chip)
{
    enum { LINES = 822, VISIBLE = 800 };
    struct poulsback_display_owner o = {{&owner.dev}, 1};
    const u32 max = chips[chip].max_vblank_count;
    const int late = max == 0xffff ? LINES - (VISIBLE - 1) : 0;
    unsigned int early = 0;
    struct psb_pipe_position at;

    owner.ops = &chips[chip];
    regs[PIPEBCONF] = PIPEACONF_ENABLE;
    for (int store = 0; store < 3 * LINES; store++) {
        const int latch = (store + LINES - VISIBLE) / LINES * LINES + VISIBLE;
        u32 stored = 0;
        int now, ret = -EAGAIN;

        for (now = store; ret; now++) {
            const u32 frame = (max - 1 + (u32)((now + late) / LINES)) & max;

            assert(now < store + 3 * LINES);
            regs[PIPEBCONF - 8] = (u32)(now % LINES);
            regs[PIPEBFRAMEHIGH] = max == 0xffff ? frame : frame >> 8;
            regs[PIPEBFRAMEPIXEL] = max == 0xffff ? 14 : frame << 24 | 14;
            if (now == store) {
                admitted = true;
                assert(!psb_pipe_position(&owner.dev, 1, &at) && at.enabled);
                assert(at.frame == frame && at.pixel == 14);
                assert(at.scanline == (u32)(now % LINES));
                admitted = false;
                stored = at.frame;
            }
            ret = psb_owner_frames_after(&o, stored);
            assert(!ret || ret == -EAGAIN);
            early += ret && ((frame - stored) & max) == 1 && now < latch;
        }
        assert(now - 1 >= latch);
    }
    /* One step is too few: a store can fall after the latch, and Cedarview's count steps before it. */
    assert(early);
    regs[PIPEBCONF] = 0;
    assert(psb_owner_frames_after(&o, 0) == -EAGAIN);
}
/* Cedarview counts in 16 bits of the high register alone, from the start of the blank: each step is
 * one frame for DRM, past the wrap too, and neither the low register nor the pixel changes it. */
static void cedarview_count(struct drm_crtc *c)
{
    static const u32 frames[] = {7, 8, 0xfffe, 0xffff, 0, 1};
    const u32 max = chips[3].max_vblank_count;

    owner.ops = &chips[3];
    assert(max == 0xffff && c->pipe == 1);
    regs[PIPEBCONF] = PIPEACONF_ENABLE;
    for (unsigned int i = 0; i < sizeof(frames) / sizeof(frames[0]); i++) {
        regs[PIPEBFRAMEHIGH] = frames[i];
        for (u32 pixel = 0; pixel < 750 * 1650; pixel += 1649) {
            regs[PIPEBFRAMEPIXEL] = pixel;
            assert(gma_crtc_get_vblank_counter(c) == frames[i]);
        }
        if (i % 2)
            assert(((frames[i] - frames[i - 1]) & max) == 1);
    }
    assert(((frames[4] - frames[3]) & max) == 1 && !refs);
}
/* A flip on Cedarview against the running scan. The count steps at step_tick of line 799, and the
 * plane takes the new base when line 800 starts. */
static const struct drm_display_mode scan_mode = {1440, SCAN_LINES, SCAN_VISIBLE, SCAN_LINES};
static u64 drm_count, sent_at, released_at;
static int vblank_refs;
static void scan_registers(void)
{
    const u64 late = (u64)(SCAN_LINES - (SCAN_VISIBLE - 1)) * LINE_TICKS - step_tick;

    regs[PIPEBCONF - 8] = (u32)(ticks / LINE_TICKS % SCAN_LINES);
    regs[PIPEBFRAMEHIGH] = (u32)((ticks + late) / (SCAN_LINES * LINE_TICKS)) & 0xffff;
}
/* As drm_update_vblank_count takes a count and its time: again when the count moved meanwhile. The
 * time is that of the first line after the vblank, which count COUNT names as line 0 of frame
 * COUNT: a neighbour's is a frame off. */
static void take_count(struct drm_crtc *crtc)
{
    int v, h, tries = 3;
    ktime_t start, end;
    u32 count;

    do {
        count = gma_crtc_get_vblank_counter(crtc);
        assert(psb_intel_crtc_get_scanout_position(crtc, false, &v, &h, &start, &end, &scan_mode));
    } while (count != gma_crtc_get_vblank_counter(crtc) && --tries > 0);
    assert(end - start == 1 && end / LINE_TICKS - v == (s64)count * SCAN_LINES);
    drm_count = count;
}
static u64 drm_crtc_vblank_count(struct drm_crtc *crtc)
{
    (void)crtc;
    return drm_count;
}
static u64 drm_crtc_accurate_vblank_count(struct drm_crtc *crtc)
{
    take_count(crtc);
    return drm_count;
}
static void drm_crtc_arm_vblank_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *e)
{
    e->sequence = drm_crtc_accurate_vblank_count(crtc) + 1;
    e->base.link.linked = 1;
}
static void drm_crtc_send_vblank_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *e)
{
    (void)crtc;
    assert(!e->base.link.linked && !sent_at);
    sent_at = ticks;
}
static void drm_crtc_vblank_put(struct drm_crtc *crtc)
{
    (void)crtc;
    vblank_refs--;
}
static void queue_work(int wq, struct work_struct *work)
{
    (void)wq;
    assert(work->run == psb_flip_release_work && !released_at);
    released_at = ticks;
}
/* A flip stored at STORE and armed WAIT ticks after its count was taken, with an interrupt as soon as
 * the count steps. Its event and release come after the latch, a frame and a line later at most. */
static void one_flip(struct drm_crtc *crtc, u64 store, u64 wait)
{
    const u64 frame = SCAN_LINES * LINE_TICKS, visible = SCAN_VISIBLE * LINE_TICKS;
    const u64 latch = (store + frame - visible - 1) / frame * frame + visible;
    struct drm_pending_vblank_event event = {.sequence = 0};
    struct psb_flip_release release;
    u64 target;

    ticks = store;
    sent_at = released_at = 0;
    vblank_refs = 2;
    target = drm_crtc_accurate_vblank_count(crtc) + 1;
    ticks += wait;
    psb_flip_arm(crtc, 1, &event, &release, target);
    while (!sent_at) {
        assert(event.base.link.linked && !released_at && ticks < store + 3 * frame);
        /* to the next step of the count, whose interrupt sends what is due */
        const u64 step = visible - LINE_TICKS + step_tick;
        ticks = (ticks + frame - step) / frame * frame + step;
        take_count(crtc);
        if (drm_count >= event.sequence) {
            event.base.link.linked = 0;
            drm_crtc_send_vblank_event(crtc, &event);
            drm_crtc_vblank_put(crtc);
        }
        psb_flip_settle_locked(&owner.poulsback_display_flips, 1, crtc);
    }
    assert(sent_at >= latch && released_at >= latch);
    assert(sent_at <= latch + frame + LINE_TICKS + wait && !vblank_refs && !owner.irqmask_lock &&
           !refs);
}
static void cedarview_flips(struct drm_crtc *crtc)
{
    static const unsigned int steps[] = {0, 1, 20, LINE_TICKS - 1};
    const u64 frame = SCAN_LINES * LINE_TICKS, first = SCAN_FIRST * frame + 789 * LINE_TICKS;

    crtc->index = crtc->pipe = 1;
    owner.ops = &chips[3];
    owner.regmap[1] = (struct psb_offset){32, 33, 35};
    regs[owner.regmap[1].htotal] = (1440 - 1) << 16 | (1280 - 1);
    regs[PIPEBCONF] = PIPEACONF_ENABLE;
    scanning = true;
    for (unsigned int s = 0; s < sizeof(steps) / sizeof(steps[0]); s++) {
        step_tick = steps[s];
        for (u64 store = first; store < first + 13 * LINE_TICKS; store += 3)
            for (u64 wait = 0; wait < 13 * LINE_TICKS; wait += 5)
                one_flip(crtc, store, wait);
        one_flip(crtc, first, 2 * frame);
    }
    scanning = false;
}
/* The place in the scan, of 1280x800 in 1440x822, on every chip: the register that tells it is the
 * only read that differs. Cedarview's is exact to a line, and its line 799, in which the frame count
 * steps, is waited out; if the scan stands still there, it is in the vblank. Its pixel count stands
 * still. */
static void scan_place(struct drm_crtc *c)
{
    static const struct {
        u32 line;
        int vpos, hpos;
    } at[] = {{0, 0, 0}, {798, 798, 0}, {799, -23, 0}, {821, -1, 0}, {0x1fff, 0, -1}};
    static const struct drm_display_mode mode = {1440, 822, 800, 822};

    for (int pipe = 0; pipe < 2; pipe++) {
        const u32 conf = pipe ? PIPEBCONF : PIPEACONF;
        const u32 pixel = pipe ? PIPEBFRAMEPIXEL : PIPEAFRAMEPIXEL;
        const struct psb_offset *map = &owner.regmap[pipe];

        c->index = c->pipe = pipe;
        regs[map->htotal] = (1440 - 1) << 16 | (1280 - 1);
        regs[map->hsync] = (1360 - 1) << 16 | (1328 - 1);
        for (int chip = 0; chip < 4; chip++) {
            const bool lines = chip == 3, late = chip == 2 && pipe == 1;
            int v = 7777, h = 7777;

            owner.ops = &chips[chip];
            assert(owner.ops->scan_lines == lines);
            regs[conf] = PIPEACONF_ENABLE;
            for (unsigned int i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
                regs[pixel] = lines ? 14 : 0xab000000 | at[i].line * 1440;
                regs[conf - 8] = lines ? 0xffffe000 | at[i].line : 5;
                reads = 0;
                assert(psb_intel_crtc_get_scanout_position(c, false, &v, &h, NULL, NULL, &mode));
                if (lines && at[i].line == 799) {
                    assert(reads == 2 + PSB_LAST_LINE_READS);
                } else {
                    assert(reads == (late ? 4 : 3) && read_order[0] == conf);
                    assert(read_order[1] == (lines ? conf - 8 : pixel));
                    assert(read_order[2] == map->htotal && (!late || read_order[3] == map->hsync));
                }
                assert(v == (late && at[i].line == 799 ? 799 : at[i].vpos) && h == at[i].hpos);
            }
            regs[conf] = 0;
            reads = 0;
            assert(!psb_intel_crtc_get_scanout_position(c, false, &v, &h, NULL, NULL, &mode));
            assert(reads == 1 && read_order[0] == conf);
            regs[conf] = PIPEACONF_ENABLE;
            owner.poulsback_sleeping = true;
            assert(!psb_intel_crtc_get_scanout_position(c, false, &v, &h, NULL, NULL, &mode));
            assert(reads == 1 && !refs);
            owner.poulsback_sleeping = false;
        }
    }
}
int main(void)
{
    struct drm_crtc c = {.dev = &owner.dev, .index = 0, .pipe = 0};
    struct drm_display_mode mode = {100, 100, 90, 100};
    int v, h;
    unsigned int before;
    u32 count;
    owner.dev.num_crtcs = 2;
    owner.ops = &chips[0];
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
    owner.ops = &chips[2];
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
    owner.ops = &chips[0];
    assert(gma_crtc_get_vblank_counter(&c) == 259 && !refs);
    c.index = c.pipe = 1;
    /* Pipe B's IIR bit: 5 on Poulsbo and Cedarview, 4 on the other two. */
    for (int chip = 0; chip < 4; chip++) {
        owner.ops = &chips[chip];
        assert(owner.ops->max_vblank_count == (chip == 3 ? 0xffff : 0xffffff));
        assert(gma_crtc_enable_vblank(&c) == 0);
        assert(owner.vdc_irq_mask == (_PSB_VSYNC_PIPEA_FLAG | (chip % 3 ? BIT(4) : BIT(5))));
        gma_crtc_disable_vblank(&c);
        assert(owner.vdc_irq_mask == _PSB_VSYNC_PIPEA_FLAG && !refs);
    }
    cedarview_count(&c);
    for (int chip = 0; chip < 4; chip++)
        retirement(chip);
    scan_place(&c);
    cedarview_flips(&c);
    puts("sleep vblank callbacks: PASS");
    return 0;
}
