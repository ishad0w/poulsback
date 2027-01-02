// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Reads a monitor's EDID bit by bit over each of the chips' buses, through the line functions of
 * kernel/gma500: compiled once with the whole of each file.
 * - I2C_GMBUS, intel_gmbus.c: the ports of gma_intel_setup_gmbus, each over its own pins, and their
 *   names, rates, limits and removal; on Tunnel Creek the hardware alone (HW-TNC-008).
 * - I2C_GPIO, intel_i2c.c: the channel that gma_i2c_create makes of a pair of GPIO pins.
 * - I2C_LPC, oaktrail_lvds_i2c.c: the panel's DDC over the south cluster's GPIO (Tunnel Creek).
 *
 * The model is the electrical bus: two lines that a resistor pulls up and that the chip and the
 * monitor only ever pull down, the GPIO registers as the chip has them, and an EEPROM that answers at
 * 0x50, holds the clock for a while and sees starts, stops and bits only as levels of the lines. The
 * master above the line functions is the fixture's own, with the order of the kernel's i2c-algo-bit.
 * A wrong polarity, a line not released or a bit of another pin's changed ends a transfer. */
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
#define __iomem
/* What one of the builds does without. */
#define __maybe_unused __attribute__((unused))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define EIO 5
#define ENXIO 6
#define ENOMEM 12
#define EBUSY 16
#define ETIMEDOUT 110
#define ERR_PTR(e) ((void *)(long)(e))
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define PTR_ERR(p) ((long)(p))
#define THIS_MODULE ((void *)&held)
#define DRM_INFO(...) ((void)0)
#define DRM_DEBUG_KMS(...) ((void)0)
#define usecs_to_jiffies(us) (us)
#define I2C_NAME_SIZE 20
#define I2C_M_RD 1
#define TNC_I2C_GMBUS 32
#define TNC_I2C_LVDS_DDC 41
#define I2C_FUNC_I2C 0x1
#define I2C_FUNC_SMBUS_READ_BLOCK_DATA 0x01000000
#define I2C_FUNC_SMBUS_BLOCK_PROC_CALL 0x00008000
#define I2C_FUNC_SMBUS_EMUL 0x0eff0008
#include "i2c-registers.current.inc"

struct i2c_msg {
    u16 addr, flags, len;
    u8 *buf;
};
struct i2c_adapter;
struct i2c_algorithm {
    int (*master_xfer)(struct i2c_adapter *adapter, struct i2c_msg *msgs, int num);
    u32 (*functionality)(struct i2c_adapter *adapter);
};
struct i2c_adapter_quirks {
    u16 max_read_len, max_write_len;
};
struct i2c_adapter {
    char name[48];
    void *owner, *algo_data;
    const struct i2c_algorithm *algo;
    const struct i2c_adapter_quirks *quirks;
    struct {
        void *parent, *data;
    } dev;
    int nr;
    bool ddc_class, added;
};
struct i2c_algo_bit_data {
    void *data;
    void (*setsda)(void *data, int state);
    void (*setscl)(void *data, int state);
    int (*getsda)(void *data);
    int (*getscl)(void *data);
    int (*pre_xfer)(struct i2c_adapter *adapter);
    void (*post_xfer)(struct i2c_adapter *adapter);
    int udelay, timeout;
};
struct drm_device {
    void *dev;
};
struct intel_gmbus {
    struct i2c_adapter adapter;
    struct i2c_adapter *force_bit;
    bool hw_only;
    u32 reg0;
};
struct gma_i2c_chan {
    struct i2c_adapter base;
    struct i2c_algo_bit_data algo;
    u8 target_addr;
    struct drm_device *drm_dev;
    u32 reg;
};
struct drm_psb_private {
    struct drm_device dev;
    struct intel_gmbus *gmbus;
    u8 *gmbus_reg;
    u16 lpc_gpio_base;
    bool poulsback_shut_down;
};
#define to_drm_psb_private(d) container_of(d, struct drm_psb_private, dev)
static bool model_tnc;
#define IS_TNC(d) ((void)(d), model_tnc)
#define poulsback_i2c_class_ddc(adapter) ((adapter)->ddc_class = true)
#define i2c_set_adapdata(adapter, value) ((adapter)->dev.data = (value))
#define i2c_get_adapdata(adapter) ((adapter)->dev.data)

