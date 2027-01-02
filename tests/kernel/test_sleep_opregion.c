// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes kernel/gma500/opregion.c: the firmware's region found and its mailboxes taken, ASLE
 * publication, teardown and backlight requests. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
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
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define __iomem
#define __packed __attribute__((packed))
#include "opregion-layout.current.inc"
struct psb_intel_opregion {
    bool asle_ready;
    u32 asls, *lid_state;
    void *swsci, *vbt;
    struct opregion_header *header;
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
static struct pci_dev *to_pci_dev(struct device *d)
{
    return d->pci;
}
static int notifiers;
static void register_acpi_notifier(int *n)
{
    assert(n == &psb_intel_opregion_notifier && !notifiers);
    notifiers++;
}
static void unregister_acpi_notifier(int *n)
{
    (void)n;
    notifiers = 0;
}
/* The firmware's region: its address in the graphics function's configuration, its bytes. */
#define ENOTSUPP 524
#define DRM_DEBUG(...) ((void)0)
#define PSB_ASLS 0xfc
#define INIT_WORK(work, callback) (*(work) = sizeof(callback) == sizeof(void (*)(void)))
#define psb_intel_opregion_asle_work NULL
#define REGION 0x3f6df018U
static union {
    u8 byte[8192];
    u32 word[2048];
} region;
static u32 region_address;
static bool config_fails, map_fails;
static int region_maps;
static int pci_read_config_dword(struct pci_dev *dev, int at, u32 *value)
{
    assert(dev->device && at == PSB_ASLS);
    *value = config_fails ? 0xffffffffU : region_address;
    return config_fails ? 0x87 : 0;
}
static int pcibios_err_to_errno(int error)
{
    return error ? -EIO : 0;
}
static void *acpi_os_ioremap(u32 address, size_t bytes)
{
    assert(address == REGION && bytes == sizeof(region));
    if (map_fails)
        return NULL;
    region_maps++;
    return region.byte;
}
static void cancel_work_sync(int *w)
{
    (void)w;
    assert(system_opregion == NULL);
    assert(active_asle->ardy == expected_ardy);
}
static void iounmap(void *p)
{
    if (p == region.byte)
        region_maps--;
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
    struct drm_psb_private p = {.opregion = {.header = (void *)&a, .asle = &a}};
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
/* The region by its bytes, as the firmware lays it out: the signature, the word at 0x58 that names
 * the mailboxes, those at 0x100 (ACPI, with the lid at 0x1ac) and 0x300 (ASLE), and the video BIOS's
 * table at 0x400. */
static void region_found(void)
{
    struct pci_dev pci = {.dev = {.pci = &pci}, .device = 0x4102};
    struct psb_intel_opregion *o;
    struct drm_psb_private p;
    struct drm_device d = {.priv = &p, .dev = &pci.dev};

    region_address = REGION;
    active_asle = (struct opregion_asle *)(region.byte + 0x300);
    o = &p.opregion;
    for (u32 mailboxes = 0; mailboxes < 8; mailboxes++) {
        /* ASLE is announced to a firmware that has both mailboxes */
        const bool asle = (mailboxes & 5) == 5;

        p = (struct drm_psb_private){0};
        memset(&region, 0xee, sizeof(region));
        memcpy(region.byte, "IntelGraphicsMem", 16);
        region.word[0x58 / 4] = mailboxes;
        assert(!psb_intel_opregion_setup(&d) && region_maps == 1 && o->asle_work);
        assert((u8 *)o->header == region.byte && o->asls == REGION);
        assert((u8 *)o->vbt == region.byte + 0x400 && o->lid_state == &region.word[0x1ac / 4]);
        assert((u8 *)o->acpi == (mailboxes & 1 ? region.byte + 0x100 : NULL));
        assert((u8 *)o->asle == (mailboxes & 4 ? region.byte + 0x300 : NULL));
        /* The driver's word that it listens, and nothing where the firmware has no such mailbox. */
        psb_intel_opregion_init(&d);
        assert(notifiers == (int)(mailboxes & 1) && !system_opregion == !notifiers);
        assert(region.word[0x100 / 4] == (mailboxes & 1 ? 1 : 0xeeeeeeeeU));
        assert(region.word[0x104 / 4] == (mailboxes & 1 ? 0 : 0xeeeeeeeeU));
        assert(region.word[0x108 / 4] == 0xeeeeeeeeU);
        psb_intel_opregion_enable_asle(&d);
        assert(region.word[0x300 / 4] == (asle ? 1 : 0xeeeeeeeeU));
        assert(region.word[0x308 / 4] == (asle ? 15 : 0xeeeeeeeeU));
        assert(region.word[0x304 / 4] == 0xeeeeeeeeU && region.word[0x30c / 4] == 0xeeeeeeeeU);
        expected_ardy = asle ? 0 : 0xeeeeeeeeU;
        psb_intel_opregion_fini(&d);
        assert(!region_maps && !notifiers && !o->header && !o->vbt && !o->acpi && !o->asle);
        assert(region.word[0x100 / 4] == (mailboxes & 1 ? 0 : 0xeeeeeeeeU));
    }
    /* No region, and every way to miss it: nothing is taken and nothing stays mapped. */
    for (int miss = 0; miss < 4; miss++) {
        static const int error[] = {-EIO, -ENOTSUPP, -ENOMEM, -EINVAL};

        p = (struct drm_psb_private){0};
        config_fails = miss == 0;
        region_address = miss == 1 ? 0 : REGION;
        map_fails = miss == 2;
        region.byte[15] = miss == 3 ? 'n' : 'm';
        assert(psb_intel_opregion_setup(&d) == error[miss] && !region_maps);
        psb_intel_opregion_init(&d);
        assert(!o->header && !o->vbt && !o->acpi && !o->asle && !notifiers && !system_opregion);
    }
    config_fails = map_fails = false;
    pipes_enabled = 0;
}
int main(void)
{
    struct opregion_asle a = {0};
    struct opregion_acpi ac = {.drdy = 1, .csts = 17};
    struct drm_psb_private p = {.opregion = {.header = (void *)&a, .asle = &a, .acpi = &ac}};
    struct pci_dev pci = {.dev = {.pci = &pci}, .device = 0x4100};
    struct drm_device d = {.priv = &p, .dev = &pci.dev};
    region_found();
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
    struct drm_psb_private q = {.opregion = {.header = (void *)&b, .asle = &b}};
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
