// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The overlay plane's life cycle on CPU stand-ins (overlay-mocks): registration
 * per chip with its properties; map on show, a disabled park load on a pipe
 * before the first enable there with the linear gamma, and the image the
 * engine loads (buffers, window, pipe bit, key, colour); a flip's replaced
 * image unmapped only after DOVSTA showed its successor loaded; the session
 * (display user, power, window, Oak Trail's register slot) ending with the
 * last image of an overlay that is off; the overlay off on the still running
 * pipe before a pipe change, DPMS off or a mode set, and parked again after;
 * a load or retirement that never completes holding the overlay with every
 * image kept; refusals before anything is taken (lost GPU, no power, full
 * window); the check's refusals; old states released after the next commit's
 * prepare_fb; a park on a pipe after the bound one stopped; the unload's
 * retention and a destruction with the overlay still on; the last master's
 * close turning the plane off with its properties at their defaults. After each case: no
 * lock taken twice, no register access outside a powered session or outside
 * the SGX source's admission, no sleep inside it, no WARN and, unless held,
 * no allocation left once the plane is destroyed; a held overlay keeps its
 * register page. The display window calls are this suite's own stand-ins. */
#include <stdio.h>
#include <string.h>

#include "../../kernel/display/poulsback_overlay.c"
#include "../../kernel/display/poulsback_island.c"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "overlay-plane check %u line %d: %s\n", checks, __LINE__, #x);         \
        }                                                                                          \
    } while (0)

/* The display window: map hands out 256 KiB slots in order; enter refuses on
 * request, counts accesses outside a powered session and takes the
 * admission (a second entry would deadlock); exit releases it. */
static int windows, mapped, map_err, unmap_err, enter_err, outside_session;
/* Entries admitted before enter starts to refuse (-1: never). */
static int enter_fail_after = -1;
/* One BO a display wait waits on: its display pins, the wake at the last
 * unpin and whether the load that replaced it was done by then. */
static struct drm_gem_object *waited;
static int waited_pins;
static bool woke, woke_after_load;
static unsigned entries;
static u32 next_slot;
int poulsback_display_window_init(struct poulsback_display_window *w, struct drm_device *dev,
                                  u64 epoch)
{
    w->dev = dev;
    w->epoch = epoch;
    windows++;
    return 0;
}
void poulsback_display_window_fini(struct poulsback_display_window *w)
{
    w->dev = NULL;
    windows--;
}
int poulsback_display_enter(const struct poulsback_display_window *w, int *idx)
{
    if (!w->dev || mock_power_refs <= 0 || mock_display_users <= 0)
        outside_session++;
    *idx = 0;
    entries++;
    if (enter_err)
        return enter_err;
    if (enter_fail_after == 0)
        return -ESTALE;
    if (enter_fail_after > 0)
        enter_fail_after--;
    if (mock_admitted)
        mock_deadlocks++;
    mock_admitted++;
    return 0;
}
int poulsback_display_exit(const struct poulsback_display_window *w, int idx, int ret)
{
    (void)w, (void)idx;
    if (!mock_admitted)
        mock_unbalanced++;
    mock_admitted--;
    return ret;
}
int poulsback_display_map(struct poulsback_display_window *w, struct drm_gem_object *obj,
                          struct poulsback_display_image *m)
{
    if (map_err)
        return map_err;
    m->window = w;
    m->object = obj;
    m->slot.start = (next_slot++ % 8) * SZ_256K;
    mapped++;
    waited_pins += obj == waited;
    return 0;
}
int poulsback_display_unmap(struct poulsback_display_image *m)
{
    if (unmap_err)
        return unmap_err;
    /* The window's unmap drops the BO's display pin; the last wakes
     * DRM_IOCTL_PB_BO_DISPLAY_WAIT's waiters (test_poulsback_bo.c). */
    if (m->object == waited && !--waited_pins)
        woke = true, woke_after_load = !mock_pending;
    m->object = NULL;
    mapped--;
    return 0;
}
u32 poulsback_display_offset(const struct poulsback_display_image *m)
{
    return (u32)m->slot.start;
}
bool poulsback_framebuffer_is_object(const struct drm_framebuffer *fb)
{
    return fb->poulsback;
}
/* poulsback_display_psb_source.c's rule (the scaled primary): a typed XRGB8888 image on a
 * primary plane, scaled to its rectangle, on Poulsbo. */
static struct drm_psb_private psb;
/* poulsback_display_psb_source.c's held owner, per pipe. */
static bool mock_pipe_held[2];
bool poulsback_display_psb_pipe_held(struct drm_crtc *crtc)
{
    return mock_pipe_held[to_gma_crtc(crtc)->pipe == 0 ? 0 : 1];
}
/* The writers' fence for a typed framebuffer (one fence, never a chain of its
 * planes); the overlay's prepare_fb takes it in place of DRM's helper. */
static int mock_prepare_writers;
int poulsback_display_psb_prepare_writers(struct drm_plane_state *ps)
{
    (void)ps;
    mock_prepare_writers++;
    return 0;
}
bool poulsback_display_psb_borrowed(const struct drm_plane_state *ps)
{
    return ps && ps->fb && ps->fb->poulsback && psb.ops->overlay == POULSBACK_OVERLAY_POULSBO &&
           ps->fb->format->format == DRM_FORMAT_XRGB8888 &&
           (ps->src_w != ps->crtc_w << 16 || ps->src_h != ps->crtc_h << 16);
}
int poulsback_framebuffer_gem_offset(const struct drm_framebuffer *fb, u32 *offset)
{
    if (!fb->poulsback || !fb->gem)
        return -ENOENT;
    *offset = fb->gem_offset;
    return 0;
}
/* The SGX source's epoch, bound unless a case loses it. */
static struct poulsback_epoch_snapshot mock_epoch;
void poulsback_epoch_snapshot(struct poulsback_epoch_snapshot *s)
{
    *s = mock_epoch;
}

static struct workqueue_struct wq;
static struct resource gtt = {.start = 0xd0000000};
static struct drm_psb_private psb;
static struct drm_device *const dev = &psb.dev;
static struct drm_dentry_owner minor;
static struct gma_crtc crtcs[2];
static struct drm_crtc_state current_crtc[2];
static struct drm_plane *plane;
static struct poulsback_overlay *ovl;
/* The primary planes and what they show while no commit carries them. */
static struct drm_plane primaries[2] = {{.type = DRM_PLANE_TYPE_PRIMARY},
                                        {.type = DRM_PLANE_TYPE_PRIMARY}};
static struct drm_plane_state primary_current[2];
static const struct drm_format_info nv12 = {DRM_FORMAT_NV12, 2, 0},
                                    i420 = {DRM_FORMAT_YUV420, 3, 0},
                                    yuyv = {DRM_FORMAT_YUYV, 1, 0},
                                    xrgb = {DRM_FORMAT_XRGB8888, 1, 24};
static struct drm_gem_object bos[4];
static struct drm_framebuffer fbs[4];

/* The chip's island steps under the cycle: each logged (s save, b scanout
 * stopped and the panel off, D island off, U island on, r restore) after
 * mock_cycle_log's PCI, IRQ-wait and HDMI entries. Save, the blank, every sleep
 * (the panel waits) and restore run without the islands' lock (counted in
 * mock_island_waits otherwise); the blank starts the panel's cycle delay,
 * over after mock_blank_delay sleeps. Off checks the window: display gate
 * closed, the islands' lock held, the display sources masked in the software
 * mask and the registers while SGX and MSVDX keep theirs, the HDMI unit gated,
 * scanout stopped and the panel at rest (the engine routes as the software mask has
 * them, a change meanwhile included). On resets the engine model and the
 * island's registers (as a power-up would): IER 0, IMR all, the MSVDX clock
 * gating, the GTT enable and GMCH's enable bit; mock_route_change adds the
 * MSVDX route meanwhile (psb_msvdx_irq). Restore checks the table enable,
 * GMCH, the clock gating and the engine routes back first, with the video's
 * override bits set (a firmware load while the gate was closed skipped its
 * own write). */
static int mock_cycles, mock_cycle_running, mock_cycle_err, mock_window_bad, mock_route_change;
static int mock_blank_err, mock_blank_delay, mock_restore_err, mock_island_waits;
static const u32 display_irqs = 0x200a1, engine_irqs = (1u << 18);
static void island_wait_check(void)
{
    if (psb.poulsback_island_lock.held)
        mock_island_waits++;
}
/* An engine's route change outside the islands' lock (psb_sgx_irq, psb_msvdx_irq: they
 * take that lock, then the mask lock), at the step mock_route_at names (d the drain,
 * s save, w a panel wait's sleep, r restore): mock_route_flag on or off, the registers written from
 * the software mask. An MSVDX route opened is a cold boot's (the gate closed: the boot
 * skips its own clock-gating write): it finds the video's override bits already set. */
static char mock_route_at;
static u32 mock_route_flag;
static bool mock_route_on;
static void route_change(char at)
{
    if (mock_route_at != at)
        return;
    mock_route_at = 0;
    island_wait_check();
    if (mock_route_on && mock_route_flag == _PSB_IRQ_MSVDX_FLAG)
        CHECK((mock_regs[0x2064 / 4] & 0x000101ffu) == 0x000101ffu);
    if (mock_route_on)
        psb.vdc_irq_mask |= mock_route_flag;
    else
        psb.vdc_irq_mask &= ~mock_route_flag;
    mock_regs[PSB_INT_MASK_R / 4] = ~psb.vdc_irq_mask;
    mock_regs[PSB_INT_ENABLE_R / 4] = psb.vdc_irq_mask;
}
/* A display user still in when the gate closed, leaving at the drain's next sleep
 * (route_change 'd' then: an MSVDX cold boot behind the closed gate). */
static int mock_drain_user;
static void panel_delay_sleep(void)
{
    island_wait_check();
    if (mock_drain_user && !--mock_drain_user) {
        psb.poulsback_display_users--;
        route_change('d');
    }
    route_change('w');
    if (mock_blank_delay && !--mock_blank_delay)
        mock_regs[PP_STATUS / 4] &= ~PP_CYCLE_DELAY_ACTIVE;
}
static int ops_save(struct drm_device *d)
{
    (void)d;
    mock_cycle_note('s');
    island_wait_check();
    if (psb.poulsback_pm_i2c_owner != current)
        mock_window_bad++;
    route_change('s');
    return 0;
}
static int oaktrail_sleep_blank(struct drm_device *d)
{
    (void)d;
    mock_cycle_note('b');
    island_wait_check();
    if (psb.poulsback_pm_i2c_owner)
        mock_window_bad++;
    if (mock_blank_delay)
        mock_regs[PP_STATUS / 4] |= PP_CYCLE_DELAY_ACTIVE;
    return mock_blank_err;
}
static int mock_up_err;
static int oaktrail_display_island(struct drm_device *d, bool on)
{
    if (!on) {
        mock_cycle_note('D');
        mock_cycles++;
        if (mock_pipe_running[0] || mock_pipe_running[1])
            mock_cycle_running++;
        if (gma_display_get(d) != -EBUSY || !psb.poulsback_island_lock.held ||
            (psb.vdc_irq_mask & display_irqs) ||
            mock_regs[PSB_INT_ENABLE_R / 4] != psb.vdc_irq_mask ||
            mock_regs[PSB_INT_MASK_R / 4] != ~psb.vdc_irq_mask || !strchr(mock_cycle_log, 'H') ||
            !strchr(mock_cycle_log, 'b') || (mock_regs[PP_STATUS / 4] & PP_CYCLE_DELAY_ACTIVE))
            mock_window_bad++;
        return mock_cycle_err;
    }
    mock_cycle_note('U');
    if (!psb.poulsback_island_lock.held)
        mock_window_bad++;
    if (mock_up_err)
        return mock_up_err;
    mock_pending = mock_load_stuck = mock_write_lost = mock_ocbuf_stuck = false;
    mock_lost_writes = 0;
    mock_regs[PSB_INT_ENABLE_R / 4] = 0;
    mock_regs[PSB_INT_MASK_R / 4] = ~0u;
    mock_regs[0x2064 / 4] = 0;
    mock_regs[PSB_PGETBL_CTL / 4] = 0;
    mock_gmch &= (u16)~_PSB_GMCH_ENABLED;
    if (mock_route_change)
        psb.vdc_irq_mask |= _PSB_IRQ_MSVDX_FLAG;
    return 0;
}
static int ops_restore(struct drm_device *d)
{
    (void)d;
    mock_cycle_note('r');
    island_wait_check();
    if (psb.poulsback_pm_i2c_owner != current ||
        mock_regs[PSB_PGETBL_CTL / 4] != (0x3f800000u | 1) || !(mock_gmch & _PSB_GMCH_ENABLED) ||
        mock_regs[0x2064 / 4] != 0x000103ff ||
        mock_regs[PSB_INT_ENABLE_R / 4] != (psb.vdc_irq_mask & ~display_irqs) ||
        mock_regs[PSB_INT_MASK_R / 4] != ~(psb.vdc_irq_mask & ~display_irqs))
        mock_window_bad++;
    route_change('r');
    return mock_restore_err;
}
static struct psb_ops ops = {.save_regs = ops_save, .restore_regs = ops_restore};

/* The island's live state the cycle starts from (the Q550's, as loaded). */
static void island_live(void)
{
    psb.vdc_irq_mask = display_irqs | engine_irqs;
    psb.pipestat[1] = PIPE_LEGACY_BLC_EVENT_ENABLE;
    mock_regs[PSB_INT_ENABLE_R / 4] = psb.vdc_irq_mask;
    mock_regs[PSB_INT_MASK_R / 4] = ~psb.vdc_irq_mask;
    mock_regs[PSB_PGETBL_CTL / 4] = 0x3f800000u | 1;
    mock_regs[0x2064 / 4] = 0x00000200;    /* the video's override bits clear */
    mock_regs[PIPEBSTAT / 4] = 0x00000202; /* status bits, write-one-to-clear */
    mock_gmch = 0x0130 | _PSB_GMCH_ENABLED;
    psb.gtt.gtt_phys_start = 0x3f800000u;
}

/* Set: setup(false) makes a Tunnel Creek. */
static bool mock_tnc, mock_cdv;
static u32 mock_display_clock = 0x10; /* 200 MHz */

static void setup(bool poulsbo)
{
    memset(&psb, 0, sizeof(psb));
    memset(&wq, 0, sizeof(wq));
    memset(mock_regs, 0, sizeof(mock_regs));
    memset(mock_history, 0, sizeof(mock_history));
    memset(mock_loaded, 0, sizeof(mock_loaded));
    mock_pending = mock_load_stuck = mock_power_off = mock_alloc_fail = false;
    mock_write_lost = mock_ocbuf_stuck = mock_frame_ticks = false;
    mock_lost_writes = mock_disabled_pipe_reads = 0;
    mock_warn_lines = mock_info_lines = 0;
    mock_crtc_adds = mock_crtc_locks = mock_crtc_lock_deadlk = mock_cycles = mock_cycle_running =
        mock_cycle_err = mock_disable_deadlk = 0;
    mock_window_bad = mock_route_change = mock_hdmi_busy = mock_pci_err = mock_gmch_sticky = 0;
    mock_blank_err = mock_blank_delay = mock_restore_err = mock_island_waits = 0;
    mock_service_unlocked = 0;
    mock_route_at = 0;
    mock_sleep_hook = panel_delay_sleep;
    mock_reopen_gated = 0;
    mock_cycle_log[0] = 0;
    mock_q550 = true;
    mock_pipe_running[0] = mock_pipe_running[1] = true;
    mock_bound_pipe = 0;
    mock_load_reads = 1;
    mock_ovadd_writes = mock_loads = 0;
    mock_epoch = (struct poulsback_epoch_snapshot){.epoch = 7, .bound = true};
    mock_errors = mock_display_get_err = mock_gtt_alloc_err = mock_gtt_store_err = 0;
    mock_released = 0;
    mock_now = 0;
    map_err = unmap_err = enter_err = 0;
    next_slot = 0;
    psb.vdc_reg = mock_regs;
    psb.poulsback_display_wq = &wq;
    mock_wq = &wq;
    psb.gtt_mem = &gtt;
    psb.gtt_map = mock_regs + MOCK_GTT / 4;
    mock_ovadd_in_gtt = !poulsbo;
    mock_gtt_flip = 0;
    psb.ops = &ops;
    island_live();
    ops.overlay = poulsbo    ? POULSBACK_OVERLAY_POULSBO
                  : mock_tnc ? POULSBACK_OVERLAY_TUNNEL_CREEK
                  : mock_cdv ? POULSBACK_OVERLAY_CEDARVIEW
                             : POULSBACK_OVERLAY_OAKTRAIL;
    ops.max_vblank_count = mock_cdv ? 0xffff : 0xffffff;
    dev->mode_config.num_crtc = 2;
    dev->primary = &minor;
    for (int i = 0; i < 2; i++) {
        crtcs[i] = (struct gma_crtc){.base = {.index = (unsigned)i}, .pipe = i};
        psb.pipe_to_crtc_mapping[i] = &crtcs[i].base;
        crtcs[i].base.state = &current_crtc[i];
        crtcs[i].base.primary = &primaries[i];
        primaries[i].state = &primary_current[i];
        primary_current[i] = (struct drm_plane_state){.plane = &primaries[i]};
        mock_crtc_current[i] = &current_crtc[i];
        current_crtc[i] = (struct drm_crtc_state){
            .crtc = &crtcs[i].base,
            .enable = true,
            .active = true,
            .mode = {1280, 800, 71000},
            .adjusted_mode = {1280, 800, 71000},
        };
    }
    for (int i = 0; i < 4; i++) {
        bos[i] = (struct drm_gem_object){.size = 1 << 20};
        fbs[i] = (struct drm_framebuffer){.format = &nv12,
                                          .width = 640,
                                          .height = 360,
                                          .pitches = {640, 640},
                                          .offsets = {0, 640 * 360},
                                          .obj = {&bos[i], &bos[i]},
                                          .poulsback = true};
    }
    /* The load's own read of the display clock, which only Cedarview needs. */
    mock_regs[POULSBACK_OVL_DISPLAY_CLOCK / 4] = mock_display_clock;
    poulsback_overlay_init(dev);
    CHECK(mock_unadmitted_io == (mock_cdv && ops.overlay ? 1 : 0));
    mock_unadmitted_io = 0;
    plane = ovl_plane(dev);
    ovl = plane ? to_ovl(plane) : NULL;
    mock_page = ovl ? ovl->page : NULL;
}