/* Memory: what is allocated now, and the allocation that fails. */
static int allocated, allocations, allocation_fails;
static void *allocate(size_t bytes)
{
    if (++allocations == allocation_fails)
        return NULL;
    allocated++;
    return calloc(1, bytes);
}
#define kzalloc_obj(obj) allocate(sizeof(obj))
#define kzalloc_objs(obj, n) allocate((n) * sizeof(obj))
/* The ports while an unload takes them away: what it frees then begins with an adapter. */
static const struct intel_gmbus *unloading;
static void kfree(void *p)
{
    assert(!unloading || !((const struct i2c_adapter *)p)->added);
    allocated -= p != NULL;
    free(p);
}

/* The display's power, which a transfer holds. */
static int held;
static bool asleep, transferring;
static __maybe_unused int gma_i2c_get(struct drm_device *dev)
{
    assert(dev);
    if (asleep)
        return -EIO;
    held++;
    return 0;
}
static __maybe_unused void gma_i2c_put(struct drm_device *dev)
{
    assert(dev && held > 0);
    held--;
}

/* ---- the bus ---- */

enum { CLOCK, DATA };
static struct {
    bool chip_low[2], target_low[2]; /* who pulls a line down */
    bool level[2];
} wire;
/* The monitor's EEPROM: 128 bytes at 0x50, and the reads of a released clock for which it holds it. */
static u8 edid[128];
static struct {
    enum { IDLE, ADDRESS, OFFSET, STORE, SEND } phase;
    unsigned int bits, offset, holds;
    u8 shift;
    bool acked;
    unsigned int starts, stops;
} eeprom;

static void send_bit(void)
{
    wire.target_low[DATA] = !(eeprom.shift & 0x80 >> eeprom.bits);
}
static void clock_rises(void)
{
    if (eeprom.phase == SEND) {
        eeprom.acked = !wire.level[DATA];
    } else if (eeprom.phase != IDLE && eeprom.bits < 8) {
        eeprom.shift = (u8)(eeprom.shift << 1 | wire.level[DATA]);
        eeprom.bits++;
    }
}
static void clock_falls(void)
{
    wire.target_low[DATA] = false;
    if (eeprom.phase == SEND) {
        if (++eeprom.bits < 8) {
            send_bit();
        } else if (eeprom.bits == 9) {
            eeprom.phase = eeprom.acked ? SEND : IDLE;
            eeprom.shift = edid[eeprom.offset++ % sizeof(edid)];
            eeprom.bits = 0;
            if (eeprom.acked)
                send_bit();
        }
        return;
    }
    if (eeprom.phase == IDLE || eeprom.bits < 8)
        return;
    if (eeprom.bits++ == 8) { /* the eighth bit is in: acknowledge it, and take one's time */
        if (eeprom.phase == ADDRESS && eeprom.shift >> 1 != 0x50)
            eeprom.phase = IDLE;
        wire.target_low[DATA] = eeprom.phase != IDLE;
        wire.target_low[CLOCK] = eeprom.phase != IDLE;
        eeprom.holds = 12;
        return;
    }
    eeprom.bits = 0;
    if (eeprom.phase == ADDRESS && eeprom.shift & 1) {
        eeprom.phase = SEND;
        eeprom.shift = edid[eeprom.offset++ % sizeof(edid)];
        send_bit();
    } else if (eeprom.phase == ADDRESS) {
        eeprom.phase = OFFSET;
    } else if (eeprom.phase == OFFSET) {
        eeprom.offset = eeprom.shift;
        eeprom.phase = STORE;
    } else {
        edid[eeprom.offset++ % sizeof(edid)] = eeprom.shift;
    }
}
/* The lines after one of the two pulls otherwise. */
static void settle(void)
{
    const bool clock = wire.level[CLOCK], data = wire.level[DATA];

    for (int line = CLOCK; line <= DATA; line++)
        wire.level[line] = !wire.chip_low[line] && !wire.target_low[line];
    if (clock && wire.level[CLOCK] && data != wire.level[DATA]) { /* a start or a stop */
        *(data ? &eeprom.starts : &eeprom.stops) += 1;
        eeprom.phase = data ? ADDRESS : IDLE;
        eeprom.bits = 0;
        wire.target_low[DATA] = false;
    } else if (!clock && wire.level[CLOCK]) {
        clock_rises();
    } else if (clock && !wire.level[CLOCK]) {
        clock_falls();
        wire.level[DATA] = !wire.chip_low[DATA] && !wire.target_low[DATA];
    }
}
/* A read of the pins: the EEPROM lets go of a clock that the chip has released for long enough. */
static void pins_read(void)
{
    if (!wire.target_low[CLOCK] || wire.chip_low[CLOCK] || --eeprom.holds)
        return;
    wire.target_low[CLOCK] = false;
    settle();
}

