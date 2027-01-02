// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes gma500's parse_backlight_data and psb_backlight_setup from
 * kernel/gma500 on video BIOS tables: the panel's own entry gives the PWM period
 * and starts the lid work; a table without the backlight block, without an entry
 * for its panel or with a PWM frequency of 0 has no backlight data, so the setup
 * refuses and writes nothing. parse_device_mapping keeps the child devices that lie whole in their
 * block and have a type. No read leaves the block.
 * And its other parsers on tables written byte for byte: the mode of the LVDS panel and of one behind
 * an SDVO encoder, the dither, the spread spectrum clock, whether there is an LVDS panel at all, and
 * which SDVO port has the encoder of which address. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define __packed __attribute__((packed))
#define GFP_KERNEL 0
#define ENOENT 2
#define DRM_MODE_TYPE_PREFERRED (1 << 3)
#define DRM_MODE_FLAG_PHSYNC (1 << 0)
#define DRM_MODE_FLAG_NHSYNC (1 << 1)
#define DRM_MODE_FLAG_PVSYNC (1 << 2)
#define DRM_MODE_FLAG_NVSYNC (1 << 3)
#define ERANGE 34
#define PSB_MAX_BRIGHTNESS 100
#define BLC_PWM_CTL 0x61254
#define dev_err(d, ...) ((void)(d))
#define dev_dbg(d, ...) ((void)(d))
#define DRM_DEBUG_KMS(...) ((void)0)
#define kzalloc_obj(obj) calloc(1, sizeof(obj))
#define kzalloc_objs(obj, n) calloc(n, sizeof(obj))
#define kfree(p) free(p)
#include "intel_bios.h"

struct drm_display_mode {
    int hdisplay, hsync_start, hsync_end, htotal, vdisplay, vsync_start, vsync_end, vtotal, clock;
    unsigned int type, flags;
    bool named;
};
static void drm_mode_set_name(struct drm_display_mode *mode)
{
    mode->named = mode->hdisplay && mode->vdisplay;
}
#define drm_mode_debug_printmodeline(mode) ((void)(mode))

struct drm_device {
    void *dev;
};
struct drm_psb_private {
    struct drm_device dev;
    struct bdb_lvds_backlight *lvds_bl;
    unsigned int core_freq;
    struct child_device_config *child_dev;
    int child_dev_num;
    struct sdvo_device_mapping {
        u8 initialized, dvo_port, target_addr, dvo_wiring, i2c_pin, i2c_speed, ddc_pin;
    } sdvo_mappings[2];
    struct drm_display_mode *lfp_lvds_vbt_mode, *sdvo_lvds_vbt_mode;
    unsigned int lvds_dither : 1, lvds_use_ssc : 1;
    int lvds_ssc_freq;
    bool lvds_enabled_in_vbt, dplla_96mhz;
};
#define to_drm_psb_private(d) ((struct drm_psb_private *)(d))

/* One table: the header, then blocks of an id, a size and the data. The parser reads a size where it
 * lies, as x86 does at any address; here every block starts at an odd one and has an odd size, for the
 * sanitizer. */
static u8 table[2048];
static struct bdb_header *const header = (struct bdb_header *)table;
static const u8 *backlight;
static size_t backlight_size;

static u8 *block(u8 id, u16 size)
{
    u8 *at = table + header->bdb_size;

    assert(at + 3 + size <= table + sizeof(table));
    at[0] = id;
    memcpy(at + 1, &size, sizeof(size));
    header->bdb_size += 3 + size;
    return at + 3;
}

static void *kmemdup(const void *from, size_t size, int gfp)
{
    void *copy = malloc(size);

    (void)gfp;
    assert(copy && backlight && (const u8 *)from > backlight &&
           (const u8 *)from + size <= backlight + backlight_size);
    return memcpy(copy, from, size);
}