/* The plane destroyed; the suite-wide invariants of the case. A held
 * overlay keeps its uncached register page and its session's one module
 * reference; otherwise every reference was given back. */
static void teardown(bool held)
{
    /* Cedarview's page stays for the boot once OVADD named it. */
    const bool stays = ovl && ovl->chip == POULSBACK_OVERLAY_CEDARVIEW && ovl->written;
    CHECK(mock_deadlocks == 0 && mock_unbalanced == 0);
    CHECK(mock_warnings == 0 && mock_window_bad == 0 && mock_cycle_running == 0);
    CHECK(!psb.poulsback_pm_i2c_owner);
    /* No panel wait or register restore under the islands' lock; the SGX
     * serviced only under it. */
    CHECK(mock_island_waits == 0 && mock_service_unlocked == 0);
    /* Every brightness request and HDMI probe after a cycle ran with the display gate open. */
    CHECK(mock_reopen_gated == 0);
    CHECK(!psb.poulsback_display_cycling && !psb.poulsback_island_lock.held);
    CHECK(outside_session == 0);
    CHECK(mock_admitted == 0 && mock_admitted_sleeps == 0 && mock_unadmitted_io == 0);
    CHECK(mock_disabled_pipe_reads == 0);
    /* Every OVADD write found the register page in the GTT, which left only once loaded. */
    CHECK(mock_ovadd_unmapped == 0);
    /* And the page whole in memory, until loaded. */
    CHECK(mock_page_unordered == 0);
    mock_ovadd_unmapped = mock_page_unordered = 0;
    CHECK(held || !ovl || !ovl->held);
    /* The mock's DOVSTA reports each loaded buffer: no disagreement seen. */
    CHECK(mock_ocbuf_stuck || !ovl || ovl->ocbuf == 0);
    if (plane)
        plane->funcs->destroy(plane);
    CHECK(mock_warnings == 0 && mock_deadlocks == 0 && mock_unbalanced == 0);
    CHECK(mock_pages == (held || stays ? 1 : 0));
    CHECK(!held || (ovl->held && mock_page->uc && dev->nplanes == 0));
    CHECK(mock_module_refs == (held ? 1 : 0));
    if (!held) {
        CHECK(mock_allocs == (stays ? 1 : 0));
        CHECK(!stays || (mock_page->uc && mock_gtt_inserted == 1));
        CHECK(mapped == 0 && windows == 0);
        CHECK(mock_display_users == 0 && mock_power_refs == 0);
    }
    mock_deadlocks = mock_unbalanced = mock_warnings = outside_session = 0;
    mock_admitted = mock_admitted_sleeps = mock_unadmitted_io = 0;
    mock_allocs = mapped = windows = mock_display_users = mock_power_refs = 0;
    mock_gtt_inserted = mock_gtt_slots = 0;
    mock_pages = mock_module_refs = 0;
    plane = NULL;
    ovl = NULL;
}

/* The next state: the current one with FB at (x, y) size w x h on CRTC
 * (-1: none), its whole source. */
static struct drm_plane_state *next_state(struct drm_framebuffer *fb, int crtc, int x, int y, u32 w,
                                          u32 h)
{
    struct drm_plane_state *ps = plane->funcs->atomic_duplicate_state(plane);
    ps->fb = fb;
    ps->crtc = crtc < 0 ? NULL : &crtcs[crtc].base;
    ps->crtc_x = x, ps->crtc_y = y, ps->crtc_w = w, ps->crtc_h = h;
    ps->src_x = ps->src_y = 0;
    ps->src_w = fb ? fb->width << 16 : 0;
    ps->src_h = fb ? fb->height << 16 : 0;
    return ps;
}

static void drop(struct drm_plane_state *ps)
{
    plane->funcs->atomic_destroy_state(plane, ps);
}

/* One commit as psb_intel_atomic_commit runs it: the overlay's check step and
 * the plane's check, prepare_fb, off before the pipes, on after them, then
 * the old state released. CRTC states: NEW (NULL: unchanged, not in the
 * commit). The plane state is ps or, when NULL, whatever the check added. */
/* Set: the tail's typed primary latch takes the CRTC events before the
 * overlay's step (poulsback_display_psb_commit_plane). */
static bool typed_takes_events;
/* Set: the old plane state is not released at the commit's end but kept in
 * deferred (a flip release work that runs after a later commit). */
static bool defer_old;
static struct drm_plane_state *deferred[8];
static unsigned ndeferred;
/* The last commit_off's and commit_on's results and the CRTCs they name. */
static int last_off_result, last_on_result;
static struct drm_crtc *last_off_crtc, *last_on_crtc;
/* Scaled primary: the primary planes the next commit carries (old and new states, cleared
 * after it), and whether the overlay was on between the tail's two steps. */
static struct drm_plane_state *primary_old[2], *primary_new[2];
static bool on_between;

/* The core adds a plane state's CRTC (drm_atomic_get_plane_state,
 * drm_atomic_set_crtc_for_plane). */
static void add_plane_crtc(struct drm_atomic_state *st, struct drm_plane_state *ps)
{
    static struct drm_crtc_state same[2];
    unsigned i;
    if (!ps || !ps->crtc || drm_atomic_get_new_crtc_state(st, ps->crtc))
        return;
    i = to_gma_crtc(ps->crtc)->pipe == 0 ? 0 : 1;
    same[i] = current_crtc[i];
    st->crtcs[i] = &crtcs[i].base;
    st->old_crtc[i] = &current_crtc[i];
    st->new_crtc[i] = &same[i];
}

static int commit_full(struct drm_plane_state *ps, struct drm_crtc_state *new_crtc[2])
{
    struct drm_atomic_state st = {
        .dev = dev, .plane = ps ? plane : NULL, .new_plane = ps, .old_plane = plane->state};
    int ret;
    for (int i = 0; i < 2; i++) {
        st.primary[i] = primary_new[i] ? &primaries[i] : NULL;
        st.old_primary[i] = primary_old[i];
        st.new_primary[i] = primary_new[i];
        primary_old[i] = primary_new[i] = NULL;
    }
    for (int i = 0; i < 2; i++) {
        if (!new_crtc || !new_crtc[i])
            continue;
        st.crtcs[i] = &crtcs[i].base;
        st.old_crtc[i] = &current_crtc[i];
        st.new_crtc[i] = new_crtc[i];
        /* drm_atomic_helper_check_modeset's flag. */
        new_crtc[i]->active_changed = new_crtc[i]->active != current_crtc[i].active;
    }
    add_plane_crtc(&st, ps);
    ret = poulsback_overlay_atomic_check(&st);
    add_plane_crtc(&st, st.new_plane);
    if (!ret && st.new_plane)
        ret = plane->helper_private->atomic_check(plane, &st);
    if (!ret && st.new_plane)
        ret = plane->helper_private->prepare_fb(plane, st.new_plane);
    if (ret) {
        if (st.new_plane)
            drop(st.new_plane);
        return ret;
    }
    last_off_crtc = NULL;
    last_off_result = poulsback_overlay_commit_off(&st, &last_off_crtc);
    on_between = ovl->on;
    /* The tail's pipes stop and start between the overlay's two steps. */
    for (int i = 0; i < 2; i++)
        if (st.new_crtc[i])
            mock_pipe_running[i] = st.new_crtc[i]->active;
    for (int i = 0; typed_takes_events && i < 2; i++)
        if (st.new_crtc[i])
            st.new_crtc[i]->event = NULL;
    last_on_crtc = NULL;
    last_on_result = poulsback_overlay_commit_on(&st, &last_on_crtc);
    for (int i = 0; i < 2; i++) {
        if (!st.new_crtc[i])
            continue;
        const u32 mask = current_crtc[i].plane_mask;
        current_crtc[i] = *st.new_crtc[i];
        current_crtc[i].mode_changed = current_crtc[i].active_changed = false;
        current_crtc[i].plane_mask = mask;
    }
    /* plane_mask follows the plane's CRTC, visible or not (as the core keeps it). */
    if (st.new_plane) {
        struct drm_plane_state *old = plane->state;
        plane->state = st.new_plane;
        if (defer_old)
            deferred[ndeferred++] = old;
        else
            drop(old);
        current_crtc[0].plane_mask = current_crtc[1].plane_mask = 0;
        if (st.new_plane->crtc)
            current_crtc[to_gma_crtc(st.new_plane->crtc)->pipe].plane_mask = drm_plane_mask(plane);
    }
    return 0;
}

static int commit(struct drm_plane_state *ps)
{
    return commit_full(ps, NULL);
}

/* Queued retirements run until none is left (or a bound passes). */
static unsigned run_work(void)
{
    unsigned runs = 0;
    while (wq.count && runs < 200) {
        struct delayed_work *w = wq.queued[0];
        memmove(wq.queued, wq.queued + 1, --wq.count * sizeof(wq.queued[0]));
        memmove(wq.delay, wq.delay + 1, wq.count * sizeof(wq.delay[0]));
        w->work.func(&w->work);
        runs++;
    }
    return runs;
}

static u32 loaded(u32 offset)
{
    u32 v;
    memcpy(&v, mock_loaded + offset, 4);
    return v;
}

/* The engine loaded both horizontal filter tables. */
static bool tables_loaded(void)
{
    return loaded(POULSBACK_OVL_Y_HCOEFS) && loaded(POULSBACK_OVL_UV_HCOEFS);
}

static struct drm_property *property(const char *name, u64 *value)
{
    for (unsigned i = 0; i < plane->base.count; i++)
        if (!strcmp(plane->base.props[i]->name, name)) {
            if (value)
                *value = plane->base.values[i];
            return plane->base.props[i];
        }
    return NULL;
}

/* IGT kms_properties' rules for what the plane lists: an enum a client may set
 * has more than one value, and no property is listed twice. COLOR_ENCODING
 * and COLOR_RANGE: the core's names and fields, BT.601 and limited range by
 * default, both settable (libliftoff refuses an immutable one it sets). */
static void check_listed_properties(void)
{
    struct drm_property *p;
    u64 v = 0;

    for (unsigned i = 0; i < plane->base.count; i++) {
        p = plane->base.props[i];
        CHECK(!p->is_enum || p->count_values != 1 || p->immutable);
        for (unsigned j = 0; j < i; j++)
            CHECK(strcmp(plane->base.props[j]->name, p->name));
    }
    CHECK((p = property("COLOR_ENCODING", &v)) && p->is_enum && !p->immutable &&
          p->count_values == 2 && p->types[0] == DRM_COLOR_YCBCR_BT601 &&
          !strcmp(p->names[0], "ITU-R BT.601 YCbCr") && p->types[1] == DRM_COLOR_YCBCR_BT709 &&
          !strcmp(p->names[1], "ITU-R BT.709 YCbCr") && v == DRM_COLOR_YCBCR_BT601 &&
          plane->color_encoding_property == p);
    CHECK((p = property("COLOR_RANGE", &v)) && p->is_enum && !p->immutable &&
          p->count_values == 2 && p->types[0] == DRM_COLOR_YCBCR_LIMITED_RANGE &&
          !strcmp(p->names[0], "YCbCr limited range") &&
          p->types[1] == DRM_COLOR_YCBCR_FULL_RANGE && !strcmp(p->names[1], "YCbCr full range") &&
          v == DRM_COLOR_YCBCR_LIMITED_RANGE && plane->color_range_property == p);
    CHECK(plane->state->color_encoding == DRM_COLOR_YCBCR_BT601 &&
          plane->state->color_range == DRM_COLOR_YCBCR_LIMITED_RANGE);
}

static void test_init(void)
{
    u64 v = 0;
    struct drm_property *p;

    setup(true);
    CHECK(plane && plane->possible_crtcs == 3 && plane->format_count == 6);
    CHECK(ovl->chip == POULSBACK_OVERLAY_POULSBO && ovl->page->uc);
    CHECK((p = property("COLORKEY", &v)) && v == 0 && p->max == 0x1ffffff);
    CHECK((p = property("BRIGHTNESS", &v)) && p->is_signed && p->min == -128 && p->max == 127 &&
          (s64)v == -5);
    CHECK((p = property("CONTRAST", &v)) && p->max == 0x1ff && v == 0x43);
    CHECK((p = property("SATURATION", &v)) && p->max == 0x3ff && v == 0x91);
    CHECK((p = property("zpos", &v)) && p->immutable && v == 1);
    check_listed_properties();
    CHECK(to_ovl_state(plane->state)->colour.brightness == -5);
    CHECK(mock_display_users == 0 && mock_power_refs == 0 && mock_ovadd_writes == 0);
    plane->funcs->late_register(plane);
    CHECK(mock_debugfs_files == 1);
    CHECK(plane->funcs->format_mod_supported(plane, DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR));
    CHECK(!plane->funcs->format_mod_supported(plane, DRM_FORMAT_NV12, 1));
    teardown(false);

    setup(false);
    CHECK(ovl && ovl->chip == POULSBACK_OVERLAY_OAKTRAIL);
    CHECK(property("BRIGHTNESS", &v) && v == 0);
    CHECK(property("CONTRAST", &v) && v == 0x40);
    CHECK(property("SATURATION", &v) && v == 0x80);
    check_listed_properties();
    teardown(false);

    /* A chip without an overlay: no plane. A refused registration frees everything. */
    memset(&psb, 0, sizeof(psb));
    psb.ops = &ops;
    ops.overlay = POULSBACK_OVERLAY_NONE;
    poulsback_overlay_init(dev);
    CHECK(!ovl_plane(dev) && mock_allocs == 0);
    memset(&psb, 0, sizeof(psb));
    psb.ops = &ops;
    ops.overlay = POULSBACK_OVERLAY_POULSBO;
    dev->plane_init_fail = true;
    dev->mode_config.num_crtc = 2;
    mock_errors = 0;
    poulsback_overlay_init(dev);
    CHECK(!ovl_plane(dev) && mock_allocs == 0 && mock_pages == 0 && mock_errors == 1);
    dev->plane_init_fail = false;
}

/* Tunnel Creek (HW-TNC-016): YUV formats only, its own colour defaults, the register page in the GTT and
 * freed with the session, no island cycle at the master's drop, and a stuck overlay is refused for
 * good. */
