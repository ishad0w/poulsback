// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes mid_bios.c from kernel/gma500 whole, and oaktrail_lvds_get_configuration_mode: what an Oak
 * Trail board's fuses and its firmware's panel table (GCT) say. The fuses are words behind an index and
 * a data register of the host bridge: the kind of panel and the core's clock. The table is the
 * firmware's memory, whose address the graphics function has, written here byte for byte in each of
 * its three revisions: the panel the firmware booted with gives the mode, its port word and its MIPI word.
 * A missing device, a table that is not one or lacks that panel, or a mapping that fails leaves no
 * table, no mapping and no device reference, and the panel's mode comes from the VBT. No read leaves
 * its mapping. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define __iomem
#define __packed __attribute__((packed))
#define PCI_DEVFN(slot, func) ((slot) << 3 | (func))
#define WARN_ON(condition) ((void)(warnings += !!(condition)))
#define DRM_INFO(...) ((void)0)
#define dev_dbg(d, ...) ((void)(d))
#define dev_warn(d, ...) ((void)(d), warnings++)
#define dev_err(d, ...) ((void)(d), errors++)
#define DRM_MODE_TYPE_PREFERRED (1 << 3)
static int warnings, errors;
#include "gct.current.inc"

struct pci_bus {
    int domain;
};
struct device {
    int unused;
};
struct pci_dev {
    struct pci_bus *bus;
    struct device dev;
};
struct drm_device {
    struct device *dev;
};
struct drm_display_mode {
    int clock, hdisplay, hsync_start, hsync_end, htotal, vdisplay, vsync_start, vsync_end, vtotal;
    int type;
    int crtc_hdisplay;
};
struct psb_intel_mode_device {
    struct drm_display_mode *panel_fixed_mode, *vbt_mode;
};
struct drm_psb_private {
    struct drm_device dev;
    unsigned int core_freq;
    u32 iLVDS_enable;
    bool is_lvds_on, has_gct;
    struct oaktrail_gct_data gct_data;
    struct drm_display_mode *lfp_lvds_vbt_mode;
};
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define to_drm_psb_private(d) container_of(d, struct drm_psb_private, dev)
#define to_pci_dev(d) container_of(d, struct pci_dev, dev)
#define pci_domain_nr(bus) ((bus)->domain)

static int allocated;
static void *allocate(size_t bytes)
{
    void *p = calloc(1, bytes);

    assert(p);
    allocated++;
    return p;
}
#define kzalloc_obj(obj) allocate(sizeof(obj))
static void kfree(void *p)
{
    allocated -= p != NULL;
    free(p);
}

/* The PCI functions: the host bridge with its fuses, and the graphics with the table's address. */
static struct pci_bus bus = {3};
static struct pci_dev bridge = {.bus = &bus}, graphics = {.bus = &bus};
static bool no_bridge, no_graphics;
static int references;
static u32 fuse_index, panel_fuse, clock_fuse, table_address;
static struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int number,
                                                   unsigned int devfn)
{
    struct pci_dev *found = !devfn ? &bridge : devfn == PCI_DEVFN(2, 0) ? &graphics : NULL;

    assert(domain == 3 && !number && found);
    if (found == &bridge ? no_bridge : no_graphics)
        return NULL;
    references++;
    return found;
}
static void pci_dev_put(struct pci_dev *dev)
{
    assert(dev && references > 0);
    references--;
}
static void pci_write_config_dword(struct pci_dev *dev, int at, u32 value)
{
    assert(dev == &bridge && at == 0xd0);
    fuse_index = value;
}
static void pci_read_config_dword(struct pci_dev *dev, int at, u32 *value)
{
    if (dev == &graphics) {
        assert(at == 0xfc);
        *value = table_address;
        return;
    }
    assert(at == 0xd4 && (fuse_index == 0xd0810600 || fuse_index == 0xd0810900));
    *value = fuse_index == 0xd0810600 ? panel_fuse : clock_fuse;
}

/* The firmware's memory, of which the table has the first TABLE_BYTES, and one mapping of it at a
 * time. */