static u32 pwm, brightness, lids;
#define REG_WRITE(reg, value)                                                                      \
    do {                                                                                           \
        assert((reg) == BLC_PWM_CTL);                                                              \
        (void)dev_priv;                                                                            \
        pwm = (value);                                                                             \
    } while (0)
static void psb_intel_lvds_set_brightness(struct drm_device *dev, int level)
{
    (void)dev;
    brightness = (u32)level;
}
static void psb_lid_init(struct drm_psb_private *dev_priv)
{
    (void)dev_priv;
    lids++;
}
#include "vbt-backlight.current.inc"

static void new_table(void)
{
    memset(table, 0xff, sizeof(table));
    *header =
        (struct bdb_header){.header_size = sizeof(*header) | 1, .bdb_size = sizeof(*header) | 1};
}

/* The setup's result for a table with a backlight block of SIZE bytes (0: none), the entries' size
 * and one entry a panel, whose panel is PANEL; entry N asks for FREQ + N Hz. */
static int setup(u8 panel, u16 size, u16 freq)
{
    struct drm_psb_private priv = {.core_freq = 200};
    int ret;

    new_table();
    block(BDB_LVDS_OPTIONS, sizeof(struct bdb_lvds_options) | 1)[0] = panel;
    backlight = NULL;
    backlight_size = size;
    if (size) {
        u8 *data = block(BDB_LVDS_BACKLIGHT, size);

        data[0] = sizeof(struct bdb_lvds_backlight);
        for (u16 i = 0; 1 + (i + 1) * sizeof(struct bdb_lvds_backlight) <= size; i++) {
            struct bdb_lvds_backlight entry = {.type = 2, .freq = (u16)(freq + i)};

            memcpy(data + 1 + i * sizeof(entry), &entry, sizeof(entry));
        }
        backlight = data;
    }
    pwm = brightness = lids = 0;
    parse_backlight_data(&priv, header);
    ret = psb_backlight_setup(&priv.dev);
    free(priv.lvds_bl);
    return ret;
}

/* The number of child devices kept from a block of SIZE bytes whose entries say ENTRY bytes each.
 * Entry N has the type N, so the first has none; what lies behind the block has one. */
static int children(u16 size, u8 entry)
{
    struct drm_psb_private priv = {0};
    struct bdb_general_definitions defs = {.child_dev_size = entry};
    u8 *data;

    new_table();
    data = block(BDB_GENERAL_DEFINITIONS, size);
    memcpy(data, &defs, sizeof(defs));
    for (u16 i = 0; sizeof(defs) + (i + 1) * sizeof(struct child_device_config) <= size; i++) {
        struct child_device_config child = {.device_type = i};

        memcpy(data + sizeof(defs) + i * sizeof(child), &child, sizeof(child));
    }
    parse_device_mapping(&priv, header);
    for (int i = 0; i < priv.child_dev_num; i++)
        assert(priv.child_dev[i].device_type == i + 1);
    free(priv.child_dev);
    return priv.child_dev_num;
}

/* A panel's 18 timing bytes: 72.33 MHz, 1600 pixels and 400 of blanking, 768 lines and 266, a sync
 * after 304 pixels for 32 and after 3 lines for 6, both active low. Every number that has a high part
 * uses it. */
static const u8 timing[18] = {0x41, 0x1c, 0x40, 0x90, 0x61, 0x00, 0x0a, 0x31, 0x30,
                              0x20, 0x36, 0x40, 0x11, 0x22, 0x33, 0x44, 0x55, 0x18};
enum { HBLANK = 3, HIGH = 4, VBLANK = 6, VHIGH = 7, SYNCS = 17 };
static void check_mode(const struct drm_display_mode *m, int htotal, int vtotal, unsigned int flags)
{
    assert(m && m->clock == 72330 && m->type == DRM_MODE_TYPE_PREFERRED && m->named);
    assert(m->hdisplay == 1600 && m->hsync_start == 1904 && m->hsync_end == 1936);
    assert(m->vdisplay == 768 && m->vsync_start == 771 && m->vsync_end == 777);
    assert(m->htotal == htotal && m->vtotal == vtotal && m->flags == flags);
}