static void test_tunnel_creek(void)
{
    u64 v = 0;

    mock_tnc = true;
    setup(false);
    mock_tnc = false;
    /* mock_q550 stays set: the chip alone must refuse the cycle. */
    CHECK(ovl && ovl->chip == POULSBACK_OVERLAY_TUNNEL_CREEK && plane->format_count == 5);
    for (unsigned i = 0; i < plane->format_count; i++)
        CHECK(plane->formats[i] != DRM_FORMAT_XRGB8888);
    CHECK(property("BRIGHTNESS", &v) && (s64)v == -19);
    CHECK(property("CONTRAST", &v) && v == 0x4b);
    CHECK(property("SATURATION", &v) && v == 0x91);
    CHECK(commit(next_state(&fbs[0], 1, 100, 50, 640, 360)) == 0);
    mock_vblank();
    CHECK(mock_loads == 2 && !(ovl->ovadd & 0xffff) && mock_gtt_slots == 1);
    CHECK(mock_history[0][0] == 0 && (mock_history[0][1] & POULSBACK_OVL_OCONFIG_PIPE_B));
    CHECK(loaded(POULSBACK_OVL_OSTART_0U) == ((640u * 360) & ~0xfffu) &&
          loaded(POULSBACK_OVL_OBUF_0U) == ((640u * 360) & 0xfff));
    CHECK(loaded(POULSBACK_OVL_OSTART_0Y) + loaded(POULSBACK_OVL_OBUF_0Y) == 0);
    CHECK(loaded(POULSBACK_OVL_DCLRKM) == 0);
    struct seq_file f = {.private = ovl};
    mock_seq_len = 0;
    ovl_debugfs_fops.show(&f, NULL);
    CHECK(strstr(mock_seq, "overlay tunnel-creek on pipe 1 held 0 session 1 images 1") != NULL);
    CHECK(!ovl->cycle);
    /* Even one marked due: this chip has no island control. */
    ovl->cycle = true;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && ovl->on);
    ovl->cycle = false;
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    CHECK(!ovl->on && !ovl->active && mock_gtt_inserted == 0 && mock_released == 1);

    /* Two buffer-1 loads that DOVSTA does not report: refused, and no cycle to end it. */
    mock_ocbuf_stuck = true;
    for (int i = 0; i < 8 && !ovl->stuck; i++) {
        commit(next_state(&fbs[i & 1], 1, 100, 50, 640, 360));
        mock_vblank();
        run_work();
    }
    CHECK(ovl->stuck && !ovl->held && mock_errors == 1);
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && ovl->stuck);
    CHECK(commit(next_state(&fbs[0], 1, 100, 50, 640, 360)) != 0);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    CHECK(ovl->stuck && !ovl->on && !ovl->active);
    teardown(false);

    /* A load that never comes: written once more, then held for the boot with every image. */
    mock_tnc = true;
    setup(false);
    mock_tnc = false;
    commit(next_state(&fbs[0], 1, 0, 0, 640, 360));
    mock_load_stuck = true;
    commit(next_state(&fbs[1], 1, 0, 0, 640, 360));
    CHECK(ovl->held && !ovl->cycle && ovl->missed == 1 && mapped == 2);
    unsigned writes = mock_ovadd_writes;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && ovl->held && poulsback_overlay_retained(dev));
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0 && mock_ovadd_writes == writes);
    CHECK(mapped == 2 && mock_gtt_inserted == 1 && mock_released == 0);
    teardown(true);
}

/* Cedarview: YUV formats only, down to half size and no further, the register page in the GTT, an off
 * image first, no island cycle, and a lost load held for the boot. */
static void test_cedarview(void)
{
    mock_cdv = true;
    setup(false);
    CHECK(ovl && ovl->chip == POULSBACK_OVERLAY_CEDARVIEW && plane->format_count == 5);
    for (unsigned i = 0; i < plane->format_count; i++)
        CHECK(plane->formats[i] != DRM_FORMAT_XRGB8888);
    /* Exactly half is shown; two pixels less in either direction are not. */
    CHECK(commit(next_state(&fbs[0], 1, 100, 50, 320, 180)) == 0);
    CHECK(mock_ovadd_writes == 2 && !(ovl->ovadd & 0xffff) && mock_gtt_slots == 1);
    mock_vblank();
    CHECK(mock_loads == 2 && mock_history[0][0] == 0 &&
          mock_history[0][1] == POULSBACK_OVL_OCONFIG_PIPE_B);
    CHECK(loaded(POULSBACK_OVL_OCONFIG) == POULSBACK_OVL_OCONFIG_PIPE_B);
    CHECK(loaded(POULSBACK_OVL_OCMD) & POULSBACK_OVL_OCMD_ENABLE);
    CHECK(commit(next_state(&fbs[1], 1, 100, 50, 318, 180)) == -ERANGE);
    CHECK(commit(next_state(&fbs[1], 1, 100, 50, 320, 178)) == -ERANGE);
    struct seq_file f = {.private = ovl};
    mock_seq_len = 0;
    ovl_debugfs_fops.show(&f, NULL);
    CHECK(strstr(mock_seq, "overlay cedarview on pipe 1 held 0 session 1 images 1") != NULL);
    CHECK(!ovl->cycle);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    /* The session ends; the page stays in its slot, and the next session takes neither anew. */
    CHECK(!ovl->on && !ovl->active && mock_gtt_inserted == 1 && mock_released == 0);
    CHECK(!poulsback_overlay_retained(dev) && loaded(POULSBACK_OVL_OCMD) == 0);
    const u32 ovadd = ovl->ovadd;
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(mock_gtt_slots == 1 && ovl->ovadd == ovadd);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    CHECK(!ovl->active);
    teardown(false);
    CHECK(mock_released == 1);

    /* The dot clock up to 90 % of the display clock: 180 MHz of 200, 144 of 160. */
    for (int i = 0; i < 2; i++) {
        mock_display_clock = i ? 0x00 : 0x10;
        setup(false);
        current_crtc[1].adjusted_mode.crtc_clock = i ? 144000 : 180000;
        CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
        commit(next_state(NULL, -1, 0, 0, 0, 0));
        run_work();
        current_crtc[1].adjusted_mode.crtc_clock++;
        CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == -EINVAL);
        teardown(false);
    }
    mock_display_clock = 0x10;

    /* Never written, OVADD names no page: all is given back. */
    setup(false);
    mock_gtt_flip = 0x1000;
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == -EIO);
    CHECK(mock_ovadd_writes == 0 && mock_released == 0);
    mock_gtt_flip = 0;
    teardown(false);
    CHECK(mock_released == 1);

    setup(false);
    mock_cdv = false;
    commit(next_state(&fbs[0], 1, 0, 0, 640, 360));
    mock_load_stuck = true;
    commit(next_state(&fbs[1], 1, 0, 0, 640, 360));
    CHECK(ovl->held && !ovl->cycle && ovl->missed == 1 && mapped == 2);
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && ovl->held && poulsback_overlay_retained(dev));
    teardown(true);
}

static void test_show(void)
{
    u16 y_table[17 * 5];
    setup(true);
    CHECK(commit(next_state(&fbs[0], 0, 100, 50, 640, 360)) == 0);
    /* Session, one image, the park load then the frame. */
    CHECK(mock_display_users == 1 && mock_power_refs == 1 && windows == 1 && mapped == 1);
    CHECK(mock_ovadd_writes == 2 && mock_regs[0x30000 / 4] == (0x1f3a5000u | 1));
    mock_vblank();
    CHECK(mock_loads == 2);
    CHECK(mock_history[0][0] == 0 && !(mock_history[0][1] & POULSBACK_OVL_OCONFIG_PIPE_B));
    CHECK(mock_history[1][0] & POULSBACK_OVL_OCMD_ENABLE);
    /* Gamma OGAMC0 (0x30024) .. OGAMC5 (0x30010), linear. */
    CHECK(mock_regs[0x30024 / 4] == 0x080808 && mock_regs[0x30010 / 4] == 0xc0c0c0);
    CHECK(loaded(POULSBACK_OVL_OBUF_0Y) == 0 && loaded(POULSBACK_OVL_OBUF_0U) == 640 * 360);
    CHECK(loaded(POULSBACK_OVL_DWINPOS) == (50u << 16 | 100) &&
          loaded(POULSBACK_OVL_DWINSZ) == (360u << 16 | 640));
    CHECK(loaded(POULSBACK_OVL_OCLRC0) == 0x010c00fb && loaded(POULSBACK_OVL_OCLRC1) == 0x91);
    CHECK(loaded(POULSBACK_OVL_DCLRKM) == 0x80ffffff);
    CHECK(ovl->on && ovl->pipe == 0 && !ovl->held && ovl->early == 0);
    CHECK(tables_loaded());

    /* The debugfs file. */
    struct seq_file f = {.private = ovl};
    mock_seq_len = 0;
    ovl_debugfs_fops.show(&f, NULL);
    CHECK(strstr(mock_seq, "overlay poulsbo on pipe 0 held 0 session 1 images 1") != NULL);

    /* A flip to another BO: mapped before, the old one unmapped only once the
     * flip's load is seen. */
    CHECK(commit(next_state(&fbs[1], 0, 100, 50, 640, 360)) == 0);
    CHECK(mapped == 2 && wq.count == 1);
    CHECK(loaded(POULSBACK_OVL_OBUF_0Y) == 0); /* not loaded yet */
    mock_load_reads = 3;
    mock_reads_left = 3;
    CHECK(run_work() == 4 && mapped == 1);
    CHECK(loaded(POULSBACK_OVL_OBUF_0Y) == SZ_256K);
    CHECK(loaded(POULSBACK_OVL_OCMD) & POULSBACK_OVL_OCMD_BUFFER1);
    mock_load_reads = 1;

    /* The same BO again: no map, nothing to retire. */
    CHECK(commit(next_state(&fbs[1], 0, 200, 100, 1000, 600)) == 0);
    CHECK(mapped == 1 && wq.count == 0 && mock_ovadd_writes == 4);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_DWINSZ) == (600u << 16 | 1000));

    /* Off: the disabled load, then the image retires and the session ends. */
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    CHECK(!ovl->on && mock_history[mock_loads - 1][0] == 0);
    CHECK(run_work() >= 1 && mapped == 0 && windows == 0);
    CHECK(mock_display_users == 0 && mock_power_refs == 0);
    /* The disabled image that a new show loads first has no tables: they are built again, for the
     * same size too, and for another one. */
    CHECK(commit(next_state(&fbs[1], 0, 200, 100, 1000, 600)) == 0);
    mock_vblank();
    CHECK(tables_loaded());
    memcpy(y_table, mock_loaded + POULSBACK_OVL_Y_HCOEFS, sizeof(y_table));
    CHECK(commit(next_state(&fbs[1], 0, 200, 100, 400, 224)) == 0);
    mock_vblank();
    CHECK(tables_loaded() &&
          memcmp(y_table, mock_loaded + POULSBACK_OVL_Y_HCOEFS, sizeof(y_table)));
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    CHECK(mock_errors == 0);
    teardown(false);
}

/* A dumb buffer's NV12 (IGT kms_atomic plane-overlay-legacy): its typed
 * framebuffer keeps gma500's object bound, and the overlay fetches it at that
 * binding, no window slot. The image holds a framebuffer reference from the
 * map until the load that replaced it, then the session ends as usual; a flip
 * between two such framebuffers releases the old one only after the load. */
static void test_gem_source(void)
{
    setup(true);
    fbs[2].gem = fbs[3].gem = true;
    fbs[2].gem_offset = 0x00a40000;
    fbs[3].gem_offset = 0x00c80000;
    CHECK(commit(next_state(&fbs[2], 0, 320, 200, 640, 360)) == 0);
    CHECK(windows == 1 && mapped == 0 && fbs[2].refs == 1 && ovl->images == 1);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_OBUF_0Y) == 0x00a40000 &&
          loaded(POULSBACK_OVL_OBUF_0U) == 0x00a40000 + 640 * 360);
    CHECK(commit(next_state(&fbs[3], 0, 320, 200, 640, 360)) == 0);
    CHECK(fbs[2].refs == 1 && fbs[3].refs == 1 && wq.count == 1);
    mock_load_reads = 3;
    mock_reads_left = 3;
    run_work();
    CHECK(fbs[2].refs == 0 && fbs[3].refs == 1 && ovl->images == 1);
    CHECK(loaded(POULSBACK_OVL_OBUF_1Y) == 0x00c80000 ||
          loaded(POULSBACK_OVL_OBUF_0Y) == 0x00c80000);
    mock_load_reads = 1;
    /* The same object again: no new reference. */
    CHECK(commit(next_state(&fbs[3], 0, 0, 0, 640, 360)) == 0 && fbs[3].refs == 1);
    mock_vblank();
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    CHECK(fbs[3].refs == 0 && ovl->images == 0 && windows == 0 && mapped == 0);
    CHECK(mock_display_users == 0 && mock_power_refs == 0 && mock_errors == 0);
    teardown(false);
}

static void test_key_and_colour(void)
{
    struct drm_plane_state *ps;
    u64 v;

    setup(true);
    ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
    CHECK(plane->funcs->atomic_set_property(plane, ps, property("COLORKEY", NULL),
                                            OVL_KEY_ON | 0xfe01fe) == 0);
    CHECK(plane->funcs->atomic_set_property(plane, ps, property("BRIGHTNESS", NULL),
                                            (u64)(s64)-20) == 0);
    CHECK(plane->funcs->atomic_set_property(plane, ps, property("CONTRAST", NULL), 0x80) == 0);
    CHECK(plane->funcs->atomic_set_property(plane, ps, property("SATURATION", NULL), 0x200) == 0);
    CHECK(plane->funcs->atomic_set_property(plane, ps, property("zpos", NULL), 1) == -EINVAL);
    CHECK(plane->funcs->atomic_get_property(plane, ps, property("BRIGHTNESS", NULL), &v) == 0 &&
          (s64)v == -20);
    CHECK(commit(ps) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_DCLRKV) == 0xfe01fe && loaded(POULSBACK_OVL_DCLRKM) == 0x80000000);
    CHECK(loaded(POULSBACK_OVL_OCLRC0) == (0x80u << 18 | 0xec) &&
          loaded(POULSBACK_OVL_OCLRC1) == 0x200);
    /* A duplicate keeps the controls. */
    ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
    CHECK(to_ovl_state(ps)->colour.contrast == 0x80 &&
          to_ovl_state(ps)->colorkey == (OVL_KEY_ON | 0xfe01fe));
    drop(ps);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
}

/* The key is the primary's own pixel, and the image has it for the primary of the overlay's pipe:
 * the one in the commit, else the one that is shown. */
static void test_key_of_the_primary(void)
{
    static const struct drm_format_info c8 = {DRM_FORMAT_C8, 1, 8},
                                        rgb565 = {DRM_FORMAT_RGB565, 1, 16};
    struct drm_framebuffer narrow = {.format = &rgb565}, index = {.format = &c8},
                           wide = {.format = &xrgb};
    struct drm_plane_state next = {.plane = &primaries[1], .fb = &index};
    struct drm_plane_state *ps;

    setup(true);
    primary_current[0].fb = &wide;
    primary_current[1].fb = &narrow;
    ps = next_state(&fbs[0], 1, 0, 0, 640, 360);
    CHECK(plane->funcs->atomic_set_property(plane, ps, property("COLORKEY", NULL),
                                            OVL_KEY_ON | 0xf81f) == 0);
    CHECK(commit(ps) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_DCLRKV) == 0xf800f8 && loaded(POULSBACK_OVL_DCLRKM) == 0x80070307);
    /* The commit's own primary comes before the shown one; the property stays as it was set. */
    primary_old[1] = &primary_current[1];
    primary_new[1] = &next;
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_DCLRKV) == 0x1f1f1f && loaded(POULSBACK_OVL_DCLRKM) == 0x80000000);
    CHECK(to_ovl_state(plane->state)->colorkey == (OVL_KEY_ON | 0xf81f));
    /* No picture below: the key as it is. */
    primary_current[1].fb = NULL;
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_DCLRKV) == 0x00f81f && loaded(POULSBACK_OVL_DCLRKM) == 0x80000000);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
}

/* poulsback_overlay_master_gone's commit: the case's commit path takes the
 * state's plane state. It counts the commits that ran without master_mutex
 * held (no master may take over mid-commit) or without a display user. */
static int commits_unlocked;
static int master_gone_commit(struct drm_atomic_state *s)
{
    struct drm_plane_state *ps = s->new_plane;
    if (!dev->master_mutex.held || !mock_display_users)
        commits_unlocked++;
    s->new_plane = NULL;
    return commit_full(ps, NULL);
}
static int failing_commit(struct drm_atomic_state *s)
{
    (void)s;
    return -EIO;
}

/* A server killed before it restored the controls leaves
 * them to the next one; the close of the last master's file turns the plane
 * off with COLORKEY, the colour words, COLOR_ENCODING and COLOR_RANGE at their
 * load values. A file that never was master, or one closing while another
 * master runs, changes nothing; master_mutex is held across the commit. */
