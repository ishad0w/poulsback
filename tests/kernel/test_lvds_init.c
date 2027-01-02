// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes psb_intel_lvds_init from kernel/gma500/psb_intel_lvds.c:
 * when no LVDS mode is found, the error path deletes the LVDSBLC_B
 * backlight bus and leaves no pointer to it, so the unload's delete of
 * dev_priv->lvds_i2c_bus deletes nothing twice; with a mode the bus stays
 * published for the unload. The mode the firmware left on a lit panel is read back on Poulsbo alone.
 * With a panel, a backlight-on delay that the firmware left at zero becomes 250 ms,
 * written under the sequencer's key, with PP_CONTROL put back; a delay it set stays.
 * And oaktrail_lvds_init with psb_intel_lvds_destroy (the connector's destroy,
 * Oak Trail adapter 1): the adapter i2c_get_adapter finds by
 * number is another owner's (or this module's GMBUS pin), so its reference is
 * returned by the end of init and it never becomes connector->ddc, which the
 * destroy deletes and frees as a gma_i2c_chan; only the GPIO DDC bus the init
 * created does; every panel mode it finds is rounded to the PLL's clock.
 * After either init the unload's psb_intel_destroy_bios and the destroys of the
 * encoder and the connector free everything allocated, once.
 * On Tunnel Creek (HW-TNC-002) the init never looks adapter 1 up: the panel's
 * EDID comes from the GPIO bus alone. There a missing VBT, EDID or panel is information,
 * elsewhere an error. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned int u32;
#define GFP_KERNEL 0
#define KERN_ERR "3"
#define KERN_INFO "6"
#define GPIOB 0x5014
#define GPIOC 0x5018
#define LVDS 0x61180
#define LVDS_PIPEB_SELECT (1U << 30)
#define LVDS_PORT_EN (1U << 31)
#define PP_CONTROL 0x61204
#define PANEL_UNLOCK_REGS (0xabcdU << 16)
#define PANEL_UNLOCK_MASK (0xffffU << 16)
#define LVDSPP_ON 0x61208
#define PANEL_LIGHT_ON_DELAY_MASK 0x1fff
#define DRM_MODE_CONNECTOR_LVDS 7
#define DRM_MODE_ENCODER_LVDS 3
#define DRM_MODE_SCALE_FULLSCREEN 1
#define DRM_MODE_TYPE_PREFERRED (1 << 3)
#define BRIGHTNESS_MAX_LEVEL 100
#define INTEL_OUTPUT_LVDS 4
#define SubPixelHorizontalRGB 1
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
static bool model_tnc;
#define IS_TNC(d) ((void)(d), model_tnc)
/* The level of the last line with each text. */
static char said_vbt, said_ddc, said_modes;
static void says(const char *level, const char *text)
{
    if (strstr(text, "VBT signature missing"))
        said_vbt = level[0];
    if (strstr(text, "No ddc adapter"))
        said_ddc = level[0];
    if (strstr(text, "Found no modes"))
        said_modes = level[0];
}
#define dev_err(d, ...) ((void)(d), says(KERN_ERR, "" __VA_ARGS__))
#define dev_printk(l, d, ...) ((void)(d), says(l, "" __VA_ARGS__))
#define DRM_DEBUG_KMS(...) ((void)0)
#define MRST_PANEL_8TO6_DITHER_ENABLE (1U << 25)
#define ERR_PTR(e) ((void *)(long)(e))
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define IS_ERR_OR_NULL(p) (!(p) || IS_ERR(p))
#define ENODEV 19

struct list_head {
    struct list_head *next, *prev;
};
#define list_for_each_entry(pos, head, member)                                                     \
    for (pos = container_of((head)->next, __typeof__(*pos), member); &pos->member != (head);       \
         pos = container_of(pos->member.next, __typeof__(*pos), member))
