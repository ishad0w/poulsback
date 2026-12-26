// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes the ACPI panel backlight's setup and power switch
 * (poulsback_acpi_backlight.c): only an LCD child with _BCM and _BCL is the
 * panel; the levels after the table's two defaults are the range; the first
 * brightness is _BQC's level, or the highest when _BQC fails or names none; a
 * table without a range or a refused registration registers nothing and frees
 * all; another backlight is left alone. The exit unregisters the device, then
 * frees all. The power switch succeeds only when
 * the firmware has the method and returns 0. A set level goes to _BCM, after
 * the switch on a lit panel; a blank uses the switch alone where there is one,
 * and a read without _BQC's level gives the last set one. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EIO 5
#define ENODEV 19
#define ERR_PTR(e) ((void *)(long)(e))
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define BIT(n) (1UL << (n))
#define GFP_KERNEL 0
#define drm_info(...) ((void)0)

static int allocs;
static void *kzalloc(size_t size, int gfp)
{
    (void)gfp;
    allocs++;
    return calloc(1, size);
}
static void kfree(const void *p)
{
    allocs -= !!p;
    free((void *)p);
}

/* The firmware: the GPU's children and its Fujitsu power method. */
struct acpi_device {
    struct acpi_device *handle;
    unsigned long long adr, bqc;
    bool bcm, bcl, no_bqc;
};
typedef struct acpi_device *acpi_handle;
typedef int acpi_status;
#define ACPI_FAILURE(s) ((s) != 0)
#define acpi_device_bid(d) ((void)(d), "LCD")
static struct acpi_device gpu_node, children[3];
static unsigned int child_count;
static acpi_status acpi_evaluate_integer(acpi_handle h, const char *name, void *args,
                                         unsigned long long *value)
{
    assert(!args);
    if (!strcmp(name, "_ADR")) {
        *value = h->adr;
        return 0;
    }
    assert(!strcmp(name, "_BQC"));
    *value = h->bqc;
    return h->no_bqc;
}
static bool acpi_has_method(acpi_handle h, const char *name)
{
    return !strcmp(name, "_BCM") ? h->bcm : h->bcl;
}
static int acpi_dev_for_each_child(struct acpi_device *d, int (*fn)(struct acpi_device *, void *),
                                   void *data)
{
    int ret = 0;

    assert(d == &gpu_node);
    for (unsigned int i = 0; i < child_count && !ret; i++)
        ret = fn(&children[i], data);
    return ret;
}
static int bcm_level, bcm_calls;
static bool bcm_fails;
static acpi_status acpi_execute_simple_method(acpi_handle h, const char *name,
                                              unsigned long long level)
{
    assert(h == &children[1] && !strcmp(name, "_BCM"));
    bcm_level = (int)level;
    bcm_calls++;
    return bcm_fails;
}
struct acpi_video_device_brightness {
    int count, *levels;
};
static int level_count;
static int acpi_video_get_levels(struct acpi_device *d, struct acpi_video_device_brightness **br,
                                 int *max)
{
    assert(d->bcl && !max);
    if (!level_count)
        return -ENODEV;
    *br = kzalloc(sizeof(**br), GFP_KERNEL);
    (*br)->count = level_count;
    (*br)->levels = kzalloc(sizeof(int) * (size_t)level_count, GFP_KERNEL);
    for (int i = 0; i < level_count; i++) /* the AC and battery defaults, then 10, 20, ... */
        (*br)->levels[i] = i < 2 ? 50 : 10 * (i - 1);
    return 0;
}
typedef struct {
    int id;
} guid_t;
static const guid_t gma_fujitsu_bl_dsm_guid;
#define ACPI_TYPE_INTEGER 1
#define ACPI_TYPE_BUFFER 3
union acpi_object {
    int type;
    struct {
        int type;
        unsigned long long value;
    } integer;
};
static bool dsm, dsm_fails;
static unsigned long long dsm_asked;
static int dsm_calls;
static union acpi_object dsm_reply;
static int objects;
static bool acpi_check_dsm(acpi_handle h, const guid_t *guid, int rev, unsigned long functions)
{
    assert(h == &gpu_node && guid == &gma_fujitsu_bl_dsm_guid && rev == 1 && functions == BIT(1));
    return dsm;
}
static union acpi_object *acpi_evaluate_dsm(acpi_handle h, const guid_t *guid, int rev, int fn,
                                            union acpi_object *arg)
{
    assert(dsm && h == &gpu_node && guid == &gma_fujitsu_bl_dsm_guid && rev == 1 && fn == 1);
    assert(arg->integer.type == ACPI_TYPE_INTEGER);
    dsm_asked = arg->integer.value;
    dsm_calls++;
    if (dsm_fails)
        return NULL;
    objects++;
    return &dsm_reply;
}
#define ACPI_FREE(o) ((void)(o), objects--)