/* The mode of the LVDS panel of type PANEL, whose timing is TIMES; the other panels have 0xff. */
static struct drm_display_mode *panel_mode(u8 panel, const u8 *times, bool data, bool dither)
{
    struct drm_psb_private priv = {.lvds_dither = !dither};
    u8 *options;

    new_table();
    options = block(BDB_LVDS_OPTIONS, sizeof(struct bdb_lvds_options) | 1);
    options[0] = panel;
    options[2] = dither ? 0x20 : 0xdf;
    if (data) {
        u8 *entry = block(BDB_LVDS_LFP_DATA, sizeof(struct bdb_lvds_lfp_data) | 1);

        if (panel < 16)
            memcpy(entry + panel * sizeof(struct bdb_lvds_lfp_data_entry) +
                       offsetof(struct bdb_lvds_lfp_data_entry, dvo_timing),
                   times, sizeof(timing));
    }
    parse_lfp_panel_data(&priv, header);
    assert(priv.lvds_dither == dither);
    return priv.lfp_lvds_vbt_mode;
}
static void panel_modes(void)
{
    static const u8 none[sizeof(timing)];
    struct drm_psb_private priv = {.lvds_dither = 1};
    struct drm_display_mode *mode;
    u8 changed[sizeof(timing)];

    for (u8 panel = 0; panel < 16; panel += 5) {
        mode = panel_mode(panel, timing, true, panel & 1);
        check_mode(mode, 2000, 1034, DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC);
        free(mode);
    }
    for (unsigned int high = 1; high < 4; high++) { /* bit 0: the line's sync, bit 1: the frame's */
        memcpy(changed, timing, sizeof(timing));
        changed[SYNCS] |= (u8)((high & 1 ? 0x40 : 0) | (high & 2 ? 0x20 : 0));
        mode = panel_mode(2, changed, true, true);
        check_mode(mode, 2000, 1034,
                   (high & 1 ? DRM_MODE_FLAG_PHSYNC : DRM_MODE_FLAG_NHSYNC) |
                       (high & 2 ? DRM_MODE_FLAG_PVSYNC : DRM_MODE_FLAG_NVSYNC));
        free(mode);
    }
    /* totals within the sync, as some tables have them, end one after it */
    memcpy(changed, timing, sizeof(timing));
    changed[HBLANK] = changed[VBLANK] = 8;
    changed[HIGH] &= 0xf0, changed[VHIGH] &= 0xf0;
    mode = panel_mode(2, changed, true, false);
    check_mode(mode, 1937, 778, DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC);
    free(mode);
    /* no timing, no panel type, no block of panels: the dither is the table's still */
    assert(!panel_mode(2, none, true, true));
    assert(!panel_mode(0xff, timing, true, true));
    assert(!panel_mode(2, timing, false, true));
    new_table();
    parse_lfp_panel_data(&priv, header);
    assert(!priv.lfp_lvds_vbt_mode && !priv.lvds_dither);
}

/* The panel behind an SDVO encoder: entry PANEL of a block of bare timings. */
static void sdvo_panel_modes(void)
{
    struct drm_display_mode stale = {0};

    for (unsigned int have = 0; have < 4; have++) { /* bit 0: the options, bit 1: the timings */
        struct drm_psb_private priv = {.sdvo_lvds_vbt_mode = &stale};

        new_table();
        if (have & 1)
            block(BDB_SDVO_LVDS_OPTIONS, sizeof(struct bdb_sdvo_lvds_options) | 1)[2] = 3;
        if (have & 2)
            memcpy(block(BDB_SDVO_PANEL_DTDS, 4 * sizeof(timing) + 1) + 3 * sizeof(timing), timing,
                   sizeof(timing));
        parse_sdvo_panel_data(&priv, header);
        assert(!priv.sdvo_lvds_vbt_mode == (have != 3));
        if (have == 3)
            check_mode(priv.sdvo_lvds_vbt_mode, 2000, 1034,
                       DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC);
        free(priv.sdvo_lvds_vbt_mode);
    }
}