struct mutex {
    int locked;
};
static void mutex_init(struct mutex *m)
{
    m->locked = 0;
}
static void mutex_lock(struct mutex *m)
{
    assert(!m->locked);
    m->locked = 1;
}
static void mutex_unlock(struct mutex *m)
{
    assert(m->locked);
    m->locked = 0;
}
struct i2c_adapter {
    int unused;
};
struct gma_i2c_chan {
    struct i2c_adapter base;
    u32 target_addr;
    bool live;
};
struct drm_display_mode {
    int type;
    struct list_head head;
};
struct drm_device;
struct drm_mode_object {
    int unused;
};
struct drm_connector {
    struct drm_mode_object base;
    struct drm_device *dev;
    struct i2c_adapter *ddc;
    struct list_head probed_modes;
    struct {
        int subpixel_order;
    } display_info;
    bool interlace_allowed, doublescan_allowed;
};
struct drm_encoder {
    const struct drm_encoder_funcs *funcs;
};
struct drm_encoder_funcs {
    void (*destroy)(struct drm_encoder *);
};
struct drm_crtc {
    int unused;
};
struct drm_property {
    int unused;
};
struct drm_device {
    void *dev;
    struct {
        struct drm_property *scaling_mode_property;
        struct mutex mutex;
    } mode_config;
};
struct psb_intel_mode_device {
    struct mutex backlight_lock;
    struct drm_display_mode *panel_fixed_mode;
    bool panel_wants_dither;
};
struct vbt_header;
struct drm_crtc;
struct drm_device;
struct psb_ops {
    struct drm_display_mode *(*lit_panel_mode)(struct drm_device *, struct drm_crtc *);
};
struct drm_psb_private {
    struct {
        struct vbt_header *vbt;
    } opregion;
    const struct psb_ops *ops;
    struct psb_intel_mode_device mode_dev;
    struct drm_property *backlight_property;
    struct gma_i2c_chan *lvds_i2c_bus;
    struct drm_display_mode *lfp_lvds_vbt_mode, *sdvo_lvds_vbt_mode;
    void *lvds_bl, *child_dev;
    bool is_lvds_on, has_gct, lvds_dither;
    struct {
        u32 Panel_Port_Control;
    } gct_data;
    u32 lpc_gpio_base;
};
struct gma_encoder {
    struct drm_encoder base;
    void *dev_priv;
    int type;
};
struct gma_connector {
    struct drm_connector base;
    void (*save)(struct drm_connector *);
    int (*restore)(struct drm_connector *);
    void (*apply)(struct drm_connector *);
};
static struct drm_psb_private psb;
static struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    (void)dev;
    return &psb;
}
/* Every allocation that is not freed yet: a kfree takes a live one. */
static const void *allocated[16];
static void *kzalloc(size_t size, int flags)
{
    unsigned int i = 0;
    (void)flags;
    while (allocated[i])
        assert(++i < sizeof(allocated) / sizeof(allocated[0]));
    void *p = calloc(1, size);
    allocated[i] = p;
    return p;
}
#define kzalloc_obj(object) kzalloc(sizeof(object), GFP_KERNEL)
static void kfree(const void *p)
{
    unsigned int i = 0;
    if (!p)
        return;
    while (allocated[i] != p)
        assert(++i < sizeof(allocated) / sizeof(allocated[0]));
    allocated[i] = NULL;
    free((void *)p);
}
/* The device's own: freed at its release, before its mode config. */
static void *managed;
static void *drmm_kzalloc(struct drm_device *dev, size_t size, int flags)
{
    (void)dev;
    assert(!managed);
    return managed = kzalloc(size, flags);
}
static bool all_freed(void)
{
    for (unsigned int i = 0; i < sizeof(allocated) / sizeof(allocated[0]); i++)
        if (allocated[i])
            return false;
    return true;
}

/* Registered adapters: each create registers one, each destroy must delete a
 * live one (a second delete of a freed bus is the bug). */
