// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Actual entry functions of kernel/gma500 (psb_intel_sdvo.c, psb_intel_lvds.c), extracted by check-display-gtt.py. */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef unsigned long long u64;
typedef uint32_t u32;
typedef uint16_t u16;
#define READ_ONCE(x) (x)
#define WARN_ON(x) (assert(!(x)), false)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define spin_lock_irqsave(lock, flags) ((void)(lock), (flags) = 0)
#define spin_unlock_irqrestore(lock, flags) ((void)(lock), (void)(flags))
#define POULSBACK_REFUSE(err) (err)
typedef struct {
    int counter;
} atomic_t;
#define atomic_read_acquire(v) ((v)->counter)
#define atomic_dec_return(v) (--(v)->counter)
#define atomic_or(i, v) ((v)->counter |= (i))
#define atomic_inc_unless_negative(v) ((v)->counter < 0 ? false : ((v)->counter++, true))
/* The other tasks' transfers go on while the unload sleeps; only a wake-up lets
 * it look again. */
static int wakeups;
static void others_run(void);
#define wake_up_var(v) ((void)(v), wakeups++)
#define wait_var_event(v, cond)                                                                    \
    do {                                                                                           \
        (void)(v);                                                                                 \
        while (!(cond)) {                                                                          \
            int before_ = wakeups;                                                                 \
            others_run();                                                                          \
            assert(wakeups == before_ + 1);                                                        \
        }                                                                                          \
    } while (0)
struct drm_device {
    unsigned int event_lock;
};
struct drm_psb_private {
    struct drm_device dev;
    bool poulsback_sleep_prepared, poulsback_display_cycling, is_lvds_on;
    unsigned int poulsback_display_users;
    void *poulsback_pm_i2c_owner;
    atomic_t poulsback_i2c_users;
};
static struct drm_psb_private owner;
static int task, pm_task;
#define current ((void *)&task)
static struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    assert(dev == &owner.dev);
    return &owner;
}
static int effects, error, gate_observed;
struct drm_connector {
    struct drm_device *dev;
};
struct drm_connector_state {
    int unused;
};
struct drm_property {
    int unused;
};
enum drm_connector_status { connector_status_unknown, connector_status_connected };
struct i2c_msg {
    int unused;
};
struct i2c_adapter;
struct i2c_algorithm {
    int (*master_xfer)(struct i2c_adapter *, struct i2c_msg *, int);
};
struct i2c_adapter {
    void *algo_data;
    const struct i2c_algorithm *algo;
    void *data;
};
struct gma_i2c_chan {
    struct drm_device *drm_dev;
};
struct intel_gpio {
    struct i2c_adapter adapter;
    struct drm_psb_private *dev_priv;
};
struct psb_intel_sdvo {
    struct {
        struct {
            struct drm_device *dev;
        } base;
    } base;
    struct i2c_adapter *i2c;
    int ddc_bus;
};
static void *i2c_get_adapdata(struct i2c_adapter *a)
{
    return a->data;
}
struct acpi_levels {
    int levels[4];
};
struct gma_acpi_backlight {
    struct drm_device *dev;
    struct acpi_levels *br;
    void *panel;
};
struct backlight_device {
    struct gma_acpi_backlight *data;
    struct {
        int brightness;
    } props;
    bool blank;
};
#define bl_get_data(bd) ((bd)->data)
#define GMA_ACPI_FIRST_LEVEL 2
#define ACPI_FAILURE(x) (x)
static bool backlight_is_blank(struct backlight_device *b)
{
    return b->blank;
}
static int backlight_get_brightness(struct backlight_device *b)
{
    return b->props.brightness;
}
static int body(void)
{
    effects++;
    gate_observed += owner.poulsback_display_users > 0;
    return error;
}
static int psb_intel_lvds_get_modes_body(struct drm_connector *c)
{
    (void)c;
    return body();
}
/* A poll does not force: the body then reads no EDID of a display that stays. */
static bool forced;
static enum drm_connector_status psb_intel_sdvo_detect_body(struct drm_connector *c, bool force)
{
    (void)c;
    forced = force;
    body();
    return connector_status_connected;
}
static int psb_intel_sdvo_get_modes_body(struct drm_connector *c)
{
    (void)c;
    return body();
}
static int psb_intel_sdvo_set_property_body(struct drm_connector *c, struct drm_property *p,
                                            uint64_t v)
{
    (void)c;
    (void)p;
    (void)v;
    return body();
}
/* HW-TNC-008: only Tunnel Creek's transfers take the controller's lock, for all of their body. */
static bool gmbus_locked;
static struct intel_gmbus {
    bool hw_only;
} port;
#define to_intel_gmbus(a) ((void)(a), &port)
static int tnc_gmbus_mutex;
static void mutex_lock(int *m)
{
    assert(m == &tnc_gmbus_mutex && !gmbus_locked);
    gmbus_locked = true;
}
static void mutex_unlock(int *m)
{
    assert(m == &tnc_gmbus_mutex && gmbus_locked);
    gmbus_locked = false;
}
static int gmbus_xfer_body(struct i2c_adapter *a, struct i2c_msg *m, int n)
{
    assert(gmbus_locked == port.hw_only);
    (void)a;
    (void)m;
    (void)n;
    return body();
}
#define I2C_LOCK_SEGMENT 2
/* The port's lock only behind the gate: past gma_i2c_close the port may be gone. */
static void i2c_lock_bus(struct i2c_adapter *a, unsigned int flags)
{
    assert(a && flags == I2C_LOCK_SEGMENT && atomic_read_acquire(&owner.poulsback_i2c_users) > 0);
}
static void i2c_unlock_bus(struct i2c_adapter *a, unsigned int flags)
{
    i2c_lock_bus(a, flags);
}
static bool psb_intel_sdvo_set_control_bus_switch(struct psb_intel_sdvo *s, int n)
{
    (void)s;
    (void)n;
    return !body();
}
static int gma_acpi_backlight_query(struct gma_acpi_backlight *b)
{
    (void)b;
    return body();
}
static bool gma_acpi_backlight_power(struct drm_device *d, bool on)
{
    (void)d;
    (void)on;
    body();
    return false;
}
static int acpi_execute_simple_method(void *p, const char *n, int v)
{
    (void)p;
    (void)n;
    (void)v;
    return body();
}
#include "sleep-display-access.current.inc"
static int master(struct i2c_adapter *a, struct i2c_msg *m, int n)
{
    (void)a;
    (void)m;
    (void)n;
    return body();
}