/* A block of PANELS entries to the byte, or one byte less: an entry that the block does not hold whole
 * is no panel's, whatever mode the bytes behind it give. */
static void panels_behind_the_block(void)
{
    for (int i = 0; i < 2 * 2 * 3 * 5; i++) {
        const bool sdvo = i & 1, whole = i & 2;
        const u8 panels = (u8)(1 + i / 4 % 3), panel = (u8)(i / 12);
        const size_t size = sdvo ? sizeof(timing) : sizeof(struct bdb_lvds_lfp_data_entry);
        const size_t at = sdvo ? 0 : offsetof(struct bdb_lvds_lfp_data_entry, dvo_timing);
        struct drm_psb_private priv = {0};
        struct drm_display_mode *mode;
        u8 *data;

        new_table();
        if (sdvo)
            block(BDB_SDVO_LVDS_OPTIONS, sizeof(struct bdb_sdvo_lvds_options) | 1)[2] = panel;
        else
            block(BDB_LVDS_OPTIONS, sizeof(struct bdb_lvds_options) | 1)[0] = panel;
        data = block(sdvo ? BDB_SDVO_PANEL_DTDS : BDB_LVDS_LFP_DATA, (u16)(panels * size - !whole));
        memcpy(data + panel * size + at, timing, sizeof(timing));
        if (sdvo)
            parse_sdvo_panel_data(&priv, header);
        else
            parse_lfp_panel_data(&priv, header);
        mode = sdvo ? priv.sdvo_lvds_vbt_mode : priv.lfp_lvds_vbt_mode;
        assert(!mode == (panel >= panels - !whole));
        if (mode)
            check_mode(mode, 2000, 1034, DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC);
        free(mode);
    }
}

/* The single bits: a reference with spread spectrum at 100 or 96 MHz, an LVDS panel of any kind, and
 * 96 MHz for the first PLL. A table without their blocks changes nothing. */
static void features(void)
{
    struct drm_psb_private priv = {.lvds_ssc_freq = 7};

    for (unsigned int clock = 0; clock < 4; clock++) {
        new_table();
        block(BDB_GENERAL_FEATURES, sizeof(struct bdb_general_features))[1] =
            (u8)(0xf9 | clock << 1);
        priv.lvds_ssc_freq = 7;
        parse_general_features(&priv, header);
        assert(priv.lvds_use_ssc == (clock & 1));
        assert(priv.lvds_ssc_freq == (!(clock & 1) ? 7 : clock & 2 ? 100 : 96));
    }
    for (unsigned int bits = 0; bits < 8; bits++) {
        u8 *data;

        new_table();
        data = block(BDB_DRIVER_FEATURES, sizeof(struct bdb_driver_features));
        data[0] = bits & 4 ? 0x80 : 0x7f;
        data[8] = (u8)(0xe7 | (bits & 3) << 3);
        parse_driver_features(&priv, header);
        assert(priv.lvds_enabled_in_vbt == !!(bits & 3) && priv.dplla_96mhz == !!(bits & 4));
    }
    new_table();
    parse_general_features(&priv, header);
    parse_driver_features(&priv, header);
    assert(priv.lvds_use_ssc && priv.lvds_ssc_freq == 100);
    assert(priv.lvds_enabled_in_vbt && priv.dplla_96mhz);
}

/* A child device's bytes: type, port, I2C pin, address, DDC pin and wiring. */
static void child_bytes(u8 *at, u8 type, u8 port, u8 address, u8 pins)
{
    memset(at, 0, sizeof(struct child_device_config));
    at[2] = type;
    at[16] = port;
    at[17] = pins;
    at[18] = address;
    at[19] = (u8)(pins + 1);
    at[28] = (u8)(pins + 2);
}
/* The first encoder found on each SDVO port is the port's; what has no type, another address, another
 * port or its end behind the block is none. */