/* The fixture's own master, as i2c-algo-bit has it: a clock is high once it reads so, and the first
 * start finds both lines up. */
static unsigned long microseconds;
static bool pulled[2]; /* the lines that the registers written last pull down */
#define udelay(us) ((void)(microseconds += (us)))
static void clock_to(const struct i2c_algo_bit_data *bit, int high)
{
    bit->setscl(bit->data, high);
    assert(pulled[CLOCK] == !high);
}
static void data_to(const struct i2c_algo_bit_data *bit, int high)
{
    bit->setsda(bit->data, high);
    assert(pulled[DATA] == !high);
}
static bool clock_high(const struct i2c_algo_bit_data *bit)
{
    clock_to(bit, 1);
    for (int polls = 0; !bit->getscl(bit->data); polls++)
        if (polls == 16)
            return false;
    udelay(bit->udelay);
    return true;
}
/* Nine clocks: VALUE out (0xff to read) with the ninth bit ACK, 1 to leave it to the target. The data
 * is read only where the chip has let go of it, as two of the files let go to read. */
static int byte(const struct i2c_algo_bit_data *bit, u8 value, int ack)
{
    int in = 0;

    for (int i = 0; i < 9; i++) {
        const int out = i == 8 ? ack : !!(value & 0x80 >> i);

        data_to(bit, out);
        udelay(bit->udelay);
        if (!clock_high(bit))
            return -ETIMEDOUT;
        in = in << 1 | (out && bit->getsda(bit->data));
        clock_to(bit, 0);
    }
    return in;
}
static int bit_messages(const struct i2c_algo_bit_data *bit, struct i2c_msg *msgs, int num)
{
    for (int i = 0; i < num; i++) {
        const bool read = msgs[i].flags & I2C_M_RD;
        int in;

        if (i) {
            data_to(bit, 1);
            if (!clock_high(bit))
                return -ETIMEDOUT;
        }
        data_to(bit, 0);
        udelay(bit->udelay);
        clock_to(bit, 0);
        in = byte(bit, (u8)(msgs[i].addr << 1 | read), 1);
        if (in < 0 || in & 1)
            return in < 0 ? in : -ENXIO;
        for (int n = 0; n < msgs[i].len; n++) {
            in = byte(bit, read ? 0xff : msgs[i].buf[n], read ? n + 1 == msgs[i].len : 1);
            if (in < 0 || (!read && in & 1))
                return in < 0 ? in : -EIO;
            if (read)
                msgs[i].buf[n] = (u8)(in >> 1);
        }
    }
    return num;
}
static int bit_xfer(struct i2c_adapter *adapter, struct i2c_msg *msgs, int num)
{
    const struct i2c_algo_bit_data *bit = adapter->algo_data;
    int ret = bit->pre_xfer ? bit->pre_xfer(adapter) : 0;

    if (ret)
        return ret;
    transferring = bit->pre_xfer;
    ret = bit_messages(bit, msgs, num);
    data_to(bit, 0);
    clock_high(bit);
    data_to(bit, 1);
    transferring = false;
    if (bit->post_xfer)
        bit->post_xfer(adapter);
    return ret;
}
static int functionality_asked;
static u32 bit_func(struct i2c_adapter *adapter)
{
    assert(adapter->added);
    functionality_asked++;
    return I2C_FUNC_I2C;
}
static const struct i2c_algorithm bit_algorithm = {bit_xfer, bit_func};

