// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes psb_driver_unload, psb_pci_remove and psb_pci_shutdown from
 * a series' gma500.patch: kept whole while an engine keeps its claim, a
 * decoder in HOLD, a held GEM object or a retained overlay holds the device (each
 * HOLD also takes a PCI enable of its own), then each acquired-only unwind; a PCI
 * shutdown with MSVDX held touches nothing, an ordinary one releases all but the
 * i2c adapters. The I2C transfers close before their registers and buses go. The
 * removal, once, ends the lid's work, turns the outputs off unless the system
 * sleep already has, stops the engine and then unplugs. */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define READ_ONCE(x) (x)
struct drm_device;
struct drm_crtc {
    int unused;
};
struct ops {
    void (*chip_teardown)(struct drm_device *);
};
struct drm_psb_private;
struct pci_dev;
#define to_pci_dev(d) ((struct pci_dev *)(d))
static int pci_enable_device(struct pci_dev *pdev);
#define WARN_ON(condition) assert(!(condition))
struct drm_device {
    void *dev;
    struct {
        int num_crtc;
    } mode_config;
    struct drm_psb_private *priv;
    struct {
        int counter;
    } open_count;
};
struct drm_psb_private {
    bool poulsback_sleep_prepared, poulsback_display_cycling, poulsback_released, chip_initialized,
        gtt_initialized, gem_initialized, poulsback_shut_down, poulsback_display_released,
        taken_over;
    const struct ops *ops;
    void *lvds_i2c_bus, *poulsback_display_wq, *mmu, *scratch_page, *aux_reg, *vdc_reg, *sgx_reg,
        *aux_pdev, *lpc_pdev;
};
static bool chip_acquired, gtt_acquired, gem_acquired;
static int chip_calls, gtt_calls, gem_calls;
static struct drm_psb_private *to_drm_psb_private(struct drm_device *d)
{
    return d->priv;
}
#define drm_for_each_crtc(c, d) for ((void)(d), (c) = NULL; (c) != NULL;)
/* The removal's steps, one digit each: the lid's work ended, the outputs off,
 * the engine stopped, the device unplugged. */
static unsigned int removal;
static void psb_lid_fini(struct drm_psb_private *p)
{
    (void)p;
    removal = removal * 10 + 1;
}
static void psb_outputs_off(struct drm_device *d)
{
    (void)d;
    removal = removal * 10 + 2;
}
enum { SGX535_EPOCH_REMOVE = 7 };
static int sgx535_epoch_quiesce(struct drm_device *d, int reason)
{
    (void)d;
    assert(reason == SGX535_EPOCH_REMOVE);
    removal = removal * 10 + 3;
    return -5; /* a HOLD does not stop the removal */
}
static void drm_dev_unplug(struct drm_device *d)
{
    (void)d;
    removal = removal * 10 + 4;
}
static int engine_calls;
static void poulsback_engine_unload(struct drm_device *d)
{
    (void)d;
    engine_calls++;
}
/* MSVDX in HOLD reports its owner retained. */
static bool video_retained;
static bool poulsback_video_unload(struct drm_device *d)
{
    (void)d;
    return !video_retained;
}
/* An engine that kept its claim (a refused unload, HOLD). */
static bool epoch_busy;
static int sgx535_epoch_close(struct drm_device *d)
{
    (void)d;
    return epoch_busy ? -16 : 0;
}
static bool gem_retained;
static int psb_gem_retained(struct drm_device *d)
{
    (void)d;
    return gem_retained;
}
static int poulsback_display_psb_source_retained(struct drm_device *d)
{
    (void)d;
    return 0;
}
/* A held or still active overlay keeps the device (HOLD). */
static bool overlay_retained;
static bool poulsback_overlay_retained(struct drm_device *d)
{
    (void)d;
    return overlay_retained;
}
static void drm_kms_helper_poll_fini(struct drm_device *d)
{
    (void)d;
}
static void drm_crtc_vblank_off(struct drm_crtc *c)
{
    (void)c;
}
static void psb_intel_opregion_disable_asle(struct drm_device *d)
{
    (void)d;
}
/* What the module registered goes before rmmod frees its text (the
 * IRQ handler, the display side); the SGX side stays with a kept engine. */