static void sdvo_ports(void)
{
    enum {
        HEAD = sizeof(struct bdb_general_definitions),
        CHILD = sizeof(struct child_device_config)
    };
    static const struct {
        u8 type, port, address;
    } child[] = {{0, 1, 0x70}, {1, 1, 0x71}, {1, 3, 0x70}, {1, 0, 0x72},
                 {1, 2, 0x72}, {1, 2, 0x70}, {1, 1, 0x70}};
    const unsigned int all = sizeof(child) / sizeof(child[0]);

    for (unsigned int cut = 0; cut < 2; cut++) {
        struct drm_psb_private priv = {0};
        const struct sdvo_device_mapping *b = &priv.sdvo_mappings[0], *c = &priv.sdvo_mappings[1];
        u8 *data;

        new_table();
        data = block(BDB_GENERAL_DEFINITIONS, (u16)(HEAD + all * CHILD - cut));
        data[4] = CHILD;
        for (unsigned int i = 0; i < all; i++)
            child_bytes(data + HEAD + i * CHILD, child[i].type, child[i].port, child[i].address,
                        (u8)(0x10 * i));
        parse_sdvo_device_mapping(&priv, header);
        assert(c->initialized == 1 && c->dvo_port == 2 && c->target_addr == 0x72);
        assert(c->i2c_pin == 0x40 && c->ddc_pin == 0x41 && c->dvo_wiring == 0x42);
        assert(b->initialized == !cut);
        assert(cut || (b->dvo_port == 1 && b->target_addr == 0x70 && b->i2c_pin == 0x60));
    }
}

/* The setup refused: no register, level or lid work. */
static bool untouched(void)
{
    return !pwm && !brightness && !lids;
}

#define ENTRIES(n) (u16)(1 + (n) * sizeof(struct bdb_lvds_backlight))
#define CHILDREN(n)                                                                                \
    (u16)(sizeof(struct bdb_general_definitions) + (n) * sizeof(struct child_device_config))
int main(void)
{
    u32 period = 200000000U / 32 / 203 & 0xfffe;

    assert(!setup(3, ENTRIES(16), 200) && pwm == (period << 16 | period));
    assert(brightness == PSB_MAX_BRIGHTNESS && lids == 1);
    assert(!setup(15, ENTRIES(16), 200) && lids == 1);
    /* slower than the counter */
    assert(setup(0, ENTRIES(16), 1) == -ERANGE && untouched());

    assert(setup(0, ENTRIES(16), 0) == -ENOENT && untouched());
    assert(setup(3, 0, 0) == -ENOENT && untouched());
    assert(setup(0, ENTRIES(0), 200) == -ENOENT && untouched());
    assert(setup(4, ENTRIES(4), 200) == -ENOENT && untouched());
    assert(setup(4, ENTRIES(5) - 1, 200) == -ENOENT && untouched());
    /* the panel type of a table that names none */
    assert(setup(0xff, ENTRIES(16), 200) == -ENOENT && untouched());

    assert(children(CHILDREN(4), sizeof(struct child_device_config)) == 3);
    assert(children(CHILDREN(4) - 1, sizeof(struct child_device_config)) == 2);
    assert(!children(CHILDREN(1), sizeof(struct child_device_config)));
    /* a block that ends inside its own header; entries of another size */
    assert(!children(CHILDREN(0) - 1, sizeof(struct child_device_config)));
    assert(!children(CHILDREN(4), sizeof(struct child_device_config) - 1));

    panel_modes();
    sdvo_panel_modes();
    panels_behind_the_block();
    features();
    sdvo_ports();
    puts("PASS: VBT backlight data, child devices, panel modes and features");
    return 0;
}