/* The I2C core: the adapters it has, and the one it refuses. */
static int adapters, additions, addition_fails;
static int i2c_add_adapter(struct i2c_adapter *adapter)
{
    assert(adapter->algo && adapter->owner == THIS_MODULE && !adapter->added);
    assert(adapter->name[0] && adapter->dev.parent == &held);
    if (++additions == addition_fails)
        return -EBUSY;
    adapter->added = true;
    adapters++;
    return 0;
}
static int i2c_add_numbered_adapter(struct i2c_adapter *adapter)
{
    assert(model_tnc && adapter->nr);
    return i2c_add_adapter(adapter);
}
static __maybe_unused int i2c_bit_add_bus(struct i2c_adapter *adapter)
{
    assert(!model_tnc);
    adapter->algo = &bit_algorithm;
    return i2c_add_adapter(adapter);
}
static __maybe_unused int i2c_bit_add_numbered_bus(struct i2c_adapter *adapter)
{
    adapter->algo = &bit_algorithm;
    return i2c_add_numbered_adapter(adapter);
}
static void i2c_del_adapter(struct i2c_adapter *adapter)
{
    assert(adapter->added);
    /* A port's open /dev/i2c-N may call its pins' adapter until the port is gone. */
    for (int i = 0; unloading && i < GMBUS_NUM_PORTS; i++)
        assert(unloading[i].force_bit != adapter || !unloading[i].adapter.added);
    adapter->added = false;
    adapters--;
}

/* ---- the registers ---- */

/* A pair's register, which MASK bits make a write change: each line's direction and level. The
 * firmware turned off two pull-ups; nothing else sets those bits back. The pair at MONITOR has the
 * EEPROM, the lines of the others are only pulled up. */
#define PULLUPS (GPIO_DATA_PULLUP_DISABLE | GPIO_CLOCK_PULLUP_DISABLE)
static struct {
    bool out[2], high[2];
    u32 pullups;
} pair[6];
static u32 monitor, writes;
static unsigned int pair_at(u32 reg)
{
    assert(reg >= GPIOA && reg <= GPIOF && !(reg & 3));
    assert(!transferring || held);
    return (reg - GPIOA) / 4;
}
static __maybe_unused u32 pair_read(u32 reg)
{
    const unsigned int n = pair_at(reg);
    u32 value = pair[n].pullups;

    if (reg == monitor)
        pins_read();
    for (int line = CLOCK; line <= DATA; line++) {
        const bool high = reg == monitor ? wire.level[line] : !pair[n].out[line];

        value |=
            (u32)((high ? GPIO_CLOCK_VAL_IN : 0) | (pair[n].out[line] ? GPIO_CLOCK_DIR_OUT : 0))
            << 8 * line;
    }
    return value;
}
static __maybe_unused void pair_write(u32 reg, u32 value)
{
    const unsigned int n = pair_at(reg);

    writes++;
    pair[n].pullups = value & PULLUPS;
    for (int line = CLOCK; line <= DATA; line++) {
        const u32 bits = value >> 8 * line;

        if (bits & GPIO_CLOCK_VAL_MASK)
            pair[n].high[line] = bits & GPIO_CLOCK_VAL_OUT;
        if (bits & GPIO_CLOCK_DIR_MASK)
            pair[n].out[line] = bits & GPIO_CLOCK_DIR_OUT;
        /* a line driven high would fight a target that pulls it down */
        assert(!pair[n].out[line] || !pair[n].high[line]);
        pulled[line] = pair[n].out[line];
        if (reg == monitor)
            wire.chip_low[line] = pulled[line];
    }
    if (reg == monitor)
        settle();
}