static int irq_uninstalls, display_finis, sgx_teardowns, backlight_exits, modeset_cleanups;
static void gma_irq_uninstall(struct drm_device *d)
{
    (void)d;
    irq_uninstalls++;
}
/* The ASLE work (it updates the backlight device) is cancelled once no
 * interrupt can queue it and before the backlight device goes. */
static int asle_pauses;
static void psb_intel_opregion_asle_pause(struct drm_device *d)
{
    (void)d;
    assert(irq_uninstalls > backlight_exits);
    asle_pauses++;
}
static void poulsback_hdmi_quiesce(struct drm_device *d)
{
    (void)d;
}
/* The unload's display work (the backlight, the outputs' end) may still use the
 * I2C buses; what a transfer touches goes only after its close. */
static bool i2c_closed;
static void gma_i2c_close(struct drm_device *d)
{
    (void)d;
    assert(!i2c_closed && backlight_exits && modeset_cleanups && !sgx_teardowns);
    i2c_closed = true;
}
/* The chip teardown's i2c adapters (GMBUS ports and their
 * bit-banging fallbacks, the HDMI unit's DDC), each run counted. */
static int i2c_teardowns;
static void __attribute__((unused)) poulsback_hdmi_teardown(struct drm_device *d)
{
    (void)d;
    assert(i2c_closed);
    i2c_teardowns++;
}
static void __attribute__((unused)) gma_intel_teardown_gmbus(struct drm_device *d)
{
    (void)d;
    assert(i2c_closed);
    i2c_teardowns++;
}
static void gma_backlight_exit(struct drm_device *d)
{
    (void)d;
    assert(asle_pauses > backlight_exits);
    backlight_exits++;
}
/* The fbdev console's end (test_probe_takeover.c runs its body). */
static void psb_modeset_cleanup(struct drm_device *d)
{
    (void)d;
    modeset_cleanups++;
}
/* HW-OVL-007: G_DEBUG bit 11 goes back with the display side, once. */
static int priority_finis;
static void poulsback_display_psb_priority_fini(struct drm_device *d)
{
    (void)d;
    priority_finis++;
}
static void poulsback_colour_fini(void)
{
}
static void destroy_workqueue(void *p)
{
    (void)p;
}
static void chip_teardown(struct drm_device *d)
{
    (void)d;
    assert(chip_acquired && i2c_closed);
    assert(!gem_acquired || gem_calls == 1);
    assert(!gtt_acquired || gtt_calls == 1);
    chip_calls++;
}
static void psb_intel_opregion_fini(struct drm_device *d)
{
    (void)d;
    display_finis++;
}
/* Poulsbo's LVDS backlight bus (LVDSBLC_B): registered adapters left. */
static int lvds_buses;
static void __attribute__((unused)) gma_i2c_destroy(void *chan)
{
    if (!chan)
        return;
    assert(lvds_buses > 0 && i2c_closed);
    lvds_buses--;
}
/* Adapters left registered keep their device's memory and the module's text. */
static int module_refs, device_refs;
#define THIS_MODULE 0
static void __module_get(int module)
{
    (void)module;
    module_refs++;
}
static void drm_dev_get(struct drm_device *d)
{
    (void)d;
    device_refs++;
}
static void psb_mmu_driver_takedown(void *p)
{
    (void)p;
    sgx_teardowns++;
}
static void psb_gem_mm_fini(struct drm_device *d)
{
    (void)d;
    assert(gem_acquired);
    gem_calls++;
}
static void psb_gtt_fini(struct drm_device *d)
{
    (void)d;
    assert(gtt_acquired);
    assert(!gem_acquired || gem_calls == 1);
    gtt_calls++;
}
static void set_pages_wb(void *p, int n)
{
    (void)p;
    (void)n;
}
static int scratch_frees;
static void __free_page(void *p)
{
    (void)p;
    sgx_teardowns++;
    scratch_frees++;
}
static void iounmap(void *p)
{
    (void)p;
    assert(i2c_closed);
    sgx_teardowns++;
}
static void pci_dev_put(void *p)
{
    (void)p;
}
static void psb_intel_destroy_bios(struct drm_device *d)
{
    (void)d;
}
static void gma_power_uninit(struct drm_device *d)
{
    (void)d;
}
#include "unload.current.inc"