/* The unload closes the I2C transfers while two run, one of them a GMBUS port
 * inside its bit-banging adapter: it returns after their last register access. */
static struct i2c_adapter *running_chan, *running_gpio, *running_proxy;
static void transfers_refused(void)
{
    int before = effects;

    assert(gma_i2c_pre_xfer(running_chan) == -ENODEV);
    assert(intel_gpio_pre_xfer(running_gpio) == -ENODEV);
    assert(gmbus_xfer(running_chan, NULL, 0) == -ENODEV);
    assert(psb_intel_sdvo_ddc_proxy_xfer(running_proxy, NULL, 0) == -ENODEV);
    assert(effects == before);
}
static void others_run(void)
{
    transfers_refused();
    assert(owner.poulsback_display_users == 3);
    gma_i2c_post_xfer(running_chan);
    intel_gpio_post_xfer(running_gpio);
    assert(!wakeups);
    gma_i2c_put(&owner.dev);
}
static void close_transfers(struct i2c_adapter *chan, struct i2c_adapter *gpio,
                            struct i2c_adapter *proxy)
{
    owner = (struct drm_psb_private){0};
    running_chan = chan;
    running_gpio = gpio;
    running_proxy = proxy;
    assert(!gma_i2c_pre_xfer(chan) && !gma_i2c_get(&owner.dev) && !intel_gpio_pre_xfer(gpio));
    gma_i2c_close(&owner.dev);
    assert(wakeups == 1 && !owner.poulsback_display_users);
    transfers_refused();
    assert(!owner.poulsback_display_users);
    /* With none running it does not wait, a second time neither. */
    gma_i2c_close(&owner.dev);
    owner = (struct drm_psb_private){0};
    gma_i2c_close(&owner.dev);
    transfers_refused();
}