struct device {
    struct acpi_device *companion;
};
#define ACPI_COMPANION(d) ((d)->companion)
struct drm_device {
    struct device *dev;
};
enum { BACKLIGHT_FIRMWARE };
enum { acpi_backlight_vendor, acpi_backlight_video };
struct backlight_properties {
    int type, max_brightness, brightness;
};
struct backlight_ops {
    int unused;
};
static const struct backlight_ops gma_acpi_backlight_ops;
struct backlight_device {
    struct backlight_properties props;
    void *data;
    int updates;
    bool blank;
};
struct drm_psb_private {
    struct drm_device dev;
    struct backlight_device *backlight_device, *acpi_backlight;
    bool is_lvds_on;
};
#define to_drm_psb_private(d) ((struct drm_psb_private *)(d))
static int backlight_type;
static struct backlight_device panel_bd, other_bd, *firmware_bd;
static bool register_fails;
static int acpi_video_get_backlight_type(void)
{
    return backlight_type;
}
static struct backlight_device *backlight_device_get_by_type(int type)
{
    assert(type == BACKLIGHT_FIRMWARE);
    return firmware_bd;
}
static struct backlight_device *backlight_device_register(const char *name, struct device *dev,
                                                          void *data,
                                                          const struct backlight_ops *ops,
                                                          const struct backlight_properties *props)
{
    assert(name && dev->companion == &gpu_node && ops == &gma_acpi_backlight_ops);
    if (register_fails)
        return ERR_PTR(-ENODEV);
    panel_bd = (struct backlight_device){.props = *props, .data = data};
    return &panel_bd;
}
static bool unregistered;
static void backlight_device_unregister(struct backlight_device *bd)
{
    assert(bd == &panel_bd && allocs && !unregistered);
    unregistered = true;
}
#define bl_get_data(bd) ((bd)->data)
static bool backlight_is_blank(struct backlight_device *bd)
{
    return bd->blank;
}
static int backlight_get_brightness(struct backlight_device *bd)
{
    return bd->blank ? 0 : bd->props.brightness;
}
static int users;
static int gma_display_get(struct drm_device *dev)
{
    (void)dev;
    users++;
    return 0;
}
static void gma_display_put(struct drm_device *dev)
{
    (void)dev;
    users--;
}
static void backlight_update_status(struct backlight_device *bd)
{
    bd->updates++;
}
/* Kbuild does not ask for this one. */
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "acpi-backlight.current.inc"

static struct device pci = {&gpu_node};
static struct drm_psb_private priv = {.dev = {&pci}};

/* One LCD with its methods behind an external display, five levels, _BQC at the third. */
static void firmware(void)
{
    gpu_node.handle = &gpu_node;
    for (int i = 0; i < 3; i++)
        children[i] = (struct acpi_device){.handle = &children[i], .bcm = true, .bcl = true};
    children[0].adr = 0x0300;     /* an external digital display */
    children[1].adr = 0x80000410; /* the scheme's flag, LCD type 4, port 1 */
    children[1].bqc = 30;
    children[2].adr = 0x0400;
    children[2].bqc = 10;
    child_count = 3;
    level_count = 7;
    pci.companion = &gpu_node;
    backlight_type = acpi_backlight_video;
    firmware_bd = priv.backlight_device = NULL;
    register_fails = false;
}

/* The setup's result: the registered device, its memory freed again, or nothing kept. */
static struct backlight_device *setup(void)
{
    struct backlight_device *bd;