#define TABLE 0x7f6e5000U
static u8 memory[1024];
static size_t table_bytes;
static const u8 *mapped;
static size_t mapped_bytes;
static int maps, map_fails;
static void *ioremap(u32 at, size_t bytes)
{
    assert(!mapped && at >= TABLE && at - TABLE + bytes <= table_bytes);
    if (++maps == map_fails)
        return NULL;
    mapped_bytes = bytes;
    mapped = memory + (at - TABLE);
    return memory + (at - TABLE);
}
static void iounmap(void *at)
{
    assert(mapped && at == mapped);
    mapped = NULL;
}
static void memcpy_fromio(void *to, const void *from, size_t bytes)
{
    assert(mapped && from == mapped && bytes <= mapped_bytes);
    memcpy(to, from, bytes);
}
static struct drm_display_mode *drm_mode_duplicate(struct drm_device *dev,
                                                   const struct drm_display_mode *mode)
{
    struct drm_display_mode *copy = allocate(sizeof(*copy));

    (void)dev;
    *copy = *mode;
    return copy;
}
static void drm_mode_set_name(struct drm_display_mode *mode)
{
    assert(mode);
}
static void drm_mode_set_crtcinfo(struct drm_display_mode *mode, int flags)
{
    assert(!flags);
    mode->crtc_hdisplay = mode->hdisplay;
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare" /* the kernel builds without it */
#include "mid-bios.current.inc"
#pragma GCC diagnostic pop

static struct drm_psb_private load(u32 address)
{
    struct drm_psb_private p = {.dev.dev = &graphics.dev};

    warnings = errors = maps = 0;
    table_address = address;
    assert(!mid_chip_setup(&p.dev));
    assert(!references && !mapped && !allocated);
    return p;
}

static void fuses(void)
{
    static const unsigned int megahertz[8] = {200, 100, 166}; /* the rest is no clock */
    struct drm_psb_private p;

    for (u32 code = 0; code < 8; code++) {
        const bool lvds = code & 1;

        panel_fuse = lvds ? 1u << 11 : ~(1u << 11);
        clock_fuse = code << 12 | (lvds ? ~0x7000U : 0);
        p = load(0);
        assert(p.core_freq == megahertz[code] && warnings == (code > 2));
        assert(!p.iLVDS_enable == !lvds && p.is_lvds_on == lvds && !p.has_gct && errors == 1);
    }
    no_bridge = true;
    p = load(0);
    assert(!p.core_freq && !p.iLVDS_enable && warnings == 1);
    no_bridge = false;
    clock_fuse = 0;
}

/* A panel's numbers, as its timing bytes give them: each with a high part. N tells panels apart. */
struct timing {
    u32 clock, hactive, hblank, hoffset, hpulse, vactive, vblank, voffset, vpulse;
};
static struct timing timing_of(u32 n)
{
    return (struct timing){.clock = 7233 + n,
                           .hactive = 1600 + n,
                           .hblank = 400 + n,
                           .hoffset = 304 + n,
                           .hpulse = 272 + n,
                           .vactive = 768 + n,
                           .vblank = 266 + n,
                           .voffset = 19 + n,
                           .vpulse = 38 + n};
}
/* The 18 bytes of an EDID's detailed timing. */
static void detailed(u8 *at, struct timing t)
{
    const u8 bytes[18] = {
        (u8)t.clock,
        (u8)(t.clock >> 8),
        (u8)t.hactive,
        (u8)t.hblank,
        (u8)(t.hactive >> 8 << 4 | t.hblank >> 8),
        (u8)t.vactive,
        (u8)t.vblank,
        (u8)(t.vactive >> 8 << 4 | t.vblank >> 8),
        (u8)t.hoffset,
        (u8)t.hpulse,
        (u8)((t.voffset & 15) << 4 | (t.vpulse & 15)),
        (u8)(t.hoffset >> 8 << 6 | t.hpulse >> 8 << 4 | t.voffset >> 4 << 2 | t.vpulse >> 4),
        0x11,
        0x22,
        0x33,
        0x44,
        0x55,
        0x66};

    memcpy(at, bytes, sizeof(bytes));
}
/* Revision 0x10 has the same numbers as one string of bits, the lowest first. */
static void bits(u8 *at, struct timing t)
{
    const struct {
        u32 value, width;
    } field[] = {{t.clock, 16}, {t.hactive, 12}, {t.hblank, 12},  {t.hoffset, 10}, {t.hpulse, 10},
                 {1, 1},        {0, 3},          {t.vactive, 12}, {t.vblank, 12},  {t.voffset, 6},
                 {t.vpulse, 6}, {1, 1},          {0, 3}};
    unsigned int n = 0;

    for (unsigned int f = 0; f < sizeof(field) / sizeof(field[0]); f++)
        for (u32 i = 0; i < field[f].width; i++, n++)
            at[n / 8] = (u8)((at[n / 8] & ~(1u << n % 8)) | (field[f].value >> i & 1) << n % 8);
    assert(n == 13 * 8);
}
/* The panel's mode is T's, or none. */
static void check_mode(struct drm_psb_private *p, const struct timing *t)
{
    struct psb_intel_mode_device device = {0};
    const struct drm_display_mode *m;

    oaktrail_lvds_get_configuration_mode(&p->dev, &device);
    m = device.panel_fixed_mode;
    assert(!m == !t);
    if (!t)
        return;
    assert(m->clock == (int)t->clock * 10);
    assert(m->hdisplay == (int)t->hactive && m->htotal == (int)(t->hactive + t->hblank));
    assert(m->hsync_start == (int)(t->hactive + t->hoffset));
    assert(m->hsync_end == m->hsync_start + (int)t->hpulse);
    assert(m->vdisplay == (int)t->vactive && m->vtotal == (int)(t->vactive + t->vblank));
    assert(m->vsync_start == (int)(t->vactive + t->voffset));
    assert(m->vsync_end == m->vsync_start + (int)t->vpulse);
    assert(m->crtc_hdisplay == m->hdisplay);
    kfree(device.panel_fixed_mode);
}
static void word(u8 *at, u32 value, int bytes)
{
    for (int i = 0; i < bytes; i++)
        at[i] = (u8)(value >> 8 * i);
}

/* A table of revision REVISION whose boot panel is BOOT, of four panels or, in revision 0x10, of
 * PANELS. */
static void write_table(u8 revision, u8 boot, u8 panels)
{
    /* each panel's bytes, and where its timing and its MIPI word lie among them */
    const int size = revision == 0x10 ? 28 : revision ? 36 : 38, head = revision == 0x10 ? 16 : 8;
    const int time = revision == 0x10 ? 0 : revision ? 13 : 16;
    const int mipi = revision == 0x10 ? 13 : revision ? 34 : 36;

    /* the receivers of the panels lie behind them in the older revisions */
    table_bytes = (size_t)(head + panels * size + (revision == 0x10 ? 0 : 4 * 2));
    memset(memory, 0xee, sizeof(memory));
    memcpy(memory, "$GCT", 4);
    memory[4] = revision;
    if (revision == 0x10) {
        memory[8] = panels;
        memory[9] = boot;
    } else {
        /* the header, the kinds, the panels and their receivers */
        memory[5] = (u8)table_bytes;
        memory[7] = (u8)(2 | boot << 4 | 1 << 6);
    }
    for (u8 n = 0; n < panels; n++) {
        u8 *panel = memory + head + n * size;

        if (revision == 0x10) {
            bits(panel + time, timing_of(n));
        } else {
            detailed(panel + time, timing_of(n));
            word(panel, 0x80300000U + n, 4);
        }
        word(panel + mipi, 0x100U + n, 2);
    }
}
static void tables(void)
{
    static const u8 revisions[] = {0, 1, 0x10};
    struct drm_display_mode firmware[2] = {{.clock = 1000, .hdisplay = 800},
                                           {.clock = 2000, .hdisplay = 1024}};
    struct psb_intel_mode_device device = {0};
    struct drm_psb_private p;

    for (int r = 0; r < 3; r++) {
        const u8 revision = revisions[r];

        for (u8 boot = 0; boot < 4; boot++) {
            const struct timing t = timing_of(boot);

            write_table(revision, boot, 4);
            p = load(TABLE);
            assert(p.has_gct && !errors && !warnings && p.gct_data.bpi == boot);
            assert(p.gct_data.Panel_MIPI_Display_Descriptor == 0x100 + boot);
            if (revision != 0x10)
                assert(p.gct_data.pt == 2 && p.gct_data.Panel_Port_Control == 0x80300000U + boot);
            check_mode(&p, &t);
        }
        /* any mapping of the three that fails */
        for (map_fails = 1; map_fails <= 3; map_fails++) {
            p = load(TABLE);
            assert(!p.has_gct && errors == 1 && maps == map_fails);
        }
        map_fails = 0;
    }
    /* revision 0x10 says how many panels it has: none, or a boot panel behind them, is no table */
    for (u8 panels = 0; panels < 4; panels++)
        for (int far = 0; far < 2; far++) {
            write_table(0x10, far ? 0xff : panels, panels);
            p = load(TABLE);
            assert(!p.has_gct && errors == 1);
            check_mode(&p, NULL);
        }
    write_table(0x10, 0, 4);
    memory[4] = 2; /* a revision nobody knows */
    p = load(TABLE);
    assert(!p.has_gct && errors == 2);
    write_table(0, 0, 4);
    memory[3] = 'X';
    p = load(TABLE);
    assert(!p.has_gct && errors == 1 && maps == 1);
    write_table(0, 0, 4);
    no_graphics = true;
    p = load(TABLE);
    assert(!p.has_gct && warnings == 1 && !maps);
    no_graphics = false;

    /* without a table: the mode of the video BIOS, the output's own before the panel's, or none */
    check_mode(&p, NULL);
    p.lfp_lvds_vbt_mode = &firmware[1];
    for (int own = 1; own >= 0; own--) {
        device.vbt_mode = own ? &firmware[0] : NULL;
        oaktrail_lvds_get_configuration_mode(&p.dev, &device);
        assert(device.panel_fixed_mode != &firmware[!own]);
        assert(device.panel_fixed_mode->clock == firmware[!own].clock);
        assert(device.panel_fixed_mode->crtc_hdisplay == firmware[!own].hdisplay);
        kfree(device.panel_fixed_mode);
    }
    assert(!allocated);
}
int main(void)
{
    fuses();
    tables();
    puts("PASS: the fuses and the panel table of an Oak Trail board");
    return 0;
}