static void test_master_gone(void)
{
    struct drm_file never = {.was_master = false}, last = {.was_master = true};
    struct drm_plane_state *ps;
    const struct ovl_state *s;
    int errors;

    setup(true);
    mock_atomic_commit = master_gone_commit;
    ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
    plane->funcs->atomic_set_property(plane, ps, property("COLORKEY", NULL), OVL_KEY_ON | 0x10);
    plane->funcs->atomic_set_property(plane, ps, property("BRIGHTNESS", NULL), (u64)(s64)-20);
    plane->funcs->atomic_set_property(plane, ps, property("CONTRAST", NULL), 0x80);
    plane->funcs->atomic_set_property(plane, ps, property("SATURATION", NULL), 0x200);
    ps->color_encoding = DRM_COLOR_YCBCR_BT709;
    CHECK(commit(ps) == 0);
    mock_vblank();
    poulsback_overlay_master_gone(dev, &never);
    CHECK(plane->state->crtc && to_ovl_state(plane->state)->colorkey == (OVL_KEY_ON | 0x10));
    dev->master = &minor; /* another server holds the master */
    poulsback_overlay_master_gone(dev, &last);
    CHECK(plane->state->crtc && plane->state->color_encoding == DRM_COLOR_YCBCR_BT709);
    dev->master = NULL;
    /* System sleep holds the display: the defaults wait for the next master's own commits. */
    mock_display_get_err = -EBUSY;
    poulsback_overlay_master_gone(dev, &last);
    CHECK(plane->state->crtc && !dev->master_mutex.held && mock_errors == 0);
    mock_display_get_err = 0;
    mock_deadlk_once = 1;
    poulsback_overlay_master_gone(dev, &last);
    mock_vblank();
    run_work();
    s = to_ovl_state(plane->state);
    CHECK(!plane->state->crtc && !plane->state->fb && !plane->state->visible);
    CHECK(s->colorkey == 0 && s->colour.brightness == -5 && s->colour.contrast == 0x43 &&
          s->colour.saturation == 0x91);
    CHECK(plane->state->color_encoding == DRM_COLOR_YCBCR_BT601 &&
          plane->state->color_range == DRM_COLOR_YCBCR_LIMITED_RANGE);
    CHECK(mock_backoffs == 1 && mock_acquire_open == 0 && mock_state_puts == 1);
    CHECK(!(loaded(POULSBACK_OVL_OCMD) & 1));
    /* No state, or a commit that fails: logged, nothing else. */
    mock_state_alloc_fail = true;
    poulsback_overlay_master_gone(dev, &last);
    mock_state_alloc_fail = false;
    errors = mock_errors;
    mock_atomic_commit = failing_commit;
    poulsback_overlay_master_gone(dev, &last);
    CHECK(mock_errors == errors + 1 && mock_acquire_open == 0 && mock_state_puts == 2);
    CHECK(commits_unlocked == 0 && !dev->master_mutex.held && mock_unbalanced == 0 &&
          mock_deadlocks == 0);
    mock_backoffs = mock_state_puts = 0;
    teardown(false);
}

static void test_pipes(void)
{
    struct drm_crtc_state off, modeset;

    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    mock_vblank();
    unsigned before = mock_loads;
    /* To pipe B: off on A, the park on B, the frame on B; no remap of the same BO. */
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    mock_vblank();
    CHECK(mock_loads == before + 3);
    CHECK(mock_history[before][0] == 0 &&
          !(mock_history[before][1] & POULSBACK_OVL_OCONFIG_PIPE_B));
    CHECK(mock_history[before + 1][0] == 0 &&
          (mock_history[before + 1][1] & POULSBACK_OVL_OCONFIG_PIPE_B));
    CHECK((mock_history[before + 2][0] & POULSBACK_OVL_OCMD_ENABLE) &&
          (mock_history[before + 2][1] & POULSBACK_OVL_OCONFIG_PIPE_B));
    CHECK(ovl->pipe == 1 && mapped == 1);

    /* DPMS off on B with the plane not in the commit: the check takes it in,
     * the overlay goes off first, its image retires and the session ends. */
    off = current_crtc[1];
    off.active = false;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){NULL, &off}) == 0);
    CHECK(!ovl->on && !plane->state->visible);
    run_work();
    CHECK(mapped == 0 && mock_display_users == 0 && mock_power_refs == 0);
    /* DPMS on: shown again after a park. */
    off.active = true;
    before = mock_loads;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){NULL, &off}) == 0);
    mock_vblank();
    CHECK(ovl->on && mapped == 1 && mock_loads == before + 2);

    /* A mode set on B: off, park, frame; the same image stays. */
    modeset = current_crtc[1];
    modeset.mode_changed = true;
    before = mock_loads;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){NULL, &modeset}) == 0);
    mock_vblank();
    CHECK(mock_loads == before + 3 && ovl->on && mapped == 1 && wq.count == 0);

    /* A change on the other pipe leaves the overlay alone. */
    modeset = current_crtc[0];
    modeset.mode_changed = true;
    before = mock_ovadd_writes;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&modeset, NULL}) == 0);
    CHECK(mock_ovadd_writes == before);

    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
}

static void test_hold(void)
{
    /* A load that never comes: written once more after 100 ms, then held at
     * the next show, every image kept; both misses logged. */
    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    mock_load_stuck = true;
    unsigned stuck_writes = mock_ovadd_writes;
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 640, 360)) == 0);
    CHECK(ovl->held && mock_errors == 1 && mock_warn_lines == 2 && ovl->missed == 1);
    CHECK(mock_ovadd_writes == stuck_writes + 1);
    CHECK(mock_now >= 200000000 && mock_now < 202000000);
    /* Every DOVSTA read in its own admitted section, every sleep outside. */
    CHECK(entries > 200 && mock_admitted == 0 && mock_admitted_sleeps == 0);
    CHECK(wq.count == 0 && mapped == 2);
    struct drm_plane_state *ps = next_state(&fbs[2], 0, 0, 0, 640, 360);
    CHECK(commit(ps) == -EIO && mapped == 2);
    /* The unload keeps the device. */
    CHECK(poulsback_overlay_retained(dev));
    unsigned writes = mock_ovadd_writes;
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0 && mock_ovadd_writes == writes);
    CHECK(mapped == 2 && mock_display_users == 1);
    teardown(true);

    /* A retirement that never sees its load: 40 more polls, then held. */
    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    mock_load_stuck = true;
    CHECK(run_work() == OVL_RETIRE_POLLS + 1 + OVL_RETIRE_POLLS / 2);
    CHECK(ovl->held && mapped == 2 && ovl->missed == 1 && mock_warn_lines == 2);
    teardown(true);

    /* An unmap the window refuses: held, the image kept. */
    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    unmap_err = -ESTALE;
    mock_load_reads = 0;
    run_work();
    CHECK(ovl->held && mapped == 2);
    teardown(true);

    /* A register access refused (lost GPU after the session began): held. */
    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    enter_err = -ESTALE;
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    CHECK(ovl->held);
    teardown(true);
}

static void test_refusals_before_session(void)
{
    /* Lost GPU, no power, no display user, a full window: nothing taken. */
    setup(true);
    mock_epoch.loss = POULSBACK_EPOCH_RESET;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == -ESTALE);
    mock_epoch.loss = 0;
    mock_power_off = true;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == -EBUSY);
    mock_power_off = false;
    mock_display_get_err = -EBUSY;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == -EBUSY);
    mock_display_get_err = 0;
    map_err = -ENOSPC;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == -ENOSPC);
    map_err = 0;
    /* A module unload under way: no session starts. */
    mock_module_going = true;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == -ENODEV);
    mock_module_going = false;
    CHECK(mock_display_users == 0 && mock_power_refs == 0 && windows == 0 && mapped == 0);
    CHECK(mock_module_refs == 0);
    CHECK(mock_ovadd_writes == 0 && !ovl->held);
    /* A prepared state that never commits: unmapped at once, the session ends. */
    struct drm_plane_state *ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
    struct drm_atomic_state st = {.dev = dev, .plane = plane, .new_plane = ps};
    struct drm_crtc_state cs = current_crtc[0];
    st.crtcs[0] = &crtcs[0].base, st.old_crtc[0] = &current_crtc[0], st.new_crtc[0] = &cs;
    CHECK(plane->helper_private->atomic_check(plane, &st) == 0);
    mock_prepare_writers = 0;
    CHECK(plane->helper_private->prepare_fb(plane, ps) == 0 && mapped == 1);
    CHECK(mock_prepare_writers == 1);
    drop(ps);
    CHECK(mapped == 0 && mock_display_users == 0 && wq.count == 0);
    teardown(false);
}

static void test_oaktrail(void)
{
    setup(false);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(mock_gtt_slots == 1 && mock_gtt_inserted == 1);
    CHECK(mock_regs[0x30000 / 4] == (0x2a0000u | 1));
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_OCONFIG) & POULSBACK_OVL_OCONFIG_PIPE_B);
    CHECK(loaded(POULSBACK_OVL_OCLRC0) == 0x01000000 && loaded(POULSBACK_OVL_OCLRC1) == 0x80);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    CHECK(mock_gtt_inserted == 0 && mock_released == 1);
    /* A GTT slot refused: nothing taken. */
    mock_gtt_alloc_err = -ENOSPC;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == -ENOSPC);
    CHECK(mock_display_users == 0 && mock_power_refs == 0 && windows == 0);
    /* A source loss in the register page's gated store:
     * nothing stored, the slot and session given back. */
    mock_gtt_alloc_err = 0;
    mock_gtt_store_err = -ESTALE;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == -ESTALE);
    CHECK(mock_gtt_inserted == 0 && mock_display_users == 0 && windows == 0);
    mock_gtt_store_err = 0;
    /* The register page's entry reads back wrong: OVADD is not written, nothing is kept. */
    const unsigned writes = mock_ovadd_writes;
    mock_gtt_flip = 0x1000;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == -EIO);
    CHECK(mock_ovadd_writes == writes && mock_gtt_inserted == 0 && !ovl->held);
    CHECK(mock_display_users == 0 && mock_power_refs == 0 && windows == 0);
    mock_gtt_flip = 0;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
}

/* The VA decoder's 1920x1080 surface shown as it is (the zero-copy path): NV12, pitch
 * 2048, the chroma plane at 2,228,224 in a 3,342,336-byte BO, framebuffer 1920x1088 (the
 * coded height) with the source cropped to 1080 by src_h, 1:1 on the Q550's 1080p HDMI pipe
 * B. Admitted; the loaded image fetches 1080 luma and 540 chroma rows from the luma and
 * chroma planes' own offsets. The same fb with a 1088-row source on the 1080-row mode is
 * clipped back to 1080 by the mode's edge. */
static void test_va_surface(void)
{
    struct drm_framebuffer fb;
    struct drm_plane_state *ps;
    setup(false);
    current_crtc[1].mode = current_crtc[1].adjusted_mode =
        (struct drm_display_mode){1920, 1080, 148500};
    bos[0].size = 3342336;
    fb = (struct drm_framebuffer){.format = &nv12,
                                  .width = 1920,
                                  .height = 1088,
                                  .pitches = {2048, 2048},
                                  .offsets = {0, 2228224},
                                  .obj = {&bos[0], &bos[0]},
                                  .poulsback = true};
    ps = next_state(&fb, 1, 0, 0, 1920, 1080);
    ps->src_h = 1080 << 16;
    CHECK(commit(ps) == 0);
    ps = plane->state;
    CHECK(ps->visible && to_ovl_state(ps)->src.width == 1920 &&
          to_ovl_state(ps)->src.height == 1080 && to_ovl_state(ps)->dst.width == 1920 &&
          to_ovl_state(ps)->dst.height == 1080);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_OCONFIG) & POULSBACK_OVL_OCONFIG_PIPE_B);
    CHECK(loaded(POULSBACK_OVL_OBUF_0U) - loaded(POULSBACK_OVL_OBUF_0Y) == 2228224);
    CHECK(loaded(POULSBACK_OVL_OSTRIDE) == (2048u << 16 | 2048));
    CHECK(loaded(POULSBACK_OVL_SHEIGHT) == (540u << 16 | 1080));
    CHECK((loaded(POULSBACK_OVL_SWIDTH) & 0xffff) == 1920);
    /* BT.601 by default; COLOR_ENCODING BT.709 sets OCONFIG bit 5 (an H.264
     * stream's matrix), BT.601 again clears it. */
    CHECK(!(loaded(POULSBACK_OVL_OCONFIG) & 0x20));
    ps = next_state(&fb, 1, 0, 0, 1920, 1080);
    ps->src_h = 1080 << 16;
    ps->color_encoding = DRM_COLOR_YCBCR_BT709;
    CHECK(commit(ps) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_OCONFIG) & 0x20);
    ps = next_state(&fb, 1, 0, 0, 1920, 1080);
    ps->src_h = 1080 << 16;
    ps->color_encoding = DRM_COLOR_YCBCR_BT601;
    CHECK(commit(ps) == 0);
    mock_vblank();
    CHECK(!(loaded(POULSBACK_OVL_OCONFIG) & 0x20));
    CHECK(commit(next_state(&fb, 1, 0, 0, 1920, 1088)) == 0);
    CHECK(to_ovl_state(plane->state)->src.height == 1080 &&
          to_ovl_state(plane->state)->dst.height == 1080);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    CHECK(mapped == 0 && mock_display_users == 0 && mock_errors == 0);
    bos[0].size = 1 << 20;
    teardown(false);
}

/* DRM_IOCTL_PB_BO_DISPLAY_WAIT's release on the overlay: a frame's BO keeps
 * its display pin while shown and after the flip that replaced it, until
 * the retirement sees DOVSTA report the replacing load; only then does the
 * waiter wake. A held overlay (a load that never comes) keeps the pin, so a
 * waiter runs into its limit. */
static void test_retire_wakes_display_wait(void)
{
    setup(true);
    waited = &bos[0], waited_pins = 0, woke = woke_after_load = false;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    mock_vblank();
    CHECK(waited_pins == 1 && !woke);
    /* The same BO again: no new pin, nothing released. */
    CHECK(commit(next_state(&fbs[0], 0, 8, 8, 640, 360)) == 0);
    mock_vblank();
    CHECK(waited_pins == 1 && !woke && wq.count == 0);
    /* Replaced: still pinned at the flip and through the polls before the load. */
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 640, 360)) == 0);
    CHECK(waited_pins == 1 && !woke && mock_pending && wq.count == 1);
    mock_load_reads = 3;
    mock_reads_left = 3;
    CHECK(run_work() == 4 && woke && woke_after_load && waited_pins == 0 && mapped == 1);
    CHECK(loaded(POULSBACK_OVL_OBUF_0Y) == SZ_256K);
    mock_load_reads = 1;
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);

    /* Held: the replacing load never comes, the pin stays. */
    setup(true);
    waited = &bos[0], waited_pins = 0, woke = woke_after_load = false;
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    mock_load_stuck = true;
    run_work();
    CHECK(ovl->held && waited_pins == 1 && !woke);
    teardown(true);
    waited = NULL;
}

/* A CRTC event waits for the load; a state the client did not
 * change hides the overlay instead of refusing its pipe's commit; turning
 * the overlay off advances every queued retirement to now. */
static void test_commit_rules(void)
{
    struct drm_pending_vblank_event client = {.base = {.file_priv = &client}};
    struct drm_crtc_state cs;

    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    CHECK(mock_pending); /* no event at the check (legacy SetPlane): no wait */
    mock_vblank();
    /* An event a typed primary's latch takes before the overlay's step:
     * still waited for. */
    cs = current_crtc[0];
    cs.event = &client;
    typed_takes_events = true;
    mock_load_reads = 4;
    CHECK(commit_full(next_state(&fbs[1], 0, 0, 0, 640, 360),
                      (struct drm_crtc_state *[2]){&cs, NULL}) == 0);
    typed_takes_events = false;
    CHECK(!mock_pending);
    mock_load_reads = 1;
    run_work();
    /* A client's event: sent only after the load. */
    cs = current_crtc[0];
    cs.event = &client;
    mock_load_reads = 4;
    CHECK(commit_full(next_state(&fbs[0], 0, 0, 0, 640, 360),
                      (struct drm_crtc_state *[2]){&cs, NULL}) == 0);
    CHECK(!mock_pending && loaded(POULSBACK_OVL_OBUF_0Y) == 2 * SZ_256K);
    mock_load_reads = 1;
    run_work();
    CHECK(mapped == 1);

    /* A mode set whose dot clock the overlay refuses: the pipe's commit
     * passes, the overlay goes off; an explicit request on it is refused,
     * a new colour encoding too. */
    cs = current_crtc[0];
    cs.mode_changed = true;
    cs.adjusted_mode.crtc_clock = 350000;
    {
        struct drm_plane_state *ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
        ps->color_encoding = DRM_COLOR_YCBCR_BT709;
        CHECK(commit_full(ps, (struct drm_crtc_state *[2]){&cs, NULL}) == -EINVAL);
    }
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&cs, NULL}) == 0);
    CHECK(!ovl->on && !plane->state->visible);
    run_work();
    CHECK(mapped == 0 && mock_display_users == 0);
    CHECK(commit(next_state(&fbs[2], 0, 0, 0, 320, 180)) == -EINVAL);
    cs = current_crtc[0];
    cs.mode_changed = true;
    cs.adjusted_mode.crtc_clock = 71000;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&cs, NULL}) == 0);
    CHECK(commit(next_state(&fbs[2], 0, 0, 0, 640, 360)) == 0 && ovl->on);

    /* Held with the plane shown: a DPMS change of its pipe still commits. */
    mock_load_stuck = true;
    commit(next_state(&fbs[3], 0, 0, 0, 640, 360));
    CHECK(ovl->held);
    CHECK(commit(next_state(&fbs[3], 0, 8, 8, 640, 360)) == -EIO);
    cs = current_crtc[0];
    cs.active = false;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&cs, NULL}) == 0);
    teardown(true);

    /* A retirement waiting out its poll is done when the overlay goes off. */
    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    mock_load_reads = 50;
    mock_reads_left = 50;
    struct delayed_work *w = wq.queued[0];
    wq.count = 0;
    w->work.func(&w->work); /* the first poll: not yet, requeued with its delay */
    CHECK(wq.count == 1 && wq.delay[0] == OVL_RETIRE_POLL_MS && mapped == 2);
    mock_vblank();
    mock_load_reads = 1;
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    /* fb0's done in the off; fb1's queued by the old state's release. */
    CHECK(mapped == 1 && wq.count == 1 && wq.delay[0] == 0 && wq.queued[0] != w);
    run_work();
    CHECK(mapped == 0 && mock_display_users == 0);
    teardown(false);

    /* A retirement already running (waiting for the lock on an unordered
     * workqueue) is left to finish itself and never queued again. */
    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    w = wq.queued[0];
    wq.count = 0; /* started: no longer pending */
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    CHECK(mapped == 2 && wq.count == 1 && wq.queued[0] != w);
    w->work.func(&w->work);
    CHECK(mapped == 1 && wq.count == 1);
    run_work();
    CHECK(mapped == 0 && mock_display_users == 0);
    teardown(false);
}