static struct gma_i2c_chan chans[4];
static int chan_count, live_chans;
static struct gma_i2c_chan *gma_i2c_create(struct drm_device *dev, u32 reg, const char *name)
{
    (void)dev;
    (void)reg;
    (void)name;
    assert(chan_count < 4);
    struct gma_i2c_chan *chan = &chans[chan_count++];
    chan->live = true;
    live_chans++;
    return chan;
}
static void gma_i2c_destroy(struct gma_i2c_chan *chan)
{
    if (!chan)
        return;
    /* Only a bus gma_i2c_create made: never another owner's adapter. */
    assert(chan >= chans && chan < chans + 4);
    assert(chan->live);
    chan->live = false;
    live_chans--;
}
static void psb_intel_lvds_save(struct drm_connector *c)
{
    (void)c;
}
static int psb_intel_lvds_restore(struct drm_connector *c)
{
    (void)c;
    return 0;
}
static void psb_intel_lvds_apply(struct drm_connector *c)
{
    (void)c;
}
static const int psb_intel_lvds_connector_funcs, psb_intel_lvds_helper_funcs,
    psb_intel_lvds_connector_helper_funcs;
static struct drm_connector *last_connector;
static int drm_connector_init_with_ddc(struct drm_device *dev, struct drm_connector *c,
                                       const int *funcs, int type, struct i2c_adapter *ddc)
{
    (void)funcs;
    (void)type;
    last_connector = c;
    c->dev = dev;
    c->ddc = ddc;
    c->probed_modes.next = c->probed_modes.prev = &c->probed_modes;
    return 0;
}
/* Oak Trail's init: drm_connector_init, then connector->ddc set by hand. */
static int drm_connector_init(struct drm_device *dev, struct drm_connector *c, const int *funcs,
                              int type)
{
    return drm_connector_init_with_ddc(dev, c, funcs, type, NULL);
}
static const int oaktrail_lvds_helper_funcs;
#define to_gma_connector(c) container_of(c, struct gma_connector, base)
#define to_gma_encoder(e) container_of(e, struct gma_encoder, base)
#define to_gma_i2c_chan(a) container_of(a, struct gma_i2c_chan, base)
/* The adapter by number (another owner's, with a module and device reference
 * each lookup) and the panel's EDID on it or on the GPIO bus. */
static struct i2c_adapter foreign;
static bool foreign_present, edid_on_foreign, edid_on_gpio, gpio_bus_fails, config_mode;
static int foreign_refs, foreign_lookups;
static struct i2c_adapter *i2c_get_adapter(int nr)
{
    assert(nr == 1);
    foreign_lookups++;
    if (!foreign_present)
        return NULL;
    foreign_refs++;
    return &foreign;
}
static void i2c_put_adapter(struct i2c_adapter *adap)
{
    assert(adap == &foreign && foreign_refs > 0);
    foreign_refs--;
}
struct edid {
    int unused;
};
static struct edid *drm_get_edid(struct drm_connector *c, struct i2c_adapter *adap)
{
    (void)c;
    if (adap == &foreign ? !edid_on_foreign : !edid_on_gpio)
        return NULL;
    return kzalloc(sizeof(struct edid), GFP_KERNEL);
}
static void drm_connector_update_edid_property(struct drm_connector *c, struct edid *e)
{
    (void)c;
    (void)e;
}
static struct drm_display_mode edid_mode = {.type = DRM_MODE_TYPE_PREFERRED};
static void drm_add_edid_modes(struct drm_connector *c, struct edid *e)
{
    (void)e;
    edid_mode.head.next = edid_mode.head.prev = &c->probed_modes;
    c->probed_modes.next = c->probed_modes.prev = &edid_mode.head;
}
static struct gma_i2c_chan *gma_i2c_create(struct drm_device *dev, u32 reg, const char *name);
static struct gma_i2c_chan *oaktrail_lvds_i2c_init(struct drm_device *dev)
{
    return gpio_bus_fails ? ERR_PTR(-ENODEV) : gma_i2c_create(dev, 0, "LVDSDDC_C");
}
static struct drm_display_mode *drm_mode_duplicate(struct drm_device *dev,
                                                   const struct drm_display_mode *m);
