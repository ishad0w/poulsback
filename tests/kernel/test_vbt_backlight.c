// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes gma500's parse_backlight_data and psb_backlight_setup from a series'
 * gma500.patch on video BIOS tables: the panel's own entry gives the PWM period
 * and starts the lid work; a table without the backlight block, without an entry
 * for its panel or with a PWM frequency of 0 has no backlight data, so the setup
 * refuses and writes nothing. No read leaves the block. */
#include <assert.h>
#include <stdbool.h>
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
#define ERANGE 34
#define PSB_MAX_BRIGHTNESS 100
#define BLC_PWM_CTL 0x61254
#define dev_err(d, ...) ((void)(d))
#include "intel_bios.h"

struct drm_device {
    void *dev;
};
struct drm_psb_private {
    struct drm_device dev;
    struct bdb_lvds_backlight *lvds_bl;
    unsigned int core_freq;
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

/* The setup's result for a table with a backlight block of SIZE bytes (0: none), the entries' size
 * and one entry a panel, whose panel is PANEL; entry N asks for FREQ + N Hz. */
static int setup(u8 panel, u16 size, u16 freq)
{
    struct drm_psb_private priv = {.core_freq = 200};
    int ret;

    memset(table, 0xff, sizeof(table));
    *header =
        (struct bdb_header){.header_size = sizeof(*header) | 1, .bdb_size = sizeof(*header) | 1};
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

/* The setup refused: no register, level or lid work. */
static bool untouched(void)
{
    return !pwm && !brightness && !lids;
}

#define ENTRIES(n) (u16)(1 + (n) * sizeof(struct bdb_lvds_backlight))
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
    puts("PASS: VBT backlight data");
    return 0;
}