/* Unload right after the shutdown's off: the plane's destruction finishes
 * every retirement still queued; nothing is left mapped or allocated. */
static void test_destroy(void)
{
    setup(false);
    commit(next_state(&fbs[0], 1, 0, 0, 640, 360));
    commit(next_state(&fbs[1], 1, 0, 0, 640, 360));
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    CHECK(wq.count >= 1 && mapped >= 1);
    teardown(false);
    CHECK(wq.count == 0 && mock_gtt_inserted == 0);

    /* The module's unload order: psb_driver_unload drains and destroys the
     * display workqueue (NULL), then the managed mode config cleanup destroys
     * the plane. */
    setup(false);
    commit(next_state(&fbs[0], 1, 0, 0, 640, 360));
    commit(next_state(&fbs[1], 1, 0, 0, 640, 360));
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    flush_workqueue(&wq);
    psb.poulsback_display_wq = NULL;
    teardown(false);
    CHECK(wq.count == 0 && mock_gtt_inserted == 0);
}

/* XRGB8888 on Poulsbo: a 960x540 frame upscaled to 1920x1080 loads
 * with the converter bypassed and neutral colour words whatever the
 * controls; wider than 960 is refused. */
static void test_rgb(void)
{
    struct drm_framebuffer fb;
    struct drm_plane_state *ps;
    struct drm_crtc_state hd;

    setup(true);
    CHECK(plane->format_count == 6 && plane->formats[5] == DRM_FORMAT_XRGB8888);
    hd = current_crtc[0];
    hd.mode = hd.adjusted_mode = (struct drm_display_mode){1920, 1080, 148500};
    hd.mode_changed = true;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&hd, NULL}) == 0);
    fb = (struct drm_framebuffer){.format = &xrgb,
                                  .width = 960,
                                  .height = 540,
                                  .pitches = {3840},
                                  .obj = {&bos[0]},
                                  .poulsback = true};
    ps = next_state(&fb, 0, 0, 0, 1920, 1080);
    plane->funcs->atomic_set_property(plane, ps, property("CONTRAST", NULL), 0x100);
    CHECK(commit(ps) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_OCMD) == 0x401 && (loaded(POULSBACK_OVL_OCONFIG) & 0x10));
    CHECK(loaded(POULSBACK_OVL_OCLRC0) == 0x01000000 && loaded(POULSBACK_OVL_OCLRC1) == 0x80);
    CHECK(loaded(POULSBACK_OVL_YRGBSCALE) == 0x80004000);
    CHECK(loaded(POULSBACK_OVL_DWINSZ) == (1080u << 16 | 1920));
    /* A YUV frame after it takes the controls again. */
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 640, 360)) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_OCLRC0) == (0x100u << 18 | 0xfb) &&
          !(loaded(POULSBACK_OVL_OCONFIG) & 0x10));
    fb.width = 962;
    fb.pitches[0] = 3904;
    CHECK(commit(next_state(&fb, 0, 0, 0, 1920, 1080)) == -EINVAL);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
    /* Oak Trail lists it too (HW-OVL-006): the Q550 panel's 960x540 frame
     * upscaled to 1280x800 on pipe A, pipe B off, loads the words measured on
     * the panel, shown clean: format 0x400, the converter bypassed beside Oak
     * Trail's output bits, neutral colour words, equal luma and chroma steps.
     * Pipe B is read under its lock, not added to the commit: here it is
     * enabled but inactive (an HDMI pipe in DPMS off), which the core would
     * warn about in a commit that may not set modes. */
    setup(false);
    CHECK(plane->format_count == 6 && plane->formats[5] == DRM_FORMAT_XRGB8888);
    current_crtc[1].active = false;
    CHECK(current_crtc[1].enable);
    fb.width = 960;
    fb.pitches[0] = 3840;
    CHECK(commit(next_state(&fb, 0, 0, 0, 1280, 800)) == 0);
    CHECK(mock_crtc_adds == 0 && mock_crtc_locks == 1);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_OCMD) == 0x401 && loaded(POULSBACK_OVL_OCONFIG) == 0x08000018);
    CHECK(loaded(POULSBACK_OVL_OSTRIDE) == 0xf00 && loaded(POULSBACK_OVL_SWIDTH) == 0x03c003c0);
    CHECK(loaded(POULSBACK_OVL_SHEIGHT) == 0x021c021c &&
          loaded(POULSBACK_OVL_DCLRKM) == 0x80ffffff);
    CHECK(loaded(POULSBACK_OVL_YRGBSCALE) == 0xac705fe0 &&
          loaded(POULSBACK_OVL_UVSCALE) == 0xac705fe0);
    CHECK(loaded(POULSBACK_OVL_OCLRC0) == 0x01000000 && loaded(POULSBACK_OVL_OCLRC1) == 0x80);
    /* 1:1 and a downscale on the panel alone. */
    CHECK(commit(next_state(&fb, 0, 160, 130, 960, 540)) == 0);
    CHECK(commit(next_state(&fb, 0, 320, 220, 640, 360)) == 0);
    /* The same 960 cap as Poulsbo's two-line case. */
    fb.width = 962;
    fb.pitches[0] = 3904;
    CHECK(commit(next_state(&fb, 0, 0, 0, 1280, 800)) == -EINVAL);
    /* Beside an active pipe B (the two-pipe FIFO split, unmeasured for RGB on
     * the panel): refused on pipe A; pipe B itself takes it (OCONFIG bit 18);
     * NV12 on pipe A beside pipe B is unchanged. */
    current_crtc[1].active = true;
    fb.width = 960;
    fb.pitches[0] = 3840;
    CHECK(commit(next_state(&fb, 0, 0, 0, 1280, 800)) == -EINVAL);
    CHECK(commit(next_state(&fb, 1, 0, 0, 1280, 800)) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_OCMD) == 0x401 && loaded(POULSBACK_OVL_OCONFIG) == 0x08040018);
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    /* Pipe B's lock contended: the check returns EDEADLK for the backoff. */
    mock_crtc_lock_deadlk = 1;
    CHECK(commit(next_state(&fb, 0, 0, 0, 1280, 800)) == -EDEADLK);
    /* A commit that turns pipe B off reads its new state: admitted, nothing
     * added beyond the commit's own CRTCs, no lock taken. */
    {
        struct drm_crtc_state off[2] = {current_crtc[0], current_crtc[1]};
        struct drm_crtc_state *both[2] = {&off[0], &off[1]};
        off[1].active = false;
        mock_crtc_adds = mock_crtc_locks = 0;
        CHECK(commit_full(next_state(&fb, 0, 0, 0, 1280, 800), both) == 0);
        CHECK(mock_crtc_adds == 0 && mock_crtc_locks == 0);
    }
    CHECK(mock_crtc_adds == 0);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
}

static void test_check(void)
{
    struct drm_plane_state *ps;
    struct drm_framebuffer fb;

    setup(true);
    /* Three planes with different chroma pitches. */
    fb = fbs[0];
    fb.format = &i420;
    fb.pitches[1] = 320, fb.pitches[2] = 384;
    fb.offsets[2] = 640 * 360 + 320 * 180;
    fb.obj[2] = fb.obj[0];
    CHECK(commit(next_state(&fb, 0, 0, 0, 640, 360)) == -EINVAL);
    fb.pitches[2] = 320;
    CHECK(commit(next_state(&fb, 0, 0, 0, 640, 360)) == 0);
    /* Not a poulsback framebuffer. */
    fb = fbs[1];
    fb.poulsback = false;
    CHECK(commit(next_state(&fb, 0, 0, 0, 640, 360)) == -EINVAL);
    /* A 4x downscale (the helper's range); 3.5x passes. */
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 160, 90)) == -ERANGE);
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 184, 104)) == 0);
    /* An odd destination is refused (test_overlay_destination_geometry_is_exact);
     * a packed format at an even one. */
    fb = fbs[2];
    fb.format = &yuyv;
    fb.pitches[0] = 1280, fb.pitches[1] = 0, fb.offsets[1] = 0;
    CHECK(commit(next_state(&fb, 0, 101, 51, 641, 361)) == -EINVAL);
    CHECK(commit(next_state(&fb, 0, 100, 50, 642, 362)) == 0);
    ps = plane->state;
    CHECK(to_ovl_state(ps)->dst.x == 100 && to_ovl_state(ps)->dst.y == 50 &&
          to_ovl_state(ps)->dst.width == 642 && to_ovl_state(ps)->dst.height == 362);
    CHECK(to_ovl_state(ps)->src.format == POULSBACK_OVERLAY_YUYV);
    /* Clipped by the mode's edge: the source follows; wholly outside: invisible, unmapped. */
    CHECK(commit(next_state(&fbs[3], 0, 1000, 600, 640, 360)) == 0);
    CHECK(to_ovl_state(plane->state)->dst.width == 280 &&
          to_ovl_state(plane->state)->src.width == 280);
    CHECK(commit(next_state(&fbs[3], 0, 1400, 900, 640, 360)) == 0);
    CHECK(!plane->state->visible && !to_ovl_state(plane->state)->image && !ovl->on);
    /* A dot clock of 340 MHz. */
    struct drm_crtc_state fast = current_crtc[0];
    fast.adjusted_mode.crtc_clock = 340000;
    ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
    CHECK(commit_full(ps, (struct drm_crtc_state *[2]){&fast, NULL}) == -EINVAL);
    run_work();
    CHECK(mapped == 0 && mock_display_users == 0);
    teardown(false);
}

/* The plane scans out exactly the destination the client asked
 * for, or refuses it before anything is mapped or loaded. The DDX paints its
 * key over the exact clip and falls back to textured on EINVAL (no key), so a
 * rounded destination would leave the key and the video one pixel apart. */
static void test_overlay_destination_geometry_is_exact(void)
{
    static const int odd[][4] = {
        {101, 50, 640, 360}, /* odd x */
        {100, 51, 640, 360}, /* odd y */
        {100, 50, 641, 360}, /* odd width */
        {100, 50, 640, 361}, /* odd height */
        {101, 51, 640, 360}, /* odd origin, even extent: the 1-pixel move */
    };
    setup(true);
    for (unsigned i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
        const unsigned loads = mock_loads;
        CHECK(commit(next_state(&fbs[0], 0, odd[i][0], odd[i][1], (u32)odd[i][2],
                                (u32)odd[i][3])) == -EINVAL);
        CHECK(mapped == 0 && windows == 0 && !ovl->on && mock_loads == loads);
    }
    /* Even rectangles keep their exact DWINPOS/DWINSZ words. */
    CHECK(commit(next_state(&fbs[0], 0, 100, 50, 640, 360)) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_DWINPOS) == (50u << 16 | 100) &&
          loaded(POULSBACK_OVL_DWINSZ) == (360u << 16 | 640));
    /* A shown overlay moved by one pixel: refused, the shown frame stays. */
    const unsigned loads = mock_loads;
    CHECK(commit(next_state(&fbs[0], 0, 101, 50, 640, 360)) == -EINVAL);
    CHECK(ovl->on && mock_loads == loads && loaded(POULSBACK_OVL_DWINPOS) == (50u << 16 | 100));
    CHECK(commit(next_state(&fbs[0], 0, 102, 50, 640, 360)) == 0);
    mock_vblank();
    CHECK(loaded(POULSBACK_OVL_DWINPOS) == (50u << 16 | 102) &&
          loaded(POULSBACK_OVL_DWINSZ) == (360u << 16 | 640));
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    mock_vblank();
    run_work();
    teardown(false);
}

/* Old plane states released by a later work, after the next commit's
 * prepare_fb mapped its image (the same BO again among them): each replaced
 * image retires only after the load that replaced it, the shown one stays. */
static void test_deferred_release(void)
{
    setup(true);
    defer_old = true;
    ndeferred = 0;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    /* fb0 twice (its first image still held by a deferred state), fb1. */
    CHECK(mapped == 3 && wq.count == 0 && ndeferred == 3);
    defer_old = false;
    for (unsigned i = 0; i < ndeferred; i++)
        drop(deferred[i]);
    ndeferred = 0;
    /* The first fb0 and fb1 images queued; the shown one stays. */
    CHECK(wq.count == 2 && mapped == 3);
    mock_load_reads = 2;
    mock_reads_left = 2;
    run_work();
    mock_load_reads = 1;
    CHECK(mapped == 1 && ovl->on && !ovl->held && mock_errors == 0);
    CHECK(loaded(POULSBACK_OVL_OBUF_0Y) == 2 * SZ_256K);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
}

/* The park after the bound pipe stopped: the overlay goes off on pipe A while
 * A runs (latched there), A stops, then the plane shows on pipe B; the park
 * names B and latches on B's vblank, the frame follows. */
static void test_park_after_bound_pipe_stopped(void)
{
    struct drm_crtc_state off;

    setup(true);
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    mock_vblank();
    off = current_crtc[0];
    off.active = false;
    unsigned before = mock_loads;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&off, NULL}) == 0);
    CHECK(!ovl->on && mock_loads == before + 1 && mock_latch[before] == 0);
    CHECK(!mock_pipe_running[0] && mock_bound_pipe == 0);
    run_work();
    CHECK(mapped == 0 && mock_display_users == 0);
    before = mock_loads;
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    mock_vblank();
    CHECK(mock_loads == before + 2 && !ovl->held);
    CHECK(mock_history[before][0] == 0 && (mock_history[before][1] & POULSBACK_OVL_OCONFIG_PIPE_B));
    CHECK(mock_latch[before] == 1 && mock_latch[before + 1] == 1 && mock_bound_pipe == 1);
    CHECK((mock_history[before + 1][0] & POULSBACK_OVL_OCMD_ENABLE) && ovl->on && ovl->pipe == 1);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
}

/* Oak Trail, a session's end refused (its GTT removal): the overlay holds with
 * its session, whose register page the GTT may still map. */
static int all_off(struct drm_device *d);
static void test_session_end_refused(void)
{
    setup(false);
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    enter_fail_after = 0;
    run_work();
    CHECK(ovl->held && ovl->active && mock_module_refs == 1);
    enter_fail_after = -1;
    /* The next master drop's island cycle ends it. */
    mock_disable_all = all_off;
    poulsback_overlay_master_drop(dev);
    mock_disable_all = NULL;
    CHECK(!ovl->held && !ovl->active && mock_module_refs == 0 && mock_cycles == 1);
    teardown(false);
}

/* poulsback_overlay_master_drop's disable: every CRTC and the plane off. */
static int all_off(struct drm_device *d)
{
    struct drm_crtc_state off[2] = {current_crtc[0], current_crtc[1]};
    (void)d;
    off[0].active = off[1].active = false;
    return commit_full(next_state(NULL, -1, 0, 0, 0, 0),
                       (struct drm_crtc_state *[2]){&off[0], &off[1]});
}
/* A pipe's disable refused for now (a display owner that cannot finish). */
static int disable_busy(struct drm_device *d)
{
    (void)d;
    return -EBUSY;
}

/* A drop that refused the due cycle: counted, its reason kept and in debugfs,
 * one info line per run of refusals (logged says whether this one wrote it). */
static void refused_as(unsigned int count, const char *reason, bool logged, int info)
{
    struct seq_file f = {.private = ovl};
    char want[64];

    CHECK(ovl->cycle && ovl->refused == count && ovl->refused_logged);
    CHECK(ovl->refused_reason && strcmp(ovl->refused_reason, reason) == 0);
    CHECK(mock_info_lines == info + logged);
    snprintf(want, sizeof(want), " refused %u reason %s\n", count, reason);
    mock_seq_len = 0;
    ovl_debugfs_fops.show(&f, NULL);
    CHECK(strstr(mock_seq, want) != NULL);
}

/* fbdev's restore after it: both pipes on again. */
static void pipes_back(void)
{
    struct drm_crtc_state on[2] = {current_crtc[0], current_crtc[1]};
    on[0].active = on[1].active = true;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&on[0], &on[1]}) == 0);
}

/* After a cycle: the island's interrupt routes from the software mask (plus a
 * route the engines changed meanwhile), pipe B's BLC event enable back with
 * its status bits kept, the table enable, GMCH and the MSVDX clock gating. */