/* psb_pci_shutdown's surroundings: the PCI function and its removal. */
struct pci_dev {
    struct drm_device *drvdata;
    bool master, held;
};
static int pci_enable_device(struct pci_dev *pdev)
{
    pdev->held = true;
    return 0;
}
static struct drm_device *pci_get_drvdata(struct pci_dev *pdev)
{
    return pdev->drvdata;
}
static void pci_clear_master(struct pci_dev *pdev)
{
    pdev->master = false;
}
#define atomic_read(v) ((v)->counter)
#define drm_info(dev, ...) ((void)(dev))
static bool poulsback_engine_lost(struct drm_device *d)
{
    (void)d;
    return false;
}
/* MSVDX in HOLD (poulsback_video_held). */
static bool video_held;
static bool poulsback_video_held(struct drm_device *d)
{
    (void)d;
    return video_held;
}
#include "shutdown.current.inc"

/* A shutdown with MSVDX held: no removal, no unload, bus mastering kept. Then
 * an ordinary shutdown of another device releases and clears bus mastering. */
static void shutdown_cases(void)
{
    struct ops ops = {chip_teardown};
    struct drm_psb_private p = {.ops = &ops};
    struct drm_device d = {.priv = &p};
    struct pci_dev pdev = {.drvdata = &d, .master = true};
    int engine_before = engine_calls;

    video_held = video_retained = true;
    psb_pci_shutdown(&pdev);
    assert(p.poulsback_shut_down && !removal && engine_calls == engine_before);
    assert(pdev.master && !p.poulsback_released && !modeset_cleanups);
    video_held = video_retained = false;

    static int bus, registers;
    struct drm_psb_private q = {.ops = &ops, .lvds_i2c_bus = &bus, .vdc_reg = &registers};
    struct drm_device e = {.priv = &q};
    struct pci_dev qdev = {.drvdata = &e, .master = true};
    lvds_buses = 1;
    psb_pci_shutdown(&qdev);
    /* The unload ends the lid's work again, for a load that failed. */
    assert(removal == 12341 && engine_calls == engine_before + 1);
    assert(q.poulsback_released && !qdev.master && modeset_cleanups == 1);
    /* Deleting an adapter would wait for a live process's /dev/i2c-N. */
    assert(i2c_closed && !q.vdc_reg && lvds_buses == 1 && q.lvds_i2c_bus == &bus);
    assert(module_refs == 1 && device_refs == 1);
    i2c_closed = false;
    engine_calls = engine_before;

    /* The unbind after it repeats nothing; one without it removes, and one after a
     * failed system resume leaves the outputs, which the sleep turned off, alone. */
    psb_pci_remove(&qdev);
    assert(removal == 12341);
    removal = 0;
    q.poulsback_shut_down = false;
    psb_pci_remove(&qdev);
    assert(removal == 1234);
    removal = 0;
    q.poulsback_sleep_prepared = true;
    psb_pci_remove(&qdev);
    assert(removal == 134);
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    int stage = atoi(argv[1]);
    struct ops ops = {chip_teardown};
    struct drm_psb_private p = {.ops = &ops};
    struct pci_dev upci = {.master = true};
    struct drm_device d = {.priv = &p, .dev = &upci};
    chip_acquired = stage >= 1;
    gtt_acquired = stage >= 2;
    gem_acquired = stage >= 3;
    p.chip_initialized = chip_acquired;
    p.gtt_initialized = gtt_acquired;
    p.gem_initialized = gem_acquired;
    /* The scratch page is freed only after the takeover: before it, the
     * firmware's console may still write through entries that name it. Stage 3
     * stands for a load that passed its checks. */
    static int scratch;
    p.scratch_page = &scratch;
    p.taken_over = stage == 3;
    shutdown_cases();
    /* A HOLD (the engine's claim kept, a decoder in HOLD, a held GEM object):
     * the engine still unloads, but no shared root, chip teardown (Oak Trail's
     * island handback) or release (the PCI shutdown's bus-master disable)
     * follows, and a second PCI enable outlives the managed one: a detach's
     * devres release leaves bus mastering on. */
    irq_uninstalls = display_finis = sgx_teardowns = i2c_teardowns = priority_finis = 0;
    asle_pauses = backlight_exits = 0;
    static int lvds_bus;
    p.lvds_i2c_bus = &lvds_bus;
    lvds_buses = 1;
    for (int hold = 0; hold < 3; hold++) {
        video_retained = hold == 0;
        gem_retained = hold == 1;
        epoch_busy = hold == 2;
        upci.held = false;
        psb_driver_unload(&d);
        assert(engine_calls == hold + 1 && upci.held);
        assert(!chip_calls && !gtt_calls && !gem_calls && !p.poulsback_released);
        /* An engine that refused its unload holds no module reference:
         * rmmod frees the text, so the IRQ handler and the display side go
         * (display registers only), once; the SGX side stays. A decoder in HOLD
         * or a held GEM object pins the module and keeps everything. */
        assert(irq_uninstalls == (hold == 2) && display_finis == (hold == 2) && !sgx_teardowns);
        assert(priority_finis == (hold == 2));
        assert(asle_pauses == irq_uninstalls && backlight_exits == irq_uninstalls);
        /* The adapters go too, as the chip teardown would, but not its islands. */
        assert(i2c_teardowns == 2 * (hold == 2 && chip_acquired));
        assert(p.poulsback_display_released == (hold == 2));
        assert(lvds_buses == (hold != 2) && (p.lvds_i2c_bus == NULL) == (hold == 2));
        assert(i2c_closed == (hold == 2));
    }
    /* A later unload (the PCI shutdown, then an unbind) repeats nothing. */
    epoch_busy = true;
    psb_driver_unload(&d);
    assert(irq_uninstalls == 1 && display_finis == 1 && !sgx_teardowns && priority_finis == 1);
    assert(i2c_teardowns == 2 * chip_acquired && !lvds_buses);
    epoch_busy = video_retained = gem_retained = false;
    p.poulsback_display_released = false;
    irq_uninstalls = display_finis = sgx_teardowns = i2c_teardowns = priority_finis = 0;
    asle_pauses = backlight_exits = scratch_frees = 0;
    upci.held = i2c_closed = false;
    p.lvds_i2c_bus = &lvds_bus;
    lvds_buses = 1;
    static int mmu, display_wq;
    p.mmu = &mmu;
    p.poulsback_display_wq = &display_wq;
    /* A retained overlay: nothing released, the unload runs again later. The
     * scanout keeps its IRQ, backlight, display workqueue and MMU. */
    overlay_retained = true;
    psb_driver_unload(&d);
    assert(!chip_calls && !gtt_calls && !gem_calls && !p.poulsback_released && !upci.held);
    assert(lvds_buses == 1 && !priority_finis && !i2c_closed);
    assert(!irq_uninstalls && !display_finis && !asle_pauses && !backlight_exits);
    assert(!sgx_teardowns && !scratch_frees && p.mmu && p.poulsback_display_wq);
    overlay_retained = false;
    psb_driver_unload(&d);
    /* The ordinary unload deletes the LVDS backlight bus too. */
    assert(!lvds_buses && !p.lvds_i2c_bus && priority_finis == 1);
    assert(module_refs == 1 && device_refs == 1);
    assert(irq_uninstalls == 1 && backlight_exits == 1 && !p.mmu && !p.poulsback_display_wq);
    assert(chip_calls == (int)chip_acquired && gtt_calls == (int)gtt_acquired &&
           gem_calls == (int)gem_acquired);
    assert(!p.scratch_page && scratch_frees == (stage == 3));
    /* The teardown runs once (the PCI shutdown, then a later unbind). */
    assert(p.poulsback_released && !upci.held);
    psb_driver_unload(&d);
    assert(chip_calls == (int)chip_acquired && gtt_calls == (int)gtt_acquired &&
           gem_calls == (int)gem_acquired && priority_finis == 1);
    puts("acquired-only unwind PASS");
    return 0;
}