static struct drm_display_mode config_panel = {.type = 0};
static void oaktrail_lvds_get_configuration_mode(struct drm_device *dev,
                                                 struct psb_intel_mode_device *mode_dev)
{
    mode_dev->panel_fixed_mode = config_mode ? drm_mode_duplicate(dev, &config_panel) : NULL;
}
/* The panel mode's PLL rounding (test_display_modeset.c checks the helper itself). */
static const struct drm_display_mode *clocked_mode;
static void oaktrail_lvds_panel_clock(struct drm_device *dev, struct drm_display_mode *mode)
{
    (void)dev;
    clocked_mode = mode;
}
static struct drm_encoder *last_encoder;
static int drm_encoder_init(struct drm_device *dev, struct drm_encoder *e,
                            const struct drm_encoder_funcs *funcs, int type, const char *name)
{
    (void)dev;
    (void)type;
    (void)name;
    last_encoder = e;
    e->funcs = funcs;
    return 0;
}
static void gma_connector_attach_encoder(struct gma_connector *c, struct gma_encoder *e)
{
    (void)c;
    (void)e;
}
static void drm_encoder_helper_add(struct drm_encoder *e, const int *funcs)
{
    (void)e;
    (void)funcs;
}
static void drm_connector_helper_add(struct drm_connector *c, const int *funcs)
{
    (void)c;
    (void)funcs;
}
static void drm_object_attach_property(struct drm_mode_object *o, struct drm_property *p, int v)
{
    (void)o;
    (void)p;
    (void)v;
}
static void psb_intel_ddc_get_modes(struct drm_connector *c, struct i2c_adapter *a)
{
    (void)c;
    (void)a;
}
static struct drm_display_mode *drm_mode_duplicate(struct drm_device *dev,
                                                   const struct drm_display_mode *m)
{
    (void)dev;
    struct drm_display_mode *copy = kzalloc(sizeof(*copy), GFP_KERNEL);
    *copy = *m;
    return copy;
}
static void drm_mode_destroy(struct drm_device *dev, struct drm_display_mode *m)
{
    (void)dev;
    kfree(m);
}
/* The firmware left the panel lit, with a mode that the chip can take or not. */
static bool lvds_on, mode_fits = true;
/* The panel power sequencer's control word and its power-on delays. */
static u32 pp_control, pp_on;
static int pp_writes;
#define REG_READ(reg) reg_read(dev, reg)
#define REG_WRITE(reg, value) reg_write(dev, reg, value)
static u32 reg_read(struct drm_device *dev, u32 reg)
{
    (void)dev;
    if (reg == PP_CONTROL)
        return pp_control;
    if (reg == LVDSPP_ON)
        return pp_on;
    assert(reg == LVDS);
    return lvds_on ? LVDS_PORT_EN : 0;
}
/* The sequencer drops a write to its delays without the key. */
static void reg_write(struct drm_device *dev, u32 reg, u32 value)
{
    (void)dev;
    pp_writes++;
    if (reg == PP_CONTROL)
        pp_control = value;
    else {
        assert(reg == LVDSPP_ON);
        if ((pp_control & PANEL_UNLOCK_MASK) == PANEL_UNLOCK_REGS)
            pp_on = value;
    }
}
static struct drm_crtc *psb_intel_get_crtc_from_pipe(struct drm_device *dev, int pipe)
{
    static struct drm_crtc crtc;
    (void)dev;
    (void)pipe;
    return &crtc;
}
static struct drm_display_mode *lit_panel_mode(struct drm_device *dev, struct drm_crtc *crtc)
{
    (void)dev;
    (void)crtc;
    return mode_fits ? kzalloc(sizeof(struct drm_display_mode), GFP_KERNEL) : NULL;
}
static void drm_encoder_cleanup(struct drm_encoder *e)
{
    (void)e;
}
static void drm_connector_cleanup(struct drm_connector *c)
{
    (void)c;
}
/* A video BIOS without a VBT, or with one. */
typedef uint8_t u8;
#define __iomem
struct pci_dev {
    int unused;
};
struct vbt_header {
    u8 signature[20];
    u32 bdb_offset;
};
struct bdb_header {
    int unused;
};
static struct pci_dev pci;
static u8 rom[64];
static int rom_maps, parses;
static struct pci_dev *to_pci_dev(void *dev)
{
    (void)dev;
    return &pci;
}
static void *pci_map_rom(struct pci_dev *pdev, size_t *size)
{
    (void)pdev;
    rom_maps++;
    *size = sizeof(rom);
    return rom;
}
static void pci_unmap_rom(struct pci_dev *pdev, void *bios)
{
    (void)pdev;
    assert(bios == rom);
    rom_maps--;
}
#define PARSE(name)                                                                                \
    static void name(struct drm_psb_private *p, struct bdb_header *bdb)                            \
    {                                                                                              \
        (void)p;                                                                                   \
        assert((u8 *)bdb == rom + 8 + 32);                                                         \
        parses++;                                                                                  \
    }