static void island_restored(u32 added)
{
    const u32 mask = display_irqs | engine_irqs | added;
    CHECK(psb.vdc_irq_mask == mask && mock_regs[PSB_INT_ENABLE_R / 4] == mask);
    CHECK(mock_regs[PSB_INT_MASK_R / 4] == ~mask);
    CHECK(mock_regs[PIPEBSTAT / 4] == PIPE_LEGACY_BLC_EVENT_ENABLE);
    CHECK(mock_regs[PSB_PGETBL_CTL / 4] == (0x3f800000u | 1) &&
          mock_regs[0x2064 / 4] == 0x000103ff);
    CHECK(mock_gmch == (0x0130 | _PSB_GMCH_ENABLED));
    CHECK(!psb.poulsback_display_cycling && !psb.poulsback_island_lock.held);
    CHECK(!psb.poulsback_display_island_unknown && mock_cycle_woken);
    mock_cycle_woken = false;
}

/* The boot's end, for the suite: what a cycle of unknown outcome kept (the
 * closed gate, the retained overlay, the module reference) let go. */
static void forget_unknown(void)
{
    /* System sleep refused too (gma_system_prepare). */
    CHECK(psb.poulsback_display_cycling && ovl->island_unknown && mock_module_refs > 0);
    CHECK(psb.poulsback_display_island_unknown && mock_cycle_woken);
    mock_cycle_woken = false;
    psb.poulsback_display_cycling = false;
    psb.poulsback_display_island_unknown = false;
    ovl->island_unknown = false;
    mock_module_refs--;
}

/* Overlay use on HDMI, the client gone: a cycle is due. */
static void used_on_hdmi(void)
{
    setup(false);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    CHECK(ovl->cycle);
}

/* The cycle's own refusals and checks. Refused for now (a display user that
 * does not leave, such as a hotplug work waiting for the drop's locks; the
 * HDMI work running; pipe B on; system sleep): nothing touched, no error, the
 * cycle due at the next drop. Failed (the GTT root not the loaded one before,
 * GMCH or the table not back after, the panel's delay not over): an error
 * line, the interrupt routes back, not retried. */
static void test_island_window(void)
{
    unsigned int k;

    mock_disable_all = all_off;

    /* A route the MSVDX opened during the window is kept, and its pending
     * events serviced under the islands' lock with the SGX's. */
    used_on_hdmi();
    mock_route_change = 1;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && ovl->cycles == 1 && mock_errors == 0);
    CHECK(strcmp(mock_cycle_log, "HgisbDUGgvmrhap") == 0);
    island_restored(_PSB_IRQ_MSVDX_FLAG);
    pipes_back();
    teardown(false);

    /* A hotplug work holding a display user, blocked on connection_mutex
     * under the drop: the drain gives up after 100 ms, no sync cancel; the
     * work completes after the drop and the next drop cycles. */
    used_on_hdmi();
    CHECK(gma_display_get(dev) == 0);
    ktime_t start = mock_now;
    int info = mock_info_lines;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && ovl->cycle && mock_errors == 0 && strcmp(mock_cycle_log, "ap") == 0);
    refused_as(1, "display-users", true, info);
    CHECK(mock_now - start >= 100 * 1000000 && mock_now - start < 200 * 1000000);
    CHECK(!psb.poulsback_display_cycling && gma_display_get(dev) == 0);
    gma_display_put(dev);
    gma_display_put(dev); /* the work completes */
    pipes_back();
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && !ovl->cycle && ovl->cycles == 1);
    /* The cycle ran: the next refusal logs again. */
    CHECK(ovl->refused == 1 && !ovl->refused_reason && !ovl->refused_logged);
    island_restored(0);
    pipes_back();
    teardown(false);

    /* GEM bindings and display owners stay: no wait for them. */
    used_on_hdmi();
    psb.poulsback_display_users += 2;
    psb.poulsback_display_bindings = 1;
    psb.poulsback_display_owners[1] = &psb;
    start = mock_now;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && mock_now == start);
    psb.poulsback_display_users -= 2;
    pipes_back();
    teardown(false);

    /* The HDMI work running (past the gate): refused, then cycled. */
    used_on_hdmi();
    mock_hdmi_busy = 1;
    info = mock_info_lines;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && ovl->cycle && mock_errors == 0 && strcmp(mock_cycle_log, "ap") == 0);
    refused_as(1, "hdmi-work", true, info);
    CHECK(psb.vdc_irq_mask == (display_irqs | engine_irqs) && mock_regs[PIPEBSTAT / 4] == 0x202);
    mock_hdmi_busy = 0;
    pipes_back();
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && !ovl->cycle);
    pipes_back();
    teardown(false);

    /* Pipe B still on, or system sleep prepared: refused, logged once for
     * the run, then a pipe's disable refused. */
    used_on_hdmi();
    mock_regs[PIPEBCONF / 4] = PIPEACONF_ENABLE;
    info = mock_info_lines;
    poulsback_overlay_master_drop(dev);
    mock_regs[PIPEBCONF / 4] = 0;
    CHECK(mock_cycles == 0 && ovl->cycle && mock_errors == 0 && strcmp(mock_cycle_log, "ap") == 0);
    refused_as(1, "pipe-b-on", true, info);
    pipes_back();
    psb.poulsback_sleep_prepared = true;
    mock_display_get_err = 0;
    poulsback_overlay_master_drop(dev);
    psb.poulsback_sleep_prepared = false;
    CHECK(mock_cycles == 0 && ovl->cycle && mock_errors == 0);
    refused_as(2, "system-sleep", false, info + 1);
    pipes_back();
    mock_disable_all = disable_busy;
    poulsback_overlay_master_drop(dev);
    mock_disable_all = all_off;
    CHECK(mock_cycles == 0 && mock_errors == 0);
    refused_as(3, "pipe-disable", false, info + 1);
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && !ovl->cycle && !ovl->refused_reason);
    pipes_back();
    teardown(false);

    /* The GTT root not the loaded one: nothing masked or cycled. */
    used_on_hdmi();
    mock_regs[PSB_PGETBL_CTL / 4] = 0x3f000000u | 1;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && !ovl->cycle && mock_errors == 1 &&
          strcmp(mock_cycle_log, "Hghap") == 0);
    CHECK(psb.vdc_irq_mask == (display_irqs | engine_irqs));
    mock_regs[PSB_PGETBL_CTL / 4] = 0x3f800000u | 1;
    pipes_back();
    teardown(false);

    /* Past the power boundary: GMCH not back after the
     * island's power-up (case 0), the power-up (1) or the power-down (2)
     * failing. The island's state is unknown: no restore, no display
     * interrupt source, PIPESTAT write, SGX service, HDMI line or probe; the
     * gate stays closed, the overlay is retained and the module pinned. */
    for (k = 0; k < 3; k++) {
        static const char *const logs[3] = {"HgisbDUGg", "HgisbDU", "HgisbD"};
        u32 pipestat;

        used_on_hdmi();
        mock_gmch_sticky = k == 0;
        mock_up_err = k == 1 ? -EIO : 0;
        mock_cycle_err = k == 2 ? -EIO : 0;
        pipestat = mock_regs[PIPEBSTAT / 4];
        poulsback_overlay_master_drop(dev);
        mock_up_err = mock_cycle_err = 0;
        CHECK(mock_cycles == 1 && ovl->cycles == 0 && mock_errors == 2 && !ovl->cycle);
        CHECK(strcmp(mock_cycle_log, logs[k]) == 0);
        CHECK(psb.vdc_irq_mask == engine_irqs && mock_regs[PIPEBSTAT / 4] == pipestat);
        CHECK(!(mock_regs[PSB_INT_ENABLE_R / 4] & display_irqs));
        CHECK(psb.poulsback_display_cycling && gma_display_get(dev) == -EBUSY);
        CHECK(poulsback_overlay_retained(dev) && mock_module_refs == 1 && !mock_reopen_gated);
        forget_unknown();
        teardown(false);
    }

    /* The panel's power-cycle delay never over: the island stays on. */
    used_on_hdmi();
    mock_regs[PP_STATUS / 4] = PP_CYCLE_DELAY_ACTIVE;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && mock_errors == 1 && strcmp(mock_cycle_log, "Hgisbhap") == 0);
    mock_regs[PP_STATUS / 4] = 0;
    CHECK(psb.vdc_irq_mask == (display_irqs | engine_irqs));
    CHECK(mock_regs[PSB_INT_ENABLE_R / 4] == (display_irqs | engine_irqs));
    /* the island stayed on, the video's override bits set before the waits kept (as after a
     * cycle: a boot meanwhile relies on them) */
    CHECK(mock_regs[0x2064 / 4] == 0x000103ff);
    CHECK(!psb.poulsback_display_cycling && !psb.poulsback_display_island_unknown);
    pipes_back();
    teardown(false);

    /* Scanout or the panel not stopped: the same, the island never down. */
    used_on_hdmi();
    mock_blank_err = -ETIMEDOUT;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && mock_errors == 1 && strcmp(mock_cycle_log, "Hgisbhap") == 0);
    CHECK(psb.vdc_irq_mask == (display_irqs | engine_irqs));
    CHECK(mock_regs[PSB_INT_ENABLE_R / 4] == (display_irqs | engine_irqs));
    CHECK(!psb.poulsback_display_cycling && !psb.poulsback_display_island_unknown);
    pipes_back();
    teardown(false);

    /* The registers not back after the island (a panel wait over): the SGX
     * already routed and serviced under the islands' lock, which is free now;
     * the display sources, HDMI line and gate stay shut, the island's state
     * unknown. */
    used_on_hdmi();
    mock_restore_err = -ETIMEDOUT;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && mock_errors == 2 && strcmp(mock_cycle_log, "HgisbDUGgvr") == 0);
    CHECK(psb.vdc_irq_mask == engine_irqs && mock_regs[PSB_INT_ENABLE_R / 4] == engine_irqs);
    CHECK(mock_regs[PSB_INT_MASK_R / 4] == ~engine_irqs && !psb.poulsback_island_lock.held);
    CHECK(psb.poulsback_display_cycling && gma_display_get(dev) == -EBUSY);
    CHECK(poulsback_overlay_retained(dev) && mock_module_refs == 1 && !mock_reopen_gated);
    forget_unknown();
    teardown(false);

    /* An unmap the window refuses (Oak Trail): held with the image kept and
     * a cycle due; the cycle's reset tries it once, keeps it again (held,
     * due), and the next drop's cycle unmaps it. */
    setup(false);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    unmap_err = -ESTALE;
    mock_load_reads = 0;
    run_work();
    CHECK(ovl->held && ovl->cycle && mapped == 2 && !list_empty(&ovl->kept));
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && ovl->held && ovl->cycle && !list_empty(&ovl->kept));
    unmap_err = 0;
    pipes_back();
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 2 && !ovl->held && !ovl->cycle && list_empty(&ovl->kept) && mapped == 0);
    CHECK(!ovl->active && mock_module_refs == 0);
    pipes_back();
    teardown(false);

    /* Another Oak Trail board: no cycle, nothing turned off. */
    used_on_hdmi();
    mock_q550 = false;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && ovl->cycle && mock_pipe_running[1]);
    teardown(false);

    mock_disable_all = NULL;
}

/* The master's drop on Oak Trail: after overlay use (or held, or stuck) every
 * CRTC off, the display island cycled once, every pipe's next mode set a full
 * one and the overlay reset; without use, or on Poulsbo, nothing. */
static void test_island_cycle(void)
{
    mock_disable_all = all_off;

    /* No load since the module's load: nothing, not even the disable. */
    setup(false);
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && mock_display_users == 0 && mock_pipe_running[0]);
    teardown(false);

    /* Poulsbo: never. */
    setup(true);
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && mock_pipe_running[0] && mock_pipe_running[1]);
    teardown(false);

    /* A video on HDMI, the client gone: the CRTCs off (after one backoff),
     * one cycle with no pipe running, the next mode sets full ones. A second
     * drop without use since does nothing. */
    setup(false);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    CHECK(ovl->cycle && !ovl->active);
    crtcs[0].programmed = crtcs[1].programmed = true;
    mock_disable_deadlk = 1;
    mock_blank_delay = 3;
    unsigned backoffs = (unsigned)mock_backoffs;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_blank_delay == 0); /* the panel rest waited out the blank's delay */
    CHECK(mock_cycles == 1 && mock_cycle_running == 0 && (unsigned)mock_backoffs == backoffs + 1);
    CHECK(!mock_pipe_running[0] && !mock_pipe_running[1]);
    CHECK(!crtcs[0].programmed && !crtcs[1].programmed);
    CHECK(!ovl->cycle && ovl->cycles == 1 && mock_errors == 0 && mock_display_users == 0);
    CHECK(mock_acquire_open == 0);
    /* The real cycle's order: HDMI gated, GMCH read, the display sources
     * masked and the handler waited out, save, scanout and panel off, the
     * island off and on, the table and GMCH written and read back, SGX
     * serviced, restore, HDMI open again. */
    CHECK(strcmp(mock_cycle_log, "HgisbDUGgvrhap") == 0);
    island_restored(0);
    pipes_back();
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && mock_pipe_running[0]);
    teardown(false);

    /* Stuck: refused until the drop; after the cycle shown again, its
     * buffer status right. */
    setup(false);
    mock_ocbuf_stuck = true;
    for (int i = 0; i < 5; i++)
        commit(next_state(&fbs[i % 2], 1, 0, 0, 640, 360));
    CHECK(ovl->stuck && !ovl->on);
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == -EIO);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    poulsback_overlay_master_drop(dev);
    /* The info line, and the first cycle's evidence line. */
    CHECK(mock_cycles == 1 && !ovl->stuck && ovl->ocbuf_run == 0 && mock_info_lines == 2);
    pipes_back();
    for (int i = 0; i < 5; i++)
        CHECK(commit(next_state(&fbs[i % 2], 1, 0, 0, 640, 360)) == 0);
    CHECK(ovl->on && !ovl->stuck && ovl->ocbuf == 2);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    mock_ocbuf_stuck = true; /* the count of the stuck loads stays */
    teardown(false);

    /* Held (a load that never came): its images kept and the module with
     * them until the drop; then unmapped, the session ended, the overlay
     * usable again. */
    setup(false);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    mock_load_stuck = true;
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == -EIO);
    CHECK(ovl->held && ovl->active && mock_module_refs == 1);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    CHECK(ovl->held && mapped == 2 && mock_module_refs == 1);
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && !ovl->held && !ovl->active && !ovl->on);
    CHECK(mapped == 0 && mock_module_refs == 0 && mock_display_users == 0);
    pipes_back();
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 640, 360)) == 0);
    CHECK(ovl->on && !ovl->held && ovl->pipe == 0);
    mock_vblank();
    CHECK(tables_loaded());
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    teardown(false);

    /* A cycle that fails: an error line, not retried at the next drop; the
     * display refused other than for system sleep (the gate closed for good after a
     * cycle of unknown outcome): nothing, no refusal counted. */
    setup(false);
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    mock_display_get_err = -EBUSY;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 0 && ovl->cycle && mock_pipe_running[0]);
    CHECK(ovl->refused == 0 && !ovl->refused_reason);
    mock_display_get_err = 0;
    mock_cycle_err = -EIO;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && mock_errors == 2 && !ovl->cycle && ovl->cycles == 0);
    mock_cycle_err = 0;
    forget_unknown();
    pipes_back();
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1);
    /* The overlay still on after the disable: refused, never cycled. */
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    mock_disable_all = NULL;
    poulsback_overlay_master_drop(dev);
    CHECK(mock_cycles == 1 && mock_errors == 3 && ovl->on && !ovl->cycle);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    teardown(false);
}

/* DOVSTA's buffer bits against the loaded image's. On Oak Trail the first
 * shown load they disagree with holds the overlay (the Q550's stuck state):
 * the clients' next commits are refused, so they show their video another
 * way, and the overlay stays off for the boot. On Poulsbo it is counted and
 * logged once a session. */
/* Oak Trail: the image back to off and every module reference, mapping and
 * pin returned once the client disables, with a stuck overlay. */
static void expect_stuck_end(int errors)
{
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    CHECK(ovl->stuck && !ovl->held && !ovl->on && !ovl->active && mock_errors == errors);
    CHECK((loaded(POULSBACK_OVL_OCMD) & POULSBACK_OVL_OCMD_ENABLE) == 0);
    CHECK(mapped == 0 && mock_module_refs == 0);
}

