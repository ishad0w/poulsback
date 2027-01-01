// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes ASLE publication, teardown and backlight requests from kernel/gma500/opregion.c. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#define NOTIFY_DONE 0
#define NOTIFY_OK 1
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
struct notifier_block {
    int unused;
};
#define ASLE_ALS_EN 1
#define ASLE_BLC_EN 2
#define ASLE_PFIT_EN 4
#define ASLE_PFMB_EN 8
#define PIPE_LEGACY_BLC_EVENT_ENABLE 16
#define PSB_MAX_BRIGHTNESS 100
#define BACKLIGHT_UPDATE_HOTKEY 0
#define CONFIG_BACKLIGHT_CLASS_DEVICE
#define DRM_DEBUG_DRIVER(...) ((void)0)
typedef uint32_t u32;
struct opregion_asle {
    uint32_t ardy, tche, cblv;
};
struct opregion_acpi {
    uint32_t drdy, csts;
};
struct psb_intel_opregion {
    bool asle_ready;
    void *header, *swsci, *vbt;
    struct opregion_asle *asle;
    struct opregion_acpi *acpi;
    int asle_work;
};
struct drm_psb_private;
struct pci_dev;
struct device {
    struct pci_dev *pci;
};
struct pci_dev {
    struct device dev;
    unsigned short device;
};
struct drm_device {
    struct drm_psb_private *priv;
    struct device *dev;
};
struct backlight_device {
    int brightness;
};
struct drm_psb_private {
    struct drm_device dev;
    struct psb_intel_opregion opregion;
    unsigned int irqmask_lock;
    bool backlight_uncontrolled;
    int backlight_level;
    struct backlight_device *backlight_device;
};
#define spin_lock_irqsave(l, f)                                                                    \
    do {                                                                                           \
        assert(!*(l));                                                                             \
        *(l) = 1;                                                                                  \
        (f) = 1;                                                                                   \
    } while (0)
#define spin_unlock_irqrestore(l, f)                                                               \
    do {                                                                                           \
        assert(*(l) && (f) == 1);                                                                  \
        *(l) = 0;                                                                                  \
    } while (0)