PARSE(parse_lfp_panel_data)
PARSE(parse_sdvo_panel_data)
PARSE(parse_sdvo_device_mapping)
PARSE(parse_general_features)
PARSE(parse_driver_features)
PARSE(parse_device_mapping)
PARSE(parse_backlight_data)
/* gma500's psb_intel_init_bios names a second vbt and counts in an int. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "lvds-init.current.inc"
#pragma GCC diagnostic pop

static void firmware_tables(struct drm_device *dev)
{
    struct vbt_header vbt = {.signature = "$VBT", .bdb_offset = 32};

    for (int chip = 0; chip < 2; chip++) {
        model_tnc = chip;
        said_vbt = 0;
        assert(psb_intel_init_bios(dev) && !rom_maps && !parses);
        assert(said_vbt == (chip ? '6' : '3'));
    }
    model_tnc = false;
    memcpy(rom + 8, &vbt, sizeof(vbt));
    said_vbt = 0;
    assert(!psb_intel_init_bios(dev) && !rom_maps && parses == 7 && !said_vbt);
}

/* The unload, then drm_mode_config_cleanup at the device's release: the
 * encoders' destroy before the connectors'. */
static void teardown(struct drm_device *dev, bool panel)
{
    psb.child_dev = kzalloc(1, GFP_KERNEL);
    psb_intel_destroy_bios(dev);
    kfree(managed);
    managed = NULL;
    if (panel) {
        last_encoder->funcs->destroy(last_encoder);
        psb_intel_lvds_destroy(last_connector);
    }
    assert(!live_chans && all_freed());
}