static void test_ocbuf_mismatch(void)
{
    struct drm_pending_vblank_event client = {.base = {.file_priv = &client}};
    struct drm_crtc_state cs;

    /* Seen by the next show's wait: buffer 0 reads 0 as stuck does, so the
     * buffer-1 loads disagree; the second in a row sets stuck, and that
     * show's image goes off at once. */
    setup(false);
    mock_ocbuf_stuck = true;
    for (int i = 0; i < 4; i++)
        CHECK(commit(next_state(&fbs[i % 2], 1, 0, 0, 640, 360)) == 0);
    CHECK(!ovl->stuck && ovl->ocbuf == 1 && ovl->on);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(ovl->stuck && !ovl->held && ovl->ocbuf == 2 && mock_errors == 1 && !ovl->on);
    CHECK((loaded(POULSBACK_OVL_OCMD) & POULSBACK_OVL_OCMD_ENABLE) == 0);
    unsigned before = mock_ovadd_writes;
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == -EIO);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 320, 180)) == -EIO);
    {
        /* prepare_fb refuses on its own as well. */
        struct drm_plane_state *ps = next_state(&fbs[1], 1, 0, 0, 640, 360);
        ps->visible = true;
        CHECK(plane->helper_private->prepare_fb(plane, ps) == -EIO);
        drop(ps);
    }
    CHECK(mock_ovadd_writes == before);
    struct seq_file f = {.private = ovl};
    mock_seq_len = 0;
    ovl_debugfs_fops.show(&f, NULL);
    CHECK(strstr(mock_seq, " stuck 1") != NULL && strstr(mock_seq, " ocbuf 2 ") != NULL);
    /* The disable writes nothing more: the engine is already off. */
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    CHECK(mock_ovadd_writes == before);
    run_work();
    CHECK(!ovl->active && mapped == 0 && mock_module_refs == 0 && !ovl->held);
    teardown(false);

    /* One mismatch alone, then a buffer-1 load that agrees: never stuck. */
    setup(false);
    mock_ocbuf_stuck = true;
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    mock_ocbuf_stuck = false;
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    mock_ocbuf_stuck = true;
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(ovl->ocbuf == 2 && !ovl->stuck && ovl->on && mock_errors == 0);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    teardown(false);

    /* Seen by the retire worker: the plane stays on until the client's
     * next commit, which is refused; its disable turns the engine off. */
    setup(false);
    mock_ocbuf_stuck = true;
    for (int i = 0; i < 2; i++) {
        CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
        CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
        run_work();
    }
    CHECK(ovl->stuck && ovl->on && ovl->ocbuf == 2 && mock_errors == 1);
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 320, 180)) == -EIO); /* its image kept */
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == -EIO);
    before = mock_ovadd_writes;
    expect_stuck_end(1);
    CHECK(mock_ovadd_writes == before + 1);
    teardown(false);

    /* Seen by a client event's wait, which waits for the commit's own load. */
    setup(false);
    mock_ocbuf_stuck = true;
    for (int i = 0; i < 4; i++) {
        cs = current_crtc[1];
        cs.event = &client;
        CHECK(commit_full(next_state(&fbs[(i + 1) % 2], 1, 0, 0, 640, 360),
                          (struct drm_crtc_state *[2]){NULL, &cs}) == 0);
    }
    CHECK(ovl->stuck && !ovl->on && ovl->ocbuf == 2 && mock_errors == 1);
    expect_stuck_end(1);
    teardown(false);

    setup(true);
    mock_ocbuf_stuck = true;
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 640, 360)) == 0);
    run_work();
    CHECK(ovl->ocbuf >= 1 && mock_warn_lines == 1 && !ovl->held && !ovl->stuck && ovl->on);
    mock_seq_len = 0;
    f.private = ovl;
    ovl_debugfs_fops.show(&f, NULL);
    CHECK(strstr(mock_seq, " stuck 0") != NULL);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    CHECK(!ovl->active);
    /* A new session logs again. */
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 640, 360)) == 0);
    CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
    CHECK(mock_warn_lines == 2);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    teardown(false);
}

/* A missed load (measured: an overlay park on the Q550's HDMI pipe
 * B, the pipe running, not seen in 100 ms) is logged and written once more;
 * only a rewrite missed again holds. The log line comes at the 1st, 2nd, 4th
 * ... miss; a retirement past its polls rewrites as the waits do. */
static void test_missed_load(void)
{
    setup(false);
    mock_regs[PIPEBCONF / 4] = PIPEACONF_ENABLE;
    mock_regs[PIPEBFRAMEHIGH / 4] = 0x12;
    mock_regs[PIPEBFRAMEPIXEL / 4] = 0x34u << 24;
    mock_lost_writes = 1;
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(ovl->on && ovl->pipe == 1 && !ovl->held && mock_errors == 0);
    CHECK(ovl->missed == 1 && mock_warn_lines == 1 && ovl->rewritten == 2 && ovl->written == 3);
    CHECK(mock_ovadd_writes == 3 && mock_loads >= 1 && mock_history[0][0] == 0);
    CHECK(ovl->write_frame == (0x12u << 8 | 0x34u));
    CHECK(mock_now >= 100000000 && mock_now < 102000000);
    /* Four more single misses, each seen by the next show's wait: logged at
     * the 2nd and 4th, never held. */
    for (int i = 1; i <= 4; i++) {
        mock_lost_writes = 1;
        CHECK(commit(next_state(&fbs[i % 2], 1, 0, 0, 640, 360)) == 0);
        CHECK(commit(next_state(&fbs[(i + 1) % 2], 1, 0, 0, 640, 360)) == 0);
    }
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    CHECK(!ovl->on && !ovl->held && ovl->missed == 5 && mock_warn_lines == 3 && mock_errors == 0);
    run_work();
    CHECK(mapped == 0);
    /* A write and its rewrite both lost: held, the second miss logged too. */
    commit(next_state(&fbs[0], 1, 0, 0, 640, 360));
    mock_lost_writes = 2;
    commit(next_state(&fbs[1], 1, 0, 0, 640, 360));
    CHECK(commit(next_state(&fbs[2], 1, 0, 0, 640, 360)) == 0);
    CHECK(ovl->held && mock_errors == 1 && ovl->missed == 6 && mock_warn_lines == 4);
    teardown(true);

    /* The retirement of a replaced image past its polls: one rewrite, then
     * the image unmapped, nothing held. */
    setup(false);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    mock_lost_writes = 1;
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    CHECK(mapped == 2);
    CHECK(run_work() > OVL_RETIRE_POLLS && !ovl->held && mapped == 1);
    CHECK(ovl->missed == 1 && mock_warn_lines == 1 && mock_errors == 0);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);

    /* A 16-bit frame counter (Cedarview) is the high register alone. */
    setup(false);
    ops.max_vblank_count = PIPE_FRAME_HIGH_MASK;
    mock_regs[PIPEBCONF / 4] = PIPEACONF_ENABLE;
    mock_regs[PIPEBFRAMEHIGH / 4] = 0xff12;
    commit(next_state(&fbs[0], 1, 0, 0, 640, 360));
    CHECK(ovl->write_frame == 0xff12);
    /* A lost load's frames, over the counter's wrap. */
    mock_lost_writes = 1;
    commit(next_state(&fbs[1], 1, 0, 0, 640, 360));
    mock_regs[PIPEBFRAMEHIGH / 4] = 5;
    commit(next_state(&fbs[0], 1, 0, 0, 640, 360));
    CHECK(strstr(mock_logged, "frame 5, 243 since the write") != NULL);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
}

/* A show whose load the client's event waits for and which fails
 * (a write and its rewrite both missed) holds the overlay and returns the
 * failure with its CRTC, which the tail puts on the event's out-fence (or on
 * the typed latch record's event); a load that completes returns 0. */
static void test_overlay_out_fence_result(void)
{
    struct drm_pending_vblank_event client = {.base = {.file_priv = &client}};
    struct drm_crtc_state cs;

    setup(false);
    mock_regs[PIPEBCONF / 4] = PIPEACONF_ENABLE;
    cs = current_crtc[1];
    cs.event = &client;
    CHECK(commit_full(next_state(&fbs[0], 1, 0, 0, 640, 360),
                      (struct drm_crtc_state *[2]){NULL, &cs}) == 0);
    CHECK(last_on_result == 0 && !ovl->held);
    run_work();
    for (int typed = 0; typed < 2; typed++) {
        cs = current_crtc[1];
        cs.event = &client;
        typed_takes_events = typed;
        mock_lost_writes = 2;
        CHECK(commit_full(next_state(&fbs[1 - typed], 1, 0, 0, 640, 360),
                          (struct drm_crtc_state *[2]){NULL, &cs}) == 0);
        typed_takes_events = false;
        CHECK(last_on_result < 0 && last_on_crtc == &crtcs[1].base && ovl->held);
        if (!typed) {
            teardown(true);
            setup(false);
            mock_regs[PIPEBCONF / 4] = PIPEACONF_ENABLE;
            CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
            run_work();
        }
    }
    teardown(true);
}

/* A show on a pipe whose typed owner is held (its stop unconfirmed)
 * writes nothing: commit_on returns the refusal with that CRTC for
 * the client's event, the overlay stays off and is not held itself, and a
 * show once the pipe is no longer held loads as before. */
static void test_overlay_held_pipe(void)
{
    int warns, errors;
    unsigned writes;
    setup(false);
    mock_regs[PIPEBCONF / 4] = PIPEACONF_ENABLE;
    mock_pipe_held[1] = true;
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(last_on_result == -EIO && last_on_crtc == &crtcs[1].base);
    CHECK(!ovl->on && !ovl->held);
    mock_pipe_held[1] = false;
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    CHECK(last_on_result == 0 && ovl->on && !ovl->held);
    run_work();
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
    /* A pipe that a refused mode left off is no pipe to load on either: nothing is written, the
     * show is refused, and the overlay is not held for the boot. */
    setup(false);
    crtcs[1].mode_failed = true;
    writes = mock_ovadd_writes;
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(last_on_result == -EIO && last_on_crtc == &crtcs[1].base);
    CHECK(!ovl->on && !ovl->held && mock_ovadd_writes == writes);
    crtcs[1].mode_failed = false;
    mock_regs[PIPEBCONF / 4] = PIPEACONF_ENABLE;
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    CHECK(last_on_result == 0 && ovl->on && !ovl->held);
    run_work();
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
    /* The pipe becomes held while the overlay shows on it (a flip's failed
     * store): the next show is refused and the overlay is held with it, so
     * the shown image is kept, not released while current. */
    setup(false);
    mock_regs[PIPEBCONF / 4] = PIPEACONF_ENABLE;
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(last_on_result == 0 && ovl->on);
    run_work();
    warns = mock_warnings;
    errors = mock_errors;
    mock_pipe_held[1] = true;
    CHECK(commit(next_state(&fbs[1], 1, 0, 0, 640, 360)) == 0);
    CHECK(last_on_result == -EIO && ovl->held && mock_errors == errors + 1);
    CHECK(mock_warnings == warns);
    mock_pipe_held[1] = false;
    teardown(true);
    /* The overlay turned off (FB_ID 0) once its pipe is held: no off
     * write, no load wait on that pipe; the overlay is held with it. */
    setup(false);
    mock_regs[PIPEBCONF / 4] = PIPEACONF_ENABLE;
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == 0);
    CHECK(last_on_result == 0 && ovl->on);
    run_work();
    mock_pipe_held[1] = true;
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    CHECK(ovl->held && ovl->on);
    CHECK(last_off_result == -EIO && last_off_crtc == &crtcs[1].base && last_on_result == 0);
    mock_pipe_held[1] = false;
    teardown(true);
}

/* An off whose load never comes holds the overlay and is reported for the CRTC it was on, once: a
 * later off writes and reports nothing. The show of the same commit, a mode set's or one on the
 * other pipe, finds the overlay held and is reported for its own CRTC. */
static void test_off_failure(void)
{
    enum { OFF, MODE_SET, OTHER_PIPE, CASES };
    struct drm_crtc_state modeset;
    unsigned writes;

    for (int k = 0; k < CASES; k++) {
        setup(true);
        CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
        CHECK(last_off_result == 0 && last_on_result == 0 && ovl->on);
        run_work();
        mock_vblank();
        /* The off's load and its rewrite. */
        mock_lost_writes = 2;
        modeset = current_crtc[0];
        modeset.mode_changed = true;
        CHECK(commit_full(k == OFF ? next_state(NULL, -1, 0, 0, 0, 0)
                                   : next_state(&fbs[1], k == OTHER_PIPE, 0, 0, 640, 360),
                          k == MODE_SET ? (struct drm_crtc_state *[2]){&modeset, NULL} : NULL) ==
              0);
        CHECK(ovl->held && last_off_result < 0 && last_off_crtc == &crtcs[0].base);
        if (k == OFF)
            CHECK(last_on_result == 0);
        else
            CHECK(last_on_result == -EIO && last_on_crtc == &crtcs[k == OTHER_PIPE].base);
        writes = mock_ovadd_writes;
        CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
        CHECK(last_off_result == 0 && last_on_result == 0 && mock_ovadd_writes == writes);
        teardown(true);
    }
}

/* COLOR_RANGE (HW-OVL-005), on both chips: full range is refused on a shown
 * image (the shown frame kept, nothing loaded), also when the client changes
 * only the range in its pipe's mode set; limited range shows the same register
 * image as before. XRGB8888 does not pass the converter: either range loads the
 * same register image. A state that shows nothing takes full range (a pipe in DPMS
 * off, whose DPMS on or mode set then hides the overlay, no framebuffer), and
 * the last master's close returns it to limited. */
static void test_color_range(void)
{
    struct drm_file last = {.was_master = true};
    unsigned char image[sizeof(mock_loaded)];
    struct drm_framebuffer rgb = {.format = &xrgb,
                                  .width = 640,
                                  .height = 360,
                                  .pitches = {2560},
                                  .obj = {&bos[1]},
                                  .poulsback = true};
    struct drm_crtc_state modeset;
    struct drm_plane_state *ps;
    unsigned writes;

    for (int chip = 0; chip < 2; chip++) {
        setup(chip == 0);
        CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == 0);
        mock_vblank();
        memcpy(image, mock_loaded, sizeof(image));
        writes = mock_ovadd_writes;
        ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
        ps->color_range = DRM_COLOR_YCBCR_FULL_RANGE;
        CHECK(commit(ps) == -EINVAL);
        modeset = current_crtc[0];
        modeset.mode_changed = true;
        ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
        ps->color_range = DRM_COLOR_YCBCR_FULL_RANGE;
        CHECK(commit_full(ps, (struct drm_crtc_state *[2]){&modeset, NULL}) == -EINVAL);
        CHECK(plane->state->visible && mock_ovadd_writes == writes &&
              plane->state->color_range == DRM_COLOR_YCBCR_LIMITED_RANGE);
        /* Two loads, so OCMD selects the same buffer as the image's. */
        for (int load = 0; load < 2; load++) {
            ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
            ps->color_range = DRM_COLOR_YCBCR_LIMITED_RANGE;
            CHECK(commit(ps) == 0);
            mock_vblank();
        }
        CHECK(mock_ovadd_writes > writes && !memcmp(image, mock_loaded, sizeof(image)));
        /* Beside pipe B Oak Trail's panel takes no RGB. Two loads apart, the same buffer. */
        current_crtc[1].active = false;
        for (int load = 0; load < 3; load++) {
            ps = next_state(&rgb, 0, 0, 0, 640, 360);
            ps->color_range = load ? DRM_COLOR_YCBCR_FULL_RANGE : DRM_COLOR_YCBCR_LIMITED_RANGE;
            CHECK(commit(ps) == 0);
            mock_vblank();
            if (!load)
                memcpy(image, mock_loaded, sizeof(image));
        }
        CHECK(plane->state->fb == &rgb && plane->state->color_range == DRM_COLOR_YCBCR_FULL_RANGE &&
              !memcmp(image, mock_loaded, sizeof(image)));
        /* The YUV image after it is refused in the range that stayed. */
        CHECK(commit(next_state(&fbs[0], 0, 0, 0, 640, 360)) == -EINVAL);
        /* Full range on a pipe in DPMS off shows nothing and is taken; the pipe's DPMS on and a
         * mode set then hide the overlay instead of failing, and load nothing. */
        modeset = current_crtc[0];
        modeset.active = false;
        CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&modeset, NULL}) == 0);
        run_work();
        ps = next_state(&fbs[0], 0, 0, 0, 640, 360);
        ps->color_range = DRM_COLOR_YCBCR_FULL_RANGE;
        writes = mock_ovadd_writes;
        CHECK(commit(ps) == 0 && !plane->state->visible && mock_ovadd_writes == writes);
        modeset = current_crtc[0];
        modeset.active = true;
        CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&modeset, NULL}) == 0);
        CHECK(!plane->state->visible && mock_ovadd_writes == writes);
        modeset = current_crtc[0];
        modeset.mode_changed = true;
        CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&modeset, NULL}) == 0);
        CHECK(!plane->state->visible && !ovl->on && mock_ovadd_writes == writes);
        ps = next_state(NULL, 0, 0, 0, 0, 0);
        ps->color_range = DRM_COLOR_YCBCR_FULL_RANGE;
        CHECK(commit(ps) == 0 && !ovl->on);
        mock_atomic_commit = master_gone_commit;
        poulsback_overlay_master_gone(dev, &last);
        CHECK(plane->state->color_range == DRM_COLOR_YCBCR_LIMITED_RANGE);
        run_work();
        teardown(false);
    }
}