static bool gate_closed;
static unsigned int users;
static int gma_display_get(struct drm_device *dev)
{
    (void)dev;
    if (gate_closed)
        return -1;
    users++;
    return 0;
}
static void gma_display_put(struct drm_device *dev)
{
    (void)dev;
    assert(users);
    users--;
}
/* The level the hardware got and the class device's read-back of it. */
static unsigned int level_sets, forced_updates;
static void gma_backlight_set(struct drm_device *dev, int v)
{
    dev->priv->backlight_level = v;
    level_sets++;
}
static void backlight_force_update(struct backlight_device *bd, int reason)
{
    assert(reason == BACKLIGHT_UPDATE_HOTKEY);
    forced_updates++;
    bd->brightness = -1; /* the read-back; the level is checked on the private side */
}
static struct psb_intel_opregion *system_opregion;
static int psb_intel_opregion_notifier;
static struct opregion_asle *active_asle;
static unsigned expected_ardy;
static struct drm_psb_private *to_drm_psb_private(struct drm_device *d)
{
    return d->priv;
}
static unsigned int pipes_enabled, pipestat_writes;
static void gma_enable_pipestat(struct drm_psb_private *p, int pipe, int flag)
{
    assert(p->irqmask_lock && (pipe == 0 || pipe == 1) && flag == PIPE_LEGACY_BLC_EVENT_ENABLE);
    pipes_enabled |= 1U << pipe;
    pipestat_writes++;
}
static __attribute__((unused)) struct pci_dev *to_pci_dev(struct device *d)
{
    return d->pci;
}
static void unregister_acpi_notifier(int *n)
{
    (void)n;
}
static void cancel_work_sync(int *w)
{
    (void)w;
    assert(system_opregion == NULL);
    assert(active_asle->ardy == expected_ardy);
}
static void iounmap(void *p)
{
    (void)p;
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "chip-tnc.current.inc"
#include "asle.current.inc"
#pragma GCC diagnostic pop
/* HW-TNC-004: Tunnel Creek never arms ASLE: no pipe status write, no ready flag. */
static void tunnel_creek_keeps_asle_off(void)
{
    struct opregion_asle a = {0};
    struct drm_psb_private p = {.opregion = {.header = &a, .asle = &a}};
    struct pci_dev pci = {.dev = {.pci = &pci}, .device = 0x4108};
    struct drm_device d = {.priv = &p, .dev = &pci.dev};
    struct psb_intel_opregion *saved = system_opregion;
    p.dev.priv = &p;
    system_opregion = &p.opregion;
    pipestat_writes = 0;
    psb_intel_opregion_enable_asle(&d);
    assert(!pipestat_writes && !a.ardy && !a.tche && !p.opregion.asle_ready);
    pci.device = 0x4102;
    psb_intel_opregion_enable_asle(&d);
    assert(pipestat_writes == 2 && a.ardy == 1 && p.opregion.asle_ready);
    system_opregion = saved;
    pipes_enabled = 0;
}
int main(void)
{
    struct opregion_asle a = {0};
    struct opregion_acpi ac = {.drdy = 1, .csts = 17};
    struct drm_psb_private p = {.opregion = {.header = &a, .asle = &a, .acpi = &ac}};
    struct pci_dev pci = {.dev = {.pci = &pci}, .device = 0x4100};
    struct drm_device d = {.priv = &p, .dev = &pci.dev};
    tunnel_creek_keeps_asle_off();
    p.dev.priv = &p;
    system_opregion = &p.opregion;
    struct notifier_block nb = {0};
    gate_closed = true;
    assert(psb_intel_opregion_video_event(&nb, 0, NULL) == NOTIFY_DONE);
    assert(ac.csts == 17 && users == 0);
    gate_closed = false;
    assert(psb_intel_opregion_video_event(&nb, 0, NULL) == NOTIFY_OK);
    assert(ac.csts == 0 && users == 0);
    active_asle = &a;
    expected_ardy = 0;
    psb_intel_opregion_enable_asle(&d);
    assert(a.ardy == 1 && pipes_enabled == 3 && !p.irqmask_lock);
    /* The firmware booted again before a hibernation image came back. */
    const u32 technologies = a.tche;
    a = (struct opregion_asle){0};
    ac = (struct opregion_acpi){.csts = 3};
    psb_intel_opregion_restore(&d);
    assert(a.ardy == 1 && technologies && a.tche == technologies);
    assert(ac.drdy == 1 && !ac.csts);
    psb_intel_opregion_disable_asle(&d);
    assert(!a.ardy);
    /* A mailbox this driver never announced stays as the firmware set it. */
    psb_intel_opregion_restore(&d);
    assert(!a.ardy && ac.drdy == 1);
    psb_intel_opregion_fini(&d);
    assert(a.ardy == 0);
    struct opregion_asle b = {.ardy = 7};
    struct drm_psb_private q = {.opregion = {.header = &b, .asle = &b}};
    struct drm_device e = {.priv = &q, .dev = &pci.dev};
    active_asle = &b;
    expected_ardy = 7;
    psb_intel_opregion_fini(&e);
    assert(b.ardy == 7);
    /* A firmware brightness request: the hardware level and, with a native class
     * device, its read-back, so sysfs and the desktop follow. */
    struct backlight_device bd = {.brightness = 50};
    struct opregion_asle c = {0};
    struct drm_psb_private r = {.opregion = {.asle = &c}, .backlight_device = &bd};
    struct drm_device f = {.priv = &r};
    const u32 valid = 0x80000000U; /* ASLE_BCLP_VALID and ASLE_CBLV_VALID: bit 31 */
    assert(asle_set_backlight(&f, valid | 255) == 0);
    assert(r.backlight_level == 100 && level_sets == 1 && forced_updates == 1 &&
           bd.brightness == -1);
    assert(c.cblv == (100U | valid));
    assert(asle_set_backlight(&f, valid | 51) == 0);
    assert(r.backlight_level == 20 && level_sets == 2 && forced_updates == 2);
    /* ACPI video owns the backlight: no native device to update. */
    r.backlight_device = NULL;
    assert(asle_set_backlight(&f, valid | 128) == 0);
    assert(level_sets == 3 && forced_updates == 2);
    /* Invalid and uncontrolled requests change nothing. */
    r.backlight_device = &bd;
    assert(asle_set_backlight(&f, 255) == ASLE_BACKLIGHT_FAILED);
    r.backlight_uncontrolled = true;
    assert(asle_set_backlight(&f, valid | 255) == ASLE_BACKLIGHT_FAILED);
    assert(level_sets == 3 && forced_updates == 2);
    puts("ASLE owned withdrawal PASS");
    return 0;
}
