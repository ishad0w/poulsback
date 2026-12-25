// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes gmbus_xfer_body and gma_intel_teardown_gmbus from a series'
 * gma500.patch: messages of any length, zero included (I2C_RDWR passes one from
 * user space), move exactly their bytes; the teardown deletes each port's adapter
 * before the bit-banging one it calls, and none after a PCI shutdown. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define I2C_M_RD 1
#define DRM_INFO(...) ((void)0)
#define ENOMEM 12
#include "gmbus-registers.current.inc"

struct i2c_msg {
    u16 addr, flags, len;
    u8 *buf;
};
struct i2c_adapter {
    char name[8];
    void *algo_data;
    bool added;
};
struct intel_gmbus {
    struct i2c_adapter adapter;
    struct i2c_adapter *force_bit;
    u32 reg0;
};
struct drm_device {
    int unused;
};
struct drm_psb_private {
    struct drm_device dev;
    struct intel_gmbus *gmbus;
    void *gmbus_reg;
    bool poulsback_shut_down;
};
#define to_drm_psb_private(d) container_of(d, struct drm_psb_private, dev)

/* The controller: always ready, no NAK; a data register access past the
 * message's last word fails. */
static u32 command, words, word_limit;
static u8 wire[16];
static u32 gmbus_read(u32 reg)
{
    u32 value = 0;

    if (reg == GMBUS2)
        return GMBUS_HW_RDY | GMBUS_HW_WAIT_PHASE;
    assert(reg == GMBUS3 && words < word_limit);
    memcpy(&value, wire + 4 * words++, sizeof(value));
    return value;
}
static void gmbus_write(u32 reg, u32 value)
{
    if (reg == GMBUS1)
        command = value;
    if (reg != GMBUS3)
        return;
    assert(words < word_limit);
    memcpy(wire + 4 * words++, &value, sizeof(value));
}
#define GMBUS_REG_READ(reg) ((void)dev_priv, gmbus_read(reg))
#define GMBUS_REG_WRITE(reg, val) gmbus_write(reg, val)
#define wait_for(COND, MS) (!(COND))
static struct i2c_adapter *intel_gpio_create(struct drm_psb_private *p, u32 pin)
{
    (void)p;
    (void)pin;
    assert(!"a transfer fell back to bit-banging");
    return NULL;
}
static int intel_i2c_quirk_xfer(struct drm_psb_private *p, struct i2c_adapter *a, struct i2c_msg *m,
                                int n)
{
    (void)p;
    (void)a;
    (void)m;
    return n;
}

static struct intel_gmbus ports[GMBUS_NUM_PORTS];
static struct i2c_adapter gpios[GMBUS_NUM_PORTS];
static int adapters;
static bool ports_freed;
static void i2c_del_adapter(struct i2c_adapter *a)
{
    assert(a->added);
    a->added = false;
    adapters--;
}
static void kfree(void *p)
{
    if (p == ports) {
        assert(!adapters);
        ports_freed = true;
        return;
    }
    /* A port's open /dev/i2c-N may call its force_bit until the port is gone. */
    ptrdiff_t port = (struct i2c_adapter *)p - gpios;
    assert(port >= 0 && port < GMBUS_NUM_PORTS && !gpios[port].added);
    assert(!ports[port].adapter.added);
}
#include "gmbus.current.inc"

static void message(bool read, u16 len)
{
    static struct drm_psb_private p;
    struct intel_gmbus bus = {.adapter.algo_data = &p};
    u8 data[18], sent[16];
    struct i2c_msg msg = {.addr = 0x50, .flags = read ? I2C_M_RD : 0, .len = len, .buf = data + 1};

    memset(data, 0xa5, sizeof(data));
    memset(wire, 0, sizeof(wire));
    memset(sent, 0, sizeof(sent));
    for (int i = 0; i < len; i++)
        (read ? wire : data + 1)[i] = (u8)(0x10 + i);
    memcpy(sent, read ? wire : data + 1, len);
    words = 0;
    word_limit = (len + 3U) / 4;
    /* A write always loads the data register before its command. */
    if (!read && !len)
        word_limit = 1;
    assert(gmbus_xfer_body(&bus.adapter, &msg, 1) == 1);
    assert(words == word_limit && ((command >> GMBUS_BYTE_COUNT_SHIFT) & 0x1ff) == len);
    assert(!memcmp(wire, sent, sizeof(wire)) && !memcmp(data + 1, sent, len));
    assert(data[0] == 0xa5);
    for (size_t i = len + 1U; i < sizeof(data); i++)
        assert(data[i] == 0xa5);
}

static void teardown(bool shut_down)
{
    struct drm_psb_private p = {.gmbus = ports, .gmbus_reg = ports};

    p.poulsback_shut_down = shut_down;
    ports_freed = false;
    adapters = 0;
    for (int i = 0; i < GMBUS_NUM_PORTS; i++) {
        ports[i].adapter.added = true;
        ports[i].force_bit = i ? &gpios[i] : NULL; /* pin 0 has no GPIO pair */
        gpios[i].added = i;
        adapters += 1 + !!i;
    }
    gma_intel_teardown_gmbus(&p.dev);
    assert(ports_freed == !shut_down && (p.gmbus == NULL) == !shut_down);
    assert(adapters == (shut_down ? 2 * GMBUS_NUM_PORTS - 1 : 0));
    gma_intel_teardown_gmbus(&p.dev);
    assert(ports_freed == !shut_down);
}

int main(void)
{
    static const u16 lengths[] = {0, 1, 3, 4, 5, 8, 15, 16};

    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        message(true, lengths[i]);
        message(false, lengths[i]);
    }
    teardown(false);
    teardown(true);
    puts("gmbus: PASS");
    return 0;
}