/* A held overlay refuses every commit on it the client made, a property
 * alone or the same framebuffer again, and still hides for its pipe's mode
 * set. */
static void test_held_commits(void)
{
    struct drm_plane_state *ps;
    struct drm_crtc_state modeset;

    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    mock_load_stuck = true;
    run_work();
    CHECK(ovl->held && plane->state->visible);
    ps = next_state(&fbs[1], 0, 0, 0, 640, 360);
    CHECK(plane->funcs->atomic_set_property(plane, ps, property("CONTRAST", NULL), 0x50) == 0);
    CHECK(commit(ps) == -EIO);
    CHECK(commit(next_state(&fbs[1], 0, 0, 0, 640, 360)) == -EIO);
    modeset = current_crtc[0];
    modeset.mode_changed = true;
    unsigned writes = mock_ovadd_writes;
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&modeset, NULL}) == 0);
    CHECK(!plane->state->visible && mock_ovadd_writes == writes && mapped == 2);
    teardown(true);
}

/* The unload's retention: an overlay off with its session ended lets the
 * device go; a session still active or a held overlay keeps it. The
 * destruction with the overlay still on (a shutdown commit that failed)
 * holds it: page, window and image kept, nothing written, no WARN. With the
 * overlay off and its session still active (an image retiring) the
 * destruction ends the session, or keeps everything when that hold comes
 * from inside it (the image's unmap refused). */
static void test_unload(void)
{
    setup(false);
    CHECK(!poulsback_overlay_retained(dev));
    commit(next_state(&fbs[0], 1, 0, 0, 640, 360));
    CHECK(poulsback_overlay_retained(dev));
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    CHECK(poulsback_overlay_retained(dev)); /* the image still retires */
    run_work();
    CHECK(!poulsback_overlay_retained(dev));
    teardown(false);
    /* No CRTC: the mode config never existed. */
    dev->mode_config.num_crtc = 0;
    CHECK(!poulsback_overlay_retained(dev));

    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    mock_vblank();
    unsigned writes = mock_ovadd_writes;
    mock_errors = 0;
    plane->funcs->destroy(plane);
    plane = NULL;
    CHECK(ovl->held && mock_errors == 1 && mock_ovadd_writes == writes);
    CHECK(mapped == 1 && windows == 1 && mock_display_users == 1 && mock_power_refs == 1);
    teardown(true);

    /* Held at the destruction with a retirement still armed: the retirement is
     * cancelled, its image kept, and the session keeps the module. */
    setup(true);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    mock_vblank();
    mock_load_stuck = true;
    commit(next_state(&fbs[1], 0, 0, 0, 640, 360));
    /* Its first poll finds the load not seen: queued again after a delay,
     * which no workqueue flush waits for. */
    struct delayed_work *w = wq.queued[0];
    wq.count = 0;
    w->work.func(&w->work);
    CHECK(wq.count == 1 && wq.delay[0] > 0 && !ovl->held && mock_module_refs == 1);
    plane->funcs->destroy(plane);
    plane = NULL;
    CHECK(ovl->held && wq.count == 0 && list_empty(&ovl->retiring) && mapped == 2);
    teardown(true);

    for (int refused = 0; refused < 2; refused++) {
        setup(true);
        commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
        mock_vblank();
        commit(next_state(NULL, -1, 0, 0, 0, 0));
        CHECK(ovl->active && !ovl->on && !ovl->held && wq.count == 1 && mapped == 1);
        if (!refused) {
            teardown(false);
            continue;
        }
        unmap_err = -EIO;
        plane->funcs->destroy(plane);
        plane = NULL;
        CHECK(ovl->held && ovl->images == 1 && list_empty(&ovl->retiring));
        CHECK(mapped == 1 && windows == 1 && mock_display_users == 1 && mock_power_refs == 1);
        teardown(true);
    }
}

/* debugfs reads the registers only inside a session, admitted. */
static void test_debugfs(void)
{
    struct seq_file f;

    setup(false);
    f.private = ovl;
    mock_seq_len = 0;
    ovl_debugfs_fops.show(&f, NULL);
    CHECK(strstr(mock_seq, "registers outside a session") != NULL);
    CHECK(strstr(mock_seq, "OVADD") == NULL);
    commit(next_state(&fbs[0], 0, 0, 0, 640, 360));
    mock_seq_len = 0;
    unsigned before = entries;
    ovl_debugfs_fops.show(&f, NULL);
    CHECK(entries == before + 1 && strstr(mock_seq, "OVADD 0x002a0001") != NULL);
    commit(next_state(NULL, -1, 0, 0, 0, 0));
    run_work();
    teardown(false);
}

/* Scaled primary: a typed XRGB8888 image scaled over the whole pipe on the primary plane
 * (labwc's fullscreen 640x480 game on the 1280x800 panel, pipe B) is shown by
 * the overlay. Its state carries the primary's image with the key off, the
 * frame loads with the predicted scale words, flips follow the primary, and a
 * commit that leaves the primary out keeps it. A client's own use of the
 * overlay is refused meanwhile (its off is taken), and so are a second scaled
 * primary, one while a video holds the overlay and a source over 960x1080; the
 * overlay goes off after the primary's light store when the image leaves on a
 * running pipe, before the pipes in a mode set. Oak Trail lends nothing, and
 * neither does a board whose overlay plane failed its setup. A client's key set
 * before the image is off while it shows. */
static struct drm_plane_state primary_state(struct drm_framebuffer *fb, unsigned pipe)
{
    return (struct drm_plane_state){.plane = &primaries[pipe],
                                    .crtc = &crtcs[pipe].base,
                                    .fb = fb,
                                    .crtc_w = 1280,
                                    .crtc_h = 800,
                                    .src_w = fb->width << 16,
                                    .src_h = fb->height << 16};
}
static int primary_commit(unsigned pipe, struct drm_plane_state *from, struct drm_plane_state *to,
                          struct drm_crtc_state *cs)
{
    struct drm_crtc_state *crtc[2] = {NULL, NULL};
    crtc[pipe] = cs;
    primary_old[pipe] = from;
    primary_new[pipe] = to;
    return commit_full(NULL, crtc);
}
static void test_borrow(void)
{
    struct drm_framebuffer game[3], front;
    struct drm_plane_state t, t0, b[3], b0, *ps;
    struct drm_crtc_state same, other, modeset;
    struct seq_file f;

    setup(true);
    for (int i = 0; i < 3; i++) {
        bos[i] = (struct drm_gem_object){.size = 4 << 20};
        game[i] = (struct drm_framebuffer){.format = &xrgb,
                                           .width = i < 2 ? 640 : 1024,
                                           .height = i < 2 ? 480 : 768,
                                           .pitches = {i < 2 ? 2560 : 4096},
                                           .obj = {&bos[i]},
                                           .poulsback = true};
        b[i] = primary_state(&game[i], 1);
    }
    front = (struct drm_framebuffer){.format = &xrgb,
                                     .width = 1280,
                                     .height = 800,
                                     .pitches = {5120},
                                     .obj = {&bos[3]},
                                     .poulsback = true};
    t = primary_state(&front, 1);
    t0 = primary_state(&front, 0);
    b0 = primary_state(&game[0], 0);
    same = current_crtc[1];
    other = current_crtc[0];
    mock_bound_pipe = 1;

    /* No overlay plane (its setup failed): a scaled primary is refused, nothing else. */
    {
        struct drm_atomic_state st = {.dev = dev,
                                      .primary = {NULL, &primaries[1]},
                                      .old_primary = {NULL, &t},
                                      .new_primary = {NULL, &b[0]}};
        const unsigned planes = dev->nplanes;
        dev->nplanes = 0;
        CHECK(poulsback_overlay_atomic_check(&st) == -EINVAL);
        st.new_primary[1] = &t;
        CHECK(poulsback_overlay_atomic_check(&st) == 0);
        dev->nplanes = planes;
    }
    /* A client's key, set before: the scaled image turns it off. A range it left on the plane
     * means nothing for the image. */
    ps = plane->funcs->atomic_duplicate_state(plane);
    ps->color_range = DRM_COLOR_YCBCR_FULL_RANGE;
    CHECK(plane->funcs->atomic_set_property(plane, ps, property("COLORKEY", NULL), BIT(24)) == 0);
    CHECK(commit(ps) == 0 && to_ovl_state(plane->state)->colorkey == BIT(24));

    /* The game's first scaled frame: carried by the overlay, key off. */
    CHECK(primary_commit(1, &t, &b[0], &same) == 0);
    ps = plane->state;
    CHECK(ps->fb == &game[0] && ps->crtc == &crtcs[1].base && ps->visible &&
          to_ovl_state(ps)->borrowed && to_ovl_state(ps)->colorkey == 0);
    mock_vblank();
    CHECK(ovl->on && ovl->borrowed && ovl->pipe == 1 && mapped == 1);
    CHECK(loaded(POULSBACK_OVL_OCMD) == 0x401 &&
          (loaded(POULSBACK_OVL_OCONFIG) & POULSBACK_OVL_OCONFIG_PIPE_B));
    CHECK(loaded(POULSBACK_OVL_SWIDTH) == 0x02800280 &&
          loaded(POULSBACK_OVL_SHEIGHT) == 0x01e001e0);
    CHECK(loaded(POULSBACK_OVL_OSTRIDE) == 2560 && loaded(POULSBACK_OVL_DWINPOS) == 0);
    CHECK(loaded(POULSBACK_OVL_DWINSZ) == 0x03200500);
    CHECK(loaded(POULSBACK_OVL_YRGBSCALE) == 0x99904000 &&
          loaded(POULSBACK_OVL_UVSCALE) == 0x99904000 && loaded(POULSBACK_OVL_UVSCALEV) == 0);
    CHECK(loaded(POULSBACK_OVL_DCLRKM) == 0x80ffffff);
    CHECK(loaded(POULSBACK_OVL_OCLRC0) == 0x01000000 && loaded(POULSBACK_OVL_OCLRC1) == 0x80);
    f = (struct seq_file){.private = ovl};
    mock_seq_len = 0;
    ovl_debugfs_fops.show(&f, NULL);
    CHECK(
        strstr(mock_seq, "overlay poulsbo on pipe 1 held 0 session 1 images 1 stuck 0 borrowed 1"));

    /* The game's next frame: an overlay flip; the old image retires after it loaded. */
    CHECK(primary_commit(1, &b[0], &b[1], &same) == 0);
    CHECK(plane->state->fb == &game[1] && to_ovl_state(plane->state)->borrowed);
    mock_vblank();
    run_work();
    CHECK(mapped == 1 && loaded(POULSBACK_OVL_OBUF_0Y) == SZ_256K);

    /* Commits that leave the primary out keep the image: another pipe's, and the
     * client's overlay off. A client's own frame or property is refused. */
    CHECK(commit_full(NULL, (struct drm_crtc_state *[2]){&other, NULL}) == 0);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    CHECK(plane->state->fb == &game[1] && to_ovl_state(plane->state)->borrowed && ovl->on);
    CHECK(commit(next_state(&fbs[0], 1, 0, 0, 640, 360)) == -EINVAL);
    ps = plane->funcs->atomic_duplicate_state(plane);
    CHECK(plane->funcs->atomic_set_property(plane, ps, property("COLORKEY", NULL), BIT(24)) == 0);
    CHECK(commit(ps) == -EINVAL);
    /* A second scaled primary: refused beside the first, and with it. */
    CHECK(primary_commit(0, &t0, &b0, &other) == -EINVAL);
    primary_old[0] = &t0;
    primary_new[0] = &b0;
    CHECK(primary_commit(1, &b[1], &b[0], &same) == -EINVAL);
    CHECK(plane->state->fb == &game[1] && mapped == 1);

    /* The game leaves full screen: the overlay stays on through the primary's
     * light store and goes off after it. */
    CHECK(primary_commit(1, &b[1], &t, &same) == 0);
    CHECK(on_between && !ovl->on && !ovl->borrowed && mock_history[mock_loads - 1][0] == 0);
    CHECK(!plane->state->fb && !plane->state->crtc && !to_ovl_state(plane->state)->borrowed);
    run_work();
    CHECK(mapped == 0 && mock_display_users == 0);

    /* A video holds the overlay: no scaled primary. */
    ps = next_state(&fbs[0], 1, 0, 0, 640, 360);
    ps->color_range = DRM_COLOR_YCBCR_LIMITED_RANGE;
    CHECK(commit(ps) == 0);
    unsigned writes = mock_ovadd_writes;
    CHECK(primary_commit(1, &t, &b[0], &same) == -EINVAL);
    CHECK(plane->state->fb == &fbs[0] && mock_ovadd_writes == writes);
    CHECK(commit(next_state(NULL, -1, 0, 0, 0, 0)) == 0);
    run_work();
    /* Over the overlay's RGB width: refused, nothing loaded. */
    writes = mock_ovadd_writes;
    CHECK(primary_commit(1, &t, &b[2], &same) == -EINVAL && mock_ovadd_writes == writes);

    /* The image leaves in a mode set: the overlay off before the pipes. */
    CHECK(primary_commit(1, &t, &b[0], &same) == 0);
    modeset = current_crtc[1];
    modeset.mode_changed = true;
    CHECK(primary_commit(1, &b[0], &t, &modeset) == 0);
    CHECK(!on_between && !ovl->on && !plane->state->fb);
    run_work();
    CHECK(mock_errors == 0);
    teardown(false);

    /* Oak Trail: nothing borrowed (the primary refuses the scale). */
    setup(false);
    game[0].obj[0] = &bos[0];
    b[0] = primary_state(&game[0], 1);
    t = primary_state(&front, 1);
    front.obj[0] = &bos[1];
    same = current_crtc[1];
    CHECK(primary_commit(1, &t, &b[0], &same) == 0 && !plane->state->fb && !ovl->on);
    teardown(false);
}

/* Engine route changes while the cycle waits or restores, outside the islands' lock:
 * an MSVDX route opened during the drain, the save or a panel wait is serviced under the lock and
 * kept; one opened during the restore is kept (its opener services it); an SGX
 * power-off during a panel wait closes the route: no SGX service, kept off. */
static void test_island_route_changes(void)
{
    static const struct {
        char at;
        u32 flag;
        bool on;
        const char *log;
        u32 mask;
    } cases[] = {
        {'d', _PSB_IRQ_MSVDX_FLAG, true, "HgisbDUGgvmrhap", _PSB_IRQ_MSVDX_FLAG},
        {'s', _PSB_IRQ_MSVDX_FLAG, true, "HgisbDUGgvmrhap", _PSB_IRQ_MSVDX_FLAG},
        {'w', _PSB_IRQ_MSVDX_FLAG, true, "HgisbDUGgvmrhap", _PSB_IRQ_MSVDX_FLAG},
        {'r', _PSB_IRQ_MSVDX_FLAG, true, "HgisbDUGgvrhap", _PSB_IRQ_MSVDX_FLAG},
        {'w', _PSB_IRQ_SGX_FLAG, false, "HgisbDUGgrhap", 0},
    };

    mock_disable_all = all_off;
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        const u32 mask = display_irqs | (engine_irqs & ~cases[k].flag) | cases[k].mask;

        used_on_hdmi();
        mock_blank_delay = 2;
        if (cases[k].at == 'd') {
            psb.poulsback_display_users++;
            mock_drain_user = 1;
        }
        mock_route_at = cases[k].at;
        mock_route_flag = cases[k].flag;
        mock_route_on = cases[k].on;
        poulsback_overlay_master_drop(dev);
        CHECK(mock_route_at == 0 && mock_cycles == 1 && ovl->cycles == 1 && mock_errors == 0);
        CHECK(strcmp(mock_cycle_log, cases[k].log) == 0);
        CHECK(psb.vdc_irq_mask == mask && mock_regs[PSB_INT_ENABLE_R / 4] == mask &&
              mock_regs[PSB_INT_MASK_R / 4] == ~mask);
        CHECK(!psb.poulsback_display_cycling && !psb.poulsback_island_lock.held);
        mock_cycle_woken = false;
        pipes_back();
        teardown(false);
    }
}

int main(void)
{
    test_init();
    test_tunnel_creek();
    test_cedarview();
    test_show();
    test_gem_source();
    test_key_and_colour();
    test_key_of_the_primary();
    test_master_gone();
    test_pipes();
    test_hold();
    test_refusals_before_session();
    test_oaktrail();
    test_va_surface();
    test_retire_wakes_display_wait();
    test_check();
    test_overlay_destination_geometry_is_exact();
    test_commit_rules();
    test_destroy();
    test_rgb();
    test_borrow();
    test_deferred_release();
    test_park_after_bound_pipe_stopped();
    test_ocbuf_mismatch();
    test_session_end_refused();
    test_island_cycle();
    test_island_window();
    test_island_route_changes();
    test_missed_load();
    test_overlay_out_fence_result();
    test_overlay_held_pipe();
    test_off_failure();
    test_held_commits();
    test_color_range();
    test_unload();
    test_debugfs();
    printf("overlay-plane: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