int main(void)
{
    struct psb_intel_mode_device *mode_dev = &psb.mode_dev;
    struct drm_device dev = {0};
    static const struct psb_ops ops = {.lit_panel_mode = lit_panel_mode};
    enum { NO_MODE, VBT_MODE, LIT, LIT_UNFIT, MODES };
    psb.ops = &ops;
    for (int from = 0; from < MODES; from++) {
        bool with_mode = from == VBT_MODE || from == LIT;
        lvds_on = from == LIT || from == LIT_UNFIT;
        mode_fits = from != LIT_UNFIT;
        memset(chans, 0, sizeof(chans));
        chan_count = live_chans = 0;
        psb.lvds_i2c_bus = NULL;
        mode_dev->panel_fixed_mode = NULL;
        psb.lfp_lvds_vbt_mode =
            from == VBT_MODE ? kzalloc(sizeof(struct drm_display_mode), GFP_KERNEL) : NULL;
        pp_control = 1;
        pp_on = 0x00320000;
        pp_writes = 0;
        psb_intel_lvds_init(&dev, mode_dev);
        /* 250 ms, the panel's own power-up delay and the lock kept; none without a panel. */
        assert(pp_control == 1 && pp_on == (with_mode ? 0x003209c4 : 0x00320000));
        assert(with_mode || !pp_writes);
        assert(chan_count == 2 && !dev.mode_config.mutex.locked);
        if (with_mode) {
            /* The DDC bus and the backlight bus stay; the unload deletes it. */
            assert(live_chans == 2 && psb.lvds_i2c_bus == &chans[1] && chans[1].live);
            assert(mode_dev->panel_fixed_mode);
        } else {
            /* Both buses deleted, nothing left for the unload to delete. */
            assert(!live_chans && !psb.lvds_i2c_bus && !mode_dev->panel_fixed_mode);
        }
        /* psb_driver_unload's delete of the published bus. */
        gma_i2c_destroy(psb.lvds_i2c_bus);
        assert(live_chans == with_mode);
        teardown(&dev, with_mode);
    }
    /* A delay that the firmware set, however short, is its own. */
    pp_on = 1;
    pp_writes = 0;
    psb_intel_lvds_light_on_delay(&dev);
    assert(pp_on == 1 && !pp_writes);
    psb.lfp_lvds_vbt_mode = NULL;
    /* Oak Trail: adapter 1 present or not, the EDID on it, on the GPIO bus
     * (created or refused) or nowhere, a configuration mode or none. */
    static const struct {
        bool present, on_foreign, gpio, on_gpio, gpio_fails, config, ddc_gpio, panel;
    } cases[] = {
        {true, true, true, false, false, false, false, true},    /* EDID on adapter 1 */
        {true, false, true, true, false, false, true, true},     /* EDID on the GPIO bus */
        {true, false, false, false, false, true, false, true},   /* configuration mode */
        {true, false, true, false, true, true, false, true},     /* GPIO bus refused */
        {true, false, false, false, false, false, false, false}, /* no mode: err_unlock */
        {false, false, true, true, false, false, true, true},    /* no adapter 1 */
    };
    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(chans, 0, sizeof(chans));
        chan_count = live_chans = foreign_refs = 0;
        mode_dev->panel_fixed_mode = NULL;
        last_connector = NULL;
        clocked_mode = NULL;
        psb.lpc_gpio_base = cases[i].gpio ? 0x1000 : 0;
        foreign_present = cases[i].present;
        edid_on_foreign = cases[i].on_foreign;
        edid_on_gpio = cases[i].on_gpio;
        gpio_bus_fails = cases[i].gpio_fails;
        config_mode = cases[i].config;
        said_modes = said_ddc = 0;
        oaktrail_lvds_init(&dev, mode_dev);
        assert(!dev.mode_config.mutex.locked && said_modes == (cases[i].panel ? 0 : '3'));
        /* No EDID on either bus. */
        assert(said_ddc == (cases[i].on_foreign || cases[i].on_gpio ? 0 : '3'));
        /* Adapter 1's reference is returned whatever the init found. */
        assert(foreign_refs == 0);
        if (!cases[i].panel) {
            assert(!live_chans && !mode_dev->panel_fixed_mode && !clocked_mode);
            teardown(&dev, false);
            continue;
        }
        /* The EDID and the configuration paths alike list the panel mode at the PLL's clock. */
        assert(mode_dev->panel_fixed_mode && last_connector);
        assert(clocked_mode == mode_dev->panel_fixed_mode);
        assert(last_connector->ddc == (cases[i].ddc_gpio ? &chans[0].base : NULL));
        /* The connector's destroy deletes only the init's own GPIO bus. */
        teardown(&dev, true);
        assert(foreign_refs == 0);
    }
    /* Tunnel Creek: adapter 1 present with an EDID, never looked up; the GPIO bus's EDID. */
    {
        memset(chans, 0, sizeof(chans));
        chan_count = live_chans = foreign_refs = foreign_lookups = 0;
        mode_dev->panel_fixed_mode = NULL;
        last_connector = NULL;
        clocked_mode = NULL;
        model_tnc = true;
        psb.lpc_gpio_base = 0x1000;
        foreign_present = edid_on_foreign = edid_on_gpio = true;
        gpio_bus_fails = config_mode = false;
        oaktrail_lvds_init(&dev, mode_dev);
        model_tnc = false;
        assert(!dev.mode_config.mutex.locked && !foreign_lookups && !foreign_refs);
        assert(mode_dev->panel_fixed_mode && last_connector &&
               last_connector->ddc == &chans[0].base);
        teardown(&dev, true);
        assert(foreign_refs == 0);
    }
    /* And no panel there. */
    model_tnc = true;
    edid_on_gpio = false;
    mode_dev->panel_fixed_mode = NULL;
    said_modes = said_ddc = 0;
    oaktrail_lvds_init(&dev, mode_dev);
    assert(said_modes == '6' && said_ddc == '6' && !mode_dev->panel_fixed_mode);
    teardown(&dev, false);
    model_tnc = false;
    firmware_tables(&dev);
    puts("lvds init PASS");
    return 0;
}