    priv.acpi_backlight = NULL;
    unregistered = false;
    gma_acpi_backlight_init(&priv.dev);
    bd = priv.acpi_backlight;
    gma_acpi_backlight_exit(&priv.dev);
    assert(!allocs && !priv.acpi_backlight && unregistered == !!bd);
    return bd;
}

/* An update of the panel's device: the calls of _BCM, with its last level, and of the switch. */
static void update(int ret, int levels, int level, int switches, unsigned long long on)
{
    bcm_calls = dsm_calls = 0;
    assert(gma_acpi_backlight_update(&panel_bd) == ret && !users);
    assert(bcm_calls == levels && (!levels || bcm_level == level));
    assert(dsm_calls == switches && (!switches || dsm_asked == on));
}

static void levels(void)
{
    firmware();
    gma_acpi_backlight_init(&priv.dev);
    panel_bd.props.brightness = 3;
    assert(gma_acpi_backlight_get(&panel_bd) == 2);
    children[1].no_bqc = true;
    assert(gma_acpi_backlight_get(&panel_bd) == 3 && !users);
    dsm = true;
    dsm_reply.integer.type = ACPI_TYPE_INTEGER;
    update(0, 1, 40, 0, 0);
    priv.is_lvds_on = true;
    update(0, 1, 40, 1, 1);
    bcm_fails = true;
    update(-EIO, 1, 40, 1, 1);
    bcm_fails = false;
    panel_bd.blank = true;
    update(0, 0, 0, 1, 0);
    dsm = false;
    update(0, 1, 10, 0, 0);
    gma_acpi_backlight_exit(&priv.dev);
    assert(!allocs && !objects);
}

int main(void)
{
    levels();
    firmware();
    assert(setup() == &panel_bd);
    priv.acpi_backlight = &panel_bd;
    assert(panel_bd.props.max_brightness == 4 && panel_bd.props.brightness == 2);
    gma_acpi_backlight_restore(&priv.dev);
    assert(panel_bd.updates == 1);
    children[1].bqc = 35;
    assert(setup() && panel_bd.props.brightness == 4);
    children[1].bqc = 30;
    children[1].no_bqc = true;
    assert(setup() && panel_bd.props.brightness == 4);

    firmware();
    child_count = 1; /* the external display alone */
    assert(!setup());
    gma_acpi_backlight_restore(&priv.dev);
    child_count = 2;
    children[1].bcm = false;
    assert(!setup());
    children[1].bcm = true;
    children[1].bcl = false;
    assert(!setup());
    children[1].bcl = true;
    level_count = 0;
    assert(!setup());
    level_count = 3; /* the defaults and one level: no range */
    assert(!setup());
    level_count = 4;
    register_fails = true;
    assert(!setup());
    register_fails = false;
    firmware_bd = &other_bd;
    assert(!setup());
    firmware_bd = NULL;
    priv.backlight_device = &other_bd;
    assert(!setup());
    priv.backlight_device = NULL;
    backlight_type = acpi_backlight_vendor;
    assert(!setup());
    backlight_type = acpi_backlight_video;
    assert(setup() && panel_bd.props.max_brightness == 1);

    assert(!gma_acpi_backlight_power(&priv.dev, true));
    dsm = true;
    dsm_reply.integer.type = ACPI_TYPE_INTEGER;
    assert(gma_acpi_backlight_power(&priv.dev, true) && dsm_asked == 1);
    assert(gma_acpi_backlight_power(&priv.dev, false) && dsm_asked == 0);
    dsm_reply.integer.value = 1;
    assert(!gma_acpi_backlight_power(&priv.dev, true));
    dsm_reply.integer.value = 0;
    dsm_reply.integer.type = ACPI_TYPE_BUFFER;
    assert(!gma_acpi_backlight_power(&priv.dev, true));
    dsm_fails = true;
    assert(!gma_acpi_backlight_power(&priv.dev, true) && !objects);
    pci.companion = NULL;
    assert(!gma_acpi_backlight_power(&priv.dev, true) && !setup());
    puts("ACPI backlight: PASS");
    return 0;
}