/* Everything as the firmware left it: both lines of each pair held down by the chip. */
static void reset(u32 at)
{
    memset(&wire, 0, sizeof(wire));
    memset(&eeprom, 0, sizeof(eeprom));
    wire.chip_low[CLOCK] = wire.chip_low[DATA] = true;
    for (unsigned int n = 0; n < ARRAY_SIZE(pair); n++) {
        pair[n].out[CLOCK] = pair[n].out[DATA] = true;
        pair[n].high[CLOCK] = pair[n].high[DATA] = false;
        pair[n].pullups = n & 1 ? PULLUPS : (u32)GPIO_DATA_PULLUP_DISABLE;
    }
    for (unsigned int i = 0; i < sizeof(edid); i++)
        edid[i] = (u8)(i * 37 + 11);
    monitor = at;
    allocations = allocation_fails = additions = addition_fails = 0;
}
static __maybe_unused void check_pullups(void)
{
    for (unsigned int n = 0; n < ARRAY_SIZE(pair); n++)
        assert(pair[n].pullups == (n & 1 ? PULLUPS : (u32)GPIO_DATA_PULLUP_DISABLE));
}

/* A DDC read as the DRM core makes it, a write into the EEPROM, and an address nobody answers at:
 * each ends with a stop, both lines up and the display's power given back. */
static void check_transfers(struct i2c_adapter *adapter)
{
    u8 offset = 0, data[sizeof(edid)] = {0}, store[3] = {0x12, 0xa5, 0x5a};
    struct i2c_msg read[] = {{0x50, 0, 1, &offset}, {0x50, I2C_M_RD, sizeof(data), data}};
    struct i2c_msg write = {0x50, 0, sizeof(store), store}, nobody = {0x37, 0, 1, &offset};

    assert(adapter->added);
    eeprom.starts = eeprom.stops = 0;
    assert(adapter->algo->master_xfer(adapter, read, 2) == 2);
    assert(!memcmp(data, edid, sizeof(data)));
    assert(eeprom.starts == 2 && eeprom.stops == 1 && !held);
    assert(adapter->algo->master_xfer(adapter, &write, 1) == 1);
    assert(edid[0x12] == 0xa5 && edid[0x13] == 0x5a && edid[0x14] == data[0x14]);
    assert(adapter->algo->master_xfer(adapter, &nobody, 1) == -ENXIO);
    assert(eeprom.starts == 4 && eeprom.stops == 3 && !held);
    assert(wire.level[CLOCK] && wire.level[DATA]);
}

