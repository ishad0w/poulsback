// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes gmbus_xfer_body and gma_intel_teardown_gmbus from a series'
 * gma500.patch: messages of any length, zero included (I2C_RDWR passes one from
 * user space), move exactly their bytes; the teardown deletes each port's adapter
 * before the bit-banging one it calls, and none after a PCI shutdown. On Tunnel
 * Creek (HW-TNC-008) a controller that never gets ready is an error, with the
 * port released and no bit-banging; the STOP is a cycle of its own, and neither the
 * port is released nor a NAK cleared before the bus is idle (HW-TNC-010). */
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
#define DRM_DEBUG_KMS(...) ((void)0)
#define ENOMEM 12
#define ETIMEDOUT 110
/* Tunnel Creek's ports, the ones that are the hardware's alone. */
static bool model_tnc;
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
    bool hw_only;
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
static u32 command, words, word_limit, port_select;
static bool stuck, nak;
/* Status reads until the bus is idle after a STOP or a NAK, on Tunnel Creek; the cycles seen. */
static u32 active, stops, cleared;
/* The commands of one transfer but its own STOP and the reset; status reads until the last one is in
 * its wait phase, which only a command that asks for it reaches: more than a transfer makes without
 * waiting for it. */
#define WAIT_READS 8
static u32 commands[4], command_count, until_wait;
static u8 wire[16];
static u32 gmbus_read(u32 reg)
{
    u32 value = 0;

    if (reg == GMBUS2) {
        value = active ? GMBUS_ACTIVE : 0;
        active -= active > 0;
        if (nak)
            return value | GMBUS_SATOER;
        if (stuck)
            return value;
        until_wait -= until_wait > 0;
        if (!until_wait && (command & GMBUS_CYCLE_WAIT))
            value |= GMBUS_HW_WAIT_PHASE;
        return value | GMBUS_HW_RDY;
    }
    until_wait = WAIT_READS;
    assert(reg == GMBUS3 && words < word_limit);
    memcpy(&value, wire + 4 * words++, sizeof(value));
    return value;
}
static void gmbus_write(u32 reg, u32 value)
{
    if (reg == GMBUS0) {
        assert(value || !active);
        port_select = value;
    }
    if (reg == GMBUS1 && model_tnc && value == (GMBUS_CYCLE_STOP | GMBUS_SW_RDY)) {
        /* Only once the last message is through, unless the controller is stuck. */
        assert(port_select && !(command & GMBUS_CYCLE_STOP) && (stuck || !until_wait));
        stops++;
        active = 3;
        return;
    }
    if (reg == GMBUS1 && value == GMBUS_SW_CLR_INT) {
        assert(!active);
        nak = false;
        cleared++;
    }
    if (reg == GMBUS1) {
        command = value;
        if (value & GMBUS_SW_RDY) {
            assert(command_count < sizeof(commands) / sizeof(commands[0]));
            commands[command_count++] = value;
            until_wait = WAIT_READS;
        }
    }
    if (reg != GMBUS3)
        return;
    assert(words < word_limit);
    memcpy(wire + 4 * words++, &value, sizeof(value));
}
#define GMBUS_REG_READ(reg) ((void)dev_priv, gmbus_read(reg))
#define GMBUS_REG_WRITE(reg, val) gmbus_write(reg, val)
#define wait_for(COND, MS)                                                                         \
    ({                                                                                             \
        int left = (MS);                                                                           \
        bool late;                                                                                 \
        while ((late = !(COND)) && left--)                                                         \
            ;                                                                                      \
        late;                                                                                      \
    })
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

/* The whole command word of a message: a bit too many or a count too long shows. */
static u32 command_of(const struct i2c_msg *m, u32 cycle)
{
    return cycle | GMBUS_SW_RDY | (u32)m->len << GMBUS_BYTE_COUNT_SHIFT |
           (u32)m->addr << GMBUS_SLAVE_ADDR_SHIFT |
           (m->flags & I2C_M_RD ? GMBUS_SLAVE_READ : GMBUS_SLAVE_WRITE);
}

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
    words = command_count = 0;
    word_limit = (len + 3U) / 4;
    /* A write always loads the data register before its command. */
    if (!read && !len)
        word_limit = 1;
    assert(gmbus_xfer_body(&bus.adapter, &msg, 1) == 1);
    assert(words == word_limit && command_count == 1);
    assert(commands[0] == command_of(&msg, GMBUS_CYCLE_STOP | (read ? GMBUS_CYCLE_WAIT : 0)));
    assert(!memcmp(wire, sent, sizeof(wire)) && !memcmp(data + 1, sent, len));
    assert(data[0] == 0xa5);
    for (size_t i = len + 1U; i < sizeof(data); i++)
        assert(data[i] == 0xa5);
}

static void tunnel_creek_timeout(void)
{
    static struct drm_psb_private p;
    struct intel_gmbus bus = {.adapter.algo_data = &p, .hw_only = true, .reg0 = 5};
    u8 data[8] = {0};
    struct i2c_msg msg = {.addr = 0x38, .flags = I2C_M_RD, .len = 8, .buf = data};

    model_tnc = stuck = true;
    words = word_limit = command_count = stops = cleared = active = 0;
    assert(gmbus_xfer_body(&bus.adapter, &msg, 1) == -ETIMEDOUT);
    assert(!port_select && !bus.force_bit && !words);
    /* The controller ends the transfer and is reset, once each. */
    assert(stops == 1 && cleared == 1 && !command);
    model_tnc = stuck = false;
}

static void tunnel_creek_stop(void)
{
    static struct drm_psb_private p;
    struct intel_gmbus bus = {.adapter.algo_data = &p, .hw_only = true, .reg0 = 5};
    u8 data[2] = {0x5a};
    struct i2c_msg msg[] = {{.addr = 0x38, .len = 1, .buf = data},
                            {.addr = 0x38, .flags = I2C_M_RD, .len = 1, .buf = data + 1}};

    model_tnc = true;
    /* An offset and its read, as one index cycle; a write alone; an offset and a read of another
     * address, which stay two messages. One STOP each, no command carries it. */
    for (int i = 0; i < 3; i++) {
        int n = i == 1 ? 1 : 2;

        msg[1].addr = i == 2 ? 0x39 : 0x38;
        stops = active = words = command_count = 0;
        word_limit = i == 2 ? 2 : 1;
        assert(gmbus_xfer_body(&bus.adapter, msg, n) == n);
        assert(stops == 1 && !active && !port_select && words == word_limit);
        assert(command_count == (i == 2 ? 2 : 1));
        if (i)
            assert(commands[0] == command_of(&msg[0], GMBUS_CYCLE_WAIT));
        if (i == 2)
            assert(commands[1] == command_of(&msg[1], GMBUS_CYCLE_WAIT));
        if (!i)
            assert(commands[0] == command_of(&msg[1], GMBUS_CYCLE_WAIT | GMBUS_CYCLE_INDEX |
                                                          0x5aU << GMBUS_SLAVE_INDEX_SHIFT));
    }
    msg[1].addr = 0x38;
    /* A NAK: cleared once the bus is idle, no STOP of the driver's. */
    stops = cleared = words = command_count = 0;
    word_limit = 1;
    nak = true;
    active = 3;
    assert(gmbus_xfer_body(&bus.adapter, msg, 2) < 2);
    assert(cleared == 1 && !stops && !port_select && !nak);
    model_tnc = false;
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
    tunnel_creek_timeout();
    tunnel_creek_stop();
    teardown(false);
    teardown(true);
    puts("gmbus: PASS");
    return 0;
}