int main(void)
{
    struct drm_connector c = {&owner.dev};
    struct drm_property p = {0};
    struct gma_i2c_chan chan = {&owner.dev};
    struct i2c_algorithm algo = {.master_xfer = master};
    struct i2c_adapter a = {.data = &chan, .algo = &algo, .algo_data = &owner};
    struct intel_gpio gpio = {.dev_priv = &owner};
    struct psb_intel_sdvo sdvo = {.base.base.dev = &owner.dev, .i2c = &a};
    struct i2c_adapter proxy = {.algo_data = &sdvo};
    struct acpi_levels levels = {{0, 0, 5, 10}};
    struct gma_acpi_backlight bl = {.dev = &owner.dev, .br = &levels};
    struct backlight_device bd = {.data = &bl};
    assert(!psb_intel_lvds_get_modes(&c));
    assert(psb_intel_sdvo_detect(&c, true) == connector_status_connected && forced);
    assert(psb_intel_sdvo_detect(&c, false) == connector_status_connected && !forced);
    assert(!psb_intel_sdvo_get_modes(&c));
    assert(!psb_intel_sdvo_set_property(&c, &p, 1));
    assert(!gma_i2c_pre_xfer(&a));
    assert(owner.poulsback_display_users == 1);
    gma_i2c_post_xfer(&a);
    assert(!intel_gpio_pre_xfer(&gpio.adapter));
    intel_gpio_post_xfer(&gpio.adapter);
    assert(!gmbus_xfer(&a, NULL, 0));
    port.hw_only = true;
    assert(!gmbus_xfer(&a, NULL, 0) && !gmbus_locked);
    port.hw_only = false;
    assert(!psb_intel_sdvo_ddc_proxy_xfer(&proxy, NULL, 0));
    assert(!gma_acpi_backlight_get(&bd));
    assert(!gma_acpi_backlight_update(&bd));
    assert(!owner.poulsback_display_users && effects > 0 && gate_observed == effects);
    error = -EIO;
    assert(gmbus_xfer(&a, NULL, 0) == -EIO);
    assert(!owner.poulsback_display_users);
    assert(psb_intel_sdvo_ddc_proxy_xfer(&proxy, NULL, 0) == -EIO);
    assert(!owner.poulsback_display_users);
    assert(gma_acpi_backlight_update(&bd) == -EIO);
    assert(!owner.poulsback_display_users);
    error = 0;
    owner.poulsback_sleep_prepared = true;
    effects = 0;
    assert(psb_intel_lvds_get_modes(&c) == 0);
    assert(psb_intel_sdvo_detect(&c, false) == connector_status_unknown);
    assert(psb_intel_sdvo_get_modes(&c) == 0);
    assert(psb_intel_sdvo_set_property(&c, &p, 1) == -EBUSY);
    assert(gma_i2c_pre_xfer(&a) == -EBUSY);
    assert(intel_gpio_pre_xfer(&gpio.adapter) == -EBUSY);
    assert(gmbus_xfer(&a, NULL, 0) == -EBUSY);
    assert(psb_intel_sdvo_ddc_proxy_xfer(&proxy, NULL, 0) == -EBUSY);
    assert(gma_acpi_backlight_get(&bd) == -EBUSY);
    assert(gma_acpi_backlight_update(&bd) == -EBUSY);
    assert(!effects && !owner.poulsback_display_users);
    owner.poulsback_pm_i2c_owner = &task;
    assert(!gma_i2c_pre_xfer(&a));
    gma_i2c_post_xfer(&a);
    assert(!owner.poulsback_display_users);
    owner.poulsback_pm_i2c_owner = &pm_task;
    assert(gma_i2c_pre_xfer(&a) == -EBUSY);
    close_transfers(&a, &gpio.adapter, &proxy);
    puts("sleep-display-access: PASS");
    return 0;
}