#if defined(I2C_GMBUS)
static u8 window[0x6000];
static u32 port_select;
static u32 ioread32(const u8 *at)
{
    return pair_read((u32)(at - window));
}
static void iowrite32(u32 value, u8 *at)
{
    if (at == window + GMBUS0)
        port_select = value;
    else
        pair_write((u32)(at - window), value);
}
static const unsigned long jiffies;
#define msecs_to_jiffies(ms) (ms)
#define time_after(a, b) ((a) > (b))
#define in_dbg_master() false
#define usleep_range(least, most) ((void)0)
struct mutex {
    bool locked;
};
#define DEFINE_MUTEX(name) struct mutex name
static void mutex_lock(struct mutex *m)
{
    assert(!m->locked);
    m->locked = true;
}
static void mutex_unlock(struct mutex *m)
{
    assert(m->locked);
    m->locked = false;
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "i2c-lines.current.inc"
#pragma GCC diagnostic pop

static const struct {
    const char *name;
    u32 pins;
} port[GMBUS_NUM_PORTS] = {{"gma500 gmbus disabled", 0}, {"gma500 gmbus ssc", GPIOB},
                           {"gma500 gmbus vga", GPIOA},  {"gma500 gmbus panel", GPIOC},
                           {"gma500 gmbus dpc", GPIOD},  {"gma500 gmbus dpb", GPIOE},
                           {"gma500 gmbus reserved", 0}, {"gma500 gmbus dpd", GPIOF}};
#define PAIRS 6

static void gone(const struct drm_psb_private *p)
{
    assert(!p->gmbus && !allocated && !adapters && !held);
}
/* The unload, which takes nothing away after a PCI shutdown, and nothing twice. */
static void teardown(struct drm_psb_private *p)
{
    const int there = adapters;

    p->poulsback_shut_down = true;
    gma_intel_teardown_gmbus(&p->dev);
    assert(p->gmbus && p->gmbus_reg && adapters == there);
    p->poulsback_shut_down = false;
    unloading = p->gmbus;
    for (int times = 0; times < 2; times++)
        gma_intel_teardown_gmbus(&p->dev);
    unloading = NULL;
    assert(!p->gmbus_reg);
    gone(p);
}
/* A monitor at each pair in turn answers on the port that the pair belongs to and on no other. */
static void monitors(struct drm_psb_private *p)
{
    for (int at = 0; at < GMBUS_NUM_PORTS; at++) {
        if (!port[at].pins)
            continue;
        reset(port[at].pins);
        for (int i = 0; i < GMBUS_NUM_PORTS; i++) {
            struct intel_gmbus *b = &p->gmbus[i];
            u8 offset = 0;
            struct i2c_msg msg = {0x50, 0, 1, &offset};

            assert(!b->force_bit == !port[i].pins);
            if (i != at && b->force_bit)
                assert(b->adapter.algo->master_xfer(&b->adapter, &msg, 1) == -ENXIO);
        }
        port_select = 0xff;
        check_transfers(&p->gmbus[at].adapter);
        assert(!port_select); /* the hardware's own master is off meanwhile */
        check_pullups();
    }
}
static void ports(void)
{
    struct drm_psb_private p = {.dev.dev = &held, .gmbus_reg = window};
    struct i2c_adapter *vga;

    reset(0);
    port_select = 0xff;
    assert(!gma_intel_setup_gmbus(&p.dev) && !port_select);
    assert(adapters == GMBUS_NUM_PORTS + PAIRS && allocated == 1 + PAIRS);
    for (int i = 0; i < GMBUS_NUM_PORTS; i++) {
        const struct intel_gmbus *b = &p.gmbus[i];

        assert(!strcmp(b->adapter.name, port[i].name) && b->adapter.ddc_class);
        assert(b->reg0 == ((u32)i | GMBUS_RATE_100KHZ) && !b->hw_only && !b->adapter.quirks);
        if (b->force_bit) {
            const struct i2c_algo_bit_data *bit = b->force_bit->algo_data;
            char name[] = "gma500 GPIO?";

            name[sizeof(name) - 2] = (char)('A' + (port[i].pins - GPIOA) / 4);
            assert(!strcmp(b->force_bit->name, name) && b->force_bit->owner == THIS_MODULE);
            assert(bit->udelay == 20 && bit->timeout == 2200);
        }
    }
    monitors(&p);

    /* what a client may ask of a port, with the pins' adapter asked too */
    vga = &p.gmbus[GMBUS_PORT_VGADDC].adapter;
    functionality_asked = 0;
    assert(vga->algo->functionality(vga) ==
           (I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL | I2C_FUNC_SMBUS_READ_BLOCK_DATA |
            I2C_FUNC_SMBUS_BLOCK_PROC_CALL));
    assert(functionality_asked == 1);
    /* the rate alone */
    for (int speed = 3; speed >= 0; speed--) {
        gma_intel_gmbus_set_speed(vga, speed);
        assert(p.gmbus[GMBUS_PORT_VGADDC].reg0 == (GMBUS_PORT_VGADDC | (u32)speed << 8));
    }
    /* the pins given up and taken back, each once however often it is asked */
    for (int times = 0; times < 2; times++) {
        gma_intel_gmbus_force_bit(vga, false);
        assert(!p.gmbus[GMBUS_PORT_VGADDC].force_bit && allocated == PAIRS);
        assert(adapters == GMBUS_NUM_PORTS + PAIRS - 1);
    }
    gma_intel_gmbus_set_speed(vga, 2); /* the port's number is the low byte alone */
    for (int times = 0; times < 2; times++) {
        gma_intel_gmbus_force_bit(vga, true);
        assert(!strcmp(p.gmbus[GMBUS_PORT_VGADDC].force_bit->name, "gma500 GPIOA"));
        assert(allocated == 1 + PAIRS && adapters == GMBUS_NUM_PORTS + PAIRS);
    }
    /* a display that does not wake: no transfer */
    asleep = true;
    writes = 0;
    assert(vga->algo->master_xfer(vga, NULL, 0) == -EIO && !writes && !held);
    asleep = false;
    teardown(&p);
}
/* A setup that fails at any step leaves nothing. */
static void refusals(void)
{
    struct drm_psb_private p = {.dev.dev = &held, .gmbus_reg = window};

    reset(0);
    allocation_fails = 1;
    assert(gma_intel_setup_gmbus(&p.dev) == -ENOMEM);
    gone(&p);
    /* the additions: a port, then its pins' adapter when it has one */
    for (int i = 0, step = 1; i < GMBUS_NUM_PORTS; step += 1 + !!port[i++].pins) {
        reset(0);
        addition_fails = step;
        assert(gma_intel_setup_gmbus(&p.dev) == -EBUSY);
        gone(&p);
        if (!port[i].pins)
            continue;
        /* without its pins' adapter a port is the hardware's alone */
        reset(0);
        addition_fails = step + 1;
        assert(!gma_intel_setup_gmbus(&p.dev) && !p.gmbus[i].force_bit);
        assert(adapters == GMBUS_NUM_PORTS + PAIRS - 1 && allocated == PAIRS);
        teardown(&p);
        p.gmbus_reg = window;
    }
}
/* Tunnel Creek: fixed numbers, messages of at most 256 bytes, no legacy client and no pins. */
static void tunnel_creek(void)
{
    struct drm_psb_private p = {.dev.dev = &held, .gmbus_reg = window};

    model_tnc = true;
    reset(0);
    writes = 0;
    assert(!gma_intel_setup_gmbus(&p.dev) && !writes);
    assert(adapters == GMBUS_NUM_PORTS && allocated == 1);
    for (int i = 0; i < GMBUS_NUM_PORTS; i++) {
        const struct intel_gmbus *b = &p.gmbus[i];

        assert(b->hw_only && !b->force_bit && !b->adapter.ddc_class);
        assert(b->adapter.nr == TNC_I2C_GMBUS + i && b->reg0 == (u32)i);
        assert(b->adapter.quirks->max_read_len == 256 && b->adapter.quirks->max_write_len == 256);
    }
    functionality_asked = 0;
    assert(p.gmbus[3].adapter.algo->functionality(&p.gmbus[3].adapter) && !functionality_asked);
    teardown(&p);
    model_tnc = false;
}
int main(void)
{
    ports();
    refusals();
    tunnel_creek();
    puts("PASS: I2C over the GMBUS pins");
    return 0;
}

#elif defined(I2C_GPIO)
#define REG_READ(reg) ((void)dev, pair_read(reg))
#define REG_WRITE(reg, value) ((void)dev, pair_write(reg, value))
#include "i2c-lines.current.inc"

int main(void)
{
    struct drm_device dev = {&held};
    u8 byte_read = 0;
    struct i2c_msg msg = {0x50, I2C_M_RD, 1, &byte_read};
    struct gma_i2c_chan *chan;

    for (u32 reg = GPIOA; reg <= GPIOF; reg += 4) {
        reset(reg);
        chan = gma_i2c_create(&dev, reg, "LVDSDDC_C");
        assert(chan && allocated == 1 && adapters == 1 && chan->reg == reg);
        assert(wire.level[CLOCK] && wire.level[DATA]); /* a new bus is an idle one */
        assert(!strcmp(chan->base.name, "intel drm LVDSDDC_C"));
        assert(chan->algo.udelay == 20 && chan->algo.timeout == 2200);
        check_transfers(&chan->base);
        check_pullups();
        for (unsigned int n = 0; n < ARRAY_SIZE(pair); n++) /* no other pair was touched */
            assert(pair[n].out[CLOCK] == (GPIOA + 4 * n != reg));
        asleep = true;
        writes = 0;
        assert(chan->base.algo->master_xfer(&chan->base, &msg, 1) == -EIO && !writes && !held);
        asleep = false;
        gma_i2c_destroy(chan);
        assert(!allocated && !adapters);
    }
    gma_i2c_destroy(NULL);
    reset(GPIOC);
    allocation_fails = 1;
    assert(!gma_i2c_create(&dev, GPIOC, "x") && !allocated);
    reset(GPIOC);
    addition_fails = 1;
    assert(!gma_i2c_create(&dev, GPIOC, "x") && !allocated && !adapters);
    puts("PASS: I2C over a pair of GPIO pins");
    return 0;
}

#elif defined(I2C_LPC)
/* The south cluster's suspend-well GPIO: each pin an input (1) or an output, and its level. A read of
 * the level gives the line, a write the level of an output. The other pins are other devices'. */
#define PORT 0x480U
enum { DIRECTION = PORT + 0x24, LEVEL = PORT + 0x28, CLOCK_PIN = 0x08, DATA_PIN = 0x10 };
#define OTHERS 0xa5a5a5a5U
static u32 direction, level;
static void lpc_settle(void)
{
    static const u32 pin[] = {CLOCK_PIN, DATA_PIN};

    for (int line = CLOCK; line <= DATA; line++) {
        wire.chip_low[line] = pulled[line] = !(direction & pin[line]) && !(level & pin[line]);
        /* driven high against a target that pulls down */
        assert(direction & pin[line] || !(level & pin[line]) || !wire.target_low[line]);
    }
    settle();
}
static u32 inl(u32 at)
{
    if (at == DIRECTION)
        return direction;
    assert(at == LEVEL);
    pins_read();
    return (level & ~(u32)(CLOCK_PIN | DATA_PIN)) | (wire.level[CLOCK] ? CLOCK_PIN : 0) |
           (wire.level[DATA] ? DATA_PIN : 0);
}
static void outl(u32 value, u32 at)
{
    assert(at == DIRECTION || at == LEVEL);
    *(at == LEVEL ? &level : &direction) = value;
    assert(!((value ^ OTHERS) & ~(u32)(CLOCK_PIN | DATA_PIN)));
    lpc_settle();
}
#define strscpy(to, from, size) ((void)snprintf(to, size, "%s", from))
#include "i2c-lines.current.inc"

int main(void)
{
    struct drm_psb_private p = {.dev.dev = &held, .lpc_gpio_base = PORT};
    struct gma_i2c_chan *chan;

    for (int chip = 0; chip < 2; chip++) {
        model_tnc = chip;
        reset(0);
        direction = level = OTHERS & ~(u32)(CLOCK_PIN | DATA_PIN);
        lpc_settle();
        chan = oaktrail_lvds_i2c_init(&p.dev);
        assert(!IS_ERR(chan) && allocated == 1 && adapters == 1);
        assert(wire.level[CLOCK] && wire.level[DATA]);
        assert(!strcmp(chan->base.name, "gma500 LPC") && chan->drm_dev == &p.dev);
        assert(chan->base.nr == (chip ? TNC_I2C_LVDS_DDC : 0));
        assert(chan->algo.udelay == 100 && chan->algo.timeout == 2200);
        check_transfers(&chan->base);
        assert(direction & CLOCK_PIN && direction & DATA_PIN);
        i2c_del_adapter(&chan->base);
        kfree(chan);

        reset(0);
        allocation_fails = 1;
        assert(PTR_ERR(oaktrail_lvds_i2c_init(&p.dev)) == -ENOMEM && !allocated);
        reset(0);
        addition_fails = 1;
        assert(PTR_ERR(oaktrail_lvds_i2c_init(&p.dev)) == -EBUSY && !allocated && !adapters);
    }
    puts("PASS: I2C over the LPC pins");
    return 0;
}
#endif
