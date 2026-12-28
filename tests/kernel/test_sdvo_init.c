// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes psb_intel_sdvo_init with its output setup from a series' gma500.patch: each of its
 * steps fails in turn, on a device with every output. A failed init leaves no connector that
 * names the freed encoder (psb_setup_outputs reads every connector's encoder), no allocation
 * and no DDC adapter, and keeps another encoder's connector. And its VGA detection: 6.1's poll
 * reads no EDID of a monitor that is connected already; from 6.6 on nothing polls VGA. And its HDMI
 * detection, polled on Tunnel Creek alone, and which GMBUS port the device is on. And how a
 * command's messages go out: on Tunnel Creek each argument alone. And that a command and its answer
 * have one hold of the bus, with the wait between them; a device with a TV output gets that wait
 * when it is asked for its displays, and its TV modes come from all three bytes of the answer. And
 * the DDC transfer: the bus switch and the
 * monitor's messages on one hold of the bus, behind the gate. */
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
#define THIS_MODULE NULL
#define GFP_KERNEL 0
#define I2C_NAME_SIZE 48
#define I2C_CLASS_DDC (1 << 3)
#define SDVOB 0x61140
#define SDVOC 0x61160
#define SDVOB_HOTPLUG_INT_STATUS (1 << 6)
#define SDVOC_HOTPLUG_INT_STATUS (1 << 7)
#define INTEL_OUTPUT_SDVO 3
#define INTEL_OUTPUT_LVDS 4
#define INTEL_SDVO_NON_TV_CLONE_BIT 1
#define INTEL_SDVO_TV_CLONE_BIT 2
#define INTEL_SDVO_LVDS_CLONE_BIT 3
#define INTEL_ANALOG_CLONE_BIT 4
#define DRM_CONNECTOR_POLL_CONNECT 2
#define DRM_CONNECTOR_POLL_DISCONNECT 4
#define SubPixelHorizontalRGB 1
enum { DRM_MODE_ENCODER_DAC = 1, DRM_MODE_ENCODER_TMDS, DRM_MODE_ENCODER_LVDS };
#define DRM_MODE_ENCODER_TVDAC 4
#define DRM_MODE_CONNECTOR_VGA 1
#define DRM_MODE_CONNECTOR_DVID 3
#define DRM_MODE_CONNECTOR_SVIDEO 6
#define DRM_MODE_CONNECTOR_LVDS 7
#define DRM_MODE_CONNECTOR_HDMIA 11
#define DRM_DEBUG_KMS(...) ((void)0)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define list_entry(p, pos, member) container_of(p, __typeof__(*pos), member)
#define list_for_each_entry(pos, list, member)                                                     \
    for (pos = list_entry((list)->next, pos, member); &pos->member != (list);                      \
         pos = list_entry(pos->member.next, pos, member))
#define list_for_each_entry_safe(pos, n, list, member)                                             \
    for (pos = list_entry((list)->next, pos, member),                                              \
        n = list_entry(pos->member.next, pos, member);                                             \
         &pos->member != (list); pos = n, n = list_entry(n->member.next, n, member))

struct list_head {
    struct list_head *next, *prev;
};
struct i2c_adapter;
struct i2c_msg {
    u16 addr, flags, len;
    u8 *buf;
};
struct i2c_algorithm {
    int (*master_xfer)(struct i2c_adapter *, struct i2c_msg *, int);
};
struct i2c_adapter {
    void *owner, *algo_data;
    int nr;
    unsigned int class; /* to Linux 6.6 */
    char name[I2C_NAME_SIZE];
    bool added;
    const struct i2c_algorithm *algo;
    const int *quirks;
    struct {
        void *parent;
    } dev;
};
struct drm_display_mode {
    int unused;
};
struct edid {
    u8 input;
};
#define DRM_EDID_INPUT_DIGITAL (1 << 7)
enum drm_connector_status {
    connector_status_connected = 1,
    connector_status_disconnected,
    connector_status_unknown
};
struct drm_property {
    int unused;
};
struct drm_device {
    void *dev;
    struct {
        struct list_head connector_list;
    } mode_config;
};
struct drm_connector {
    struct drm_device *dev;
    struct list_head head;
    enum drm_connector_status status;
    int connector_type, polled;
    bool interlace_allowed, doublescan_allowed;
    struct {
        int subpixel_order;
    } display_info;
};
struct drm_encoder {
    struct drm_device *dev;
    int encoder_type;
};
struct drm_encoder_funcs {
    void (*destroy)(struct drm_encoder *);
};
struct gma_encoder {
    struct drm_encoder base;
    int type, clone_mask, crtc_mask;
    bool needs_tv_clock;
};
struct gma_connector {
    struct drm_connector base;
    struct gma_encoder *encoder;
    void (*save)(struct drm_connector *);
    int (*restore)(struct drm_connector *);
    int (*apply)(struct drm_connector *, struct drm_property *, uint64_t);
};
struct sdvo_device_mapping {
    u8 initialized, i2c_pin, i2c_speed;
};
struct intel_gmbus {
    struct i2c_adapter adapter;
};
#define GMBUS_PORT_DPB 5
#define GMBUS_NUM_PORTS 8
#define GMBUS_RATE_1MHZ (3 << 8)
struct drm_psb_private {
    struct drm_device dev;
    u32 hotplug_supported_mask;
    struct sdvo_device_mapping sdvo_mappings[2];
    struct intel_gmbus *gmbus;
};
#define to_gma_encoder(e) container_of(e, struct gma_encoder, base)
#define to_gma_connector(c) container_of(c, struct gma_connector, base)
#include "psb_intel_sdvo_regs.h"
#include "sdvo-init-types.current.inc"

static const int limits;
static struct intel_gmbus ports[GMBUS_NUM_PORTS];
static struct drm_psb_private psb = {.gmbus = ports};
static struct drm_device drm;
static struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    assert(dev == &drm);
    return &psb;
}
static struct psb_intel_sdvo *to_psb_intel_sdvo(struct drm_encoder *encoder)
{
    return container_of(encoder, struct psb_intel_sdvo, base.base);
}
static struct psb_intel_sdvo_connector *to_psb_intel_sdvo_connector(struct drm_connector *connector)
{
    return container_of(connector, struct psb_intel_sdvo_connector, base.base);
}
static struct gma_encoder *gma_attached_encoder(struct drm_connector *connector)
{
    return to_gma_connector(connector)->encoder;
}

/* Every step of the init that can fail takes a number; number fail_at fails. */
static int step, fail_at;
static bool succeeds(void)
{
    return step++ != fail_at;
}
static int allocations, adapters, encoders;
static void *kzalloc(size_t size, int flags)
{
    (void)flags;
    if (!succeeds())
        return NULL;
    allocations++;
    return calloc(1, size);
}
#define kzalloc_obj(object) kzalloc(sizeof(object), GFP_KERNEL)
static void kfree(void *p)
{
    allocations--;
    free(p);
}
static int add_adapter(struct i2c_adapter *adapter)
{
    /* The port's message limits before a client can use the proxy. */
    assert(adapter->quirks);
    /* A client that reads at once: the transfer's gate takes the encoder's device. */
    assert(((struct psb_intel_sdvo *)adapter->algo_data)->base.base.dev == &drm);
    if (!succeeds())
        return -1;
    adapter->added = true;
    adapters++;
    return 0;
}
/* HW-TNC-008: on Tunnel Creek the proxy has a number of its own; elsewhere the I2C core chooses. */
#define TNC_I2C_SDVO_DDC 40
static bool tunnel_creek;
static int i2c_add_adapter(struct i2c_adapter *adapter)
{
    assert(!tunnel_creek);
    return add_adapter(adapter);
}
static int i2c_add_numbered_adapter(struct i2c_adapter *adapter)
{
    assert(tunnel_creek && adapter->nr == TNC_I2C_SDVO_DDC);
    return add_adapter(adapter);
}
static void i2c_del_adapter(struct i2c_adapter *adapter)
{
    /* i2c_del_adapter returns on one that was never added. */
    adapters -= adapter->added;
    adapter->added = false;
}
static void drm_mode_destroy(struct drm_device *dev, struct drm_display_mode *mode)
{
    (void)dev;
    kfree(mode);
}
static int drm_encoder_init(struct drm_device *dev, struct drm_encoder *encoder,
                            const struct drm_encoder_funcs *funcs, int type, const char *name)
{
    (void)type;
    (void)name;
    assert(funcs->destroy);
    if (!succeeds())
        return -1;
    encoder->dev = dev;
    encoders++;
    return 0;
}
static void drm_encoder_cleanup(struct drm_encoder *encoder)
{
    struct drm_connector *connector;

    /* The connectors go before the encoder that they name. */
    list_for_each_entry(connector, &encoder->dev->mode_config.connector_list, head)
        assert(gma_attached_encoder(connector) != to_gma_encoder(encoder));
    encoders--;
}
static int drm_connector_init(struct drm_device *dev, struct drm_connector *connector,
                              const int *funcs, int type)
{
    struct list_head *list = &dev->mode_config.connector_list;

    (void)funcs;
    connector->dev = dev;
    connector->connector_type = type;
    connector->head.next = list;
    connector->head.prev = list->prev;
    list->prev->next = &connector->head;
    list->prev = &connector->head;
    return 0;
}
static void drm_connector_cleanup(struct drm_connector *connector)
{
    connector->head.prev->next = connector->head.next;
    connector->head.next->prev = connector->head.prev;
    memset(connector, 0, sizeof(*connector));
}
static void drm_encoder_helper_add(struct drm_encoder *encoder, const int *funcs)
{
    (void)encoder;
    (void)funcs;
}
static void drm_connector_helper_add(struct drm_connector *connector, const int *funcs)
{
    (void)connector;
    (void)funcs;
}
static void gma_connector_attach_encoder(struct gma_connector *connector,
                                         struct gma_encoder *encoder)
{
    connector->encoder = encoder;
}

static const struct i2c_algorithm psb_intel_sdvo_ddc_proxy;
static const int psb_intel_sdvo_helper_funcs, psb_intel_sdvo_connector_funcs,
    psb_intel_sdvo_connector_helper_funcs;
static void psb_intel_sdvo_save(struct drm_connector *connector)
{
    (void)connector;
}
static int psb_intel_sdvo_restore(struct drm_connector *connector)
{
    (void)connector;
    return 0;
}
static int psb_intel_sdvo_set_property(struct drm_connector *connector,
                                       struct drm_property *property, uint64_t value)
{
    (void)connector;
    (void)property;
    (void)value;
    return 0;
}
#if LINUX_SERIES < 612
#define psb_intel_sdvo_get_target_addr psb_intel_sdvo_get_slave_addr
#endif
static u8 psb_intel_sdvo_get_target_addr(struct drm_device *dev, int sdvo_reg)
{
    (void)dev;
    return sdvo_reg == SDVOB ? 0x70 : 0x72;
}
#define IS_TNC(dev) ((void)(dev), tunnel_creek)
static int bit_banged, bus_speed;
static void gma_intel_gmbus_set_speed(struct i2c_adapter *adapter, int speed)
{
    (void)adapter;
    bus_speed = speed;
}
static void gma_intel_gmbus_force_bit(struct i2c_adapter *adapter, bool force)
{
    (void)adapter;
    bit_banged += force;
}
static void psb_intel_sdvo_select_ddc_bus(struct drm_psb_private *dev_priv,
                                          struct psb_intel_sdvo *sdvo, u32 reg)
{
    (void)dev_priv;
    (void)sdvo;
    (void)reg;
}
static bool psb_intel_sdvo_is_hdmi_connector(struct psb_intel_sdvo *sdvo, int device)
{
    (void)sdvo;
    return device == 1;
}
static void psb_intel_sdvo_add_hdmi_properties(struct psb_intel_sdvo_connector *connector)
{
    (void)connector;
}

/* The bus: how many messages each transfer had, and the first one's register. */
#define I2C_LOCK_SEGMENT 2
static struct {
    int held, holds, transfers, count[12], first[12], fail_at, answer;
    int pending; /* so many status reads say "pending" */
    u8 status;   /* then this */
} bus_seen;
static int __i2c_transfer(struct i2c_adapter *adapter, struct i2c_msg *msgs, int count)
{
    int n = bus_seen.transfers++;

    assert(adapter == &ports[5].adapter);
    assert(bus_seen.held == 1 && n < 12);
    bus_seen.count[n] = count;
    bus_seen.first[n] = msgs->buf[0];
    if (n == bus_seen.fail_at)
        return bus_seen.answer;
    if (count == 2) { /* a register: the status, or a return byte that tells its number */
        if (msgs[0].buf[0] != SDVO_I2C_CMD_STATUS)
            msgs[1].buf[0] = msgs[0].buf[0];
        else
            msgs[1].buf[0] = bus_seen.pending-- > 0 ? SDVO_CMD_STATUS_PENDING : bus_seen.status;
    }
    return count;
}
static void i2c_lock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
    assert(adapter == &ports[5].adapter);
    assert(flags == I2C_LOCK_SEGMENT && !bus_seen.held++);
    bus_seen.holds++;
}
static void i2c_unlock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
    assert(adapter == &ports[5].adapter);
    assert(flags == I2C_LOCK_SEGMENT && !--bus_seen.held);
}

/* The device's commands, and the properties whose limits they read. */
static u16 device_outputs;
static bool psb_intel_sdvo_read_byte(struct psb_intel_sdvo *sdvo, u8 addr, u8 *byte)
{
    assert(sdvo && bus_seen.held);
    *byte = addr;
    return succeeds();
}
static bool psb_intel_sdvo_get_capabilities(struct psb_intel_sdvo *sdvo,
                                            struct psb_intel_sdvo_caps *caps)
{
    (void)sdvo;
    caps->output_flags = device_outputs;
    return succeeds();
}
static bool psb_intel_sdvo_tv_create_property(struct psb_intel_sdvo *sdvo,
                                              struct psb_intel_sdvo_connector *connector, int type)
{
    (void)sdvo;
    assert(connector->output_flag == type);
    return succeeds();
}
static bool psb_intel_sdvo_create_enhance_property(struct psb_intel_sdvo *sdvo,
                                                   struct psb_intel_sdvo_connector *connector)
{
    (void)sdvo;
    (void)connector;
    return succeeds();
}
static bool psb_intel_sdvo_set_target_input(struct psb_intel_sdvo *sdvo)
{
    (void)sdvo;
    return succeeds();
}
static bool psb_intel_sdvo_get_input_pixel_clock_range(struct psb_intel_sdvo *sdvo, int *min,
                                                       int *max)
{
    (void)sdvo;
    *min = *max = 0;
    return succeeds();
}

/* What the device senses, and its DDC bus. */
static u16 sensed;
static int edid_reads;
static struct edid monitor;
static bool no_edid;
static bool drm_detect_hdmi_monitor(const struct edid *edid)
{
    (void)edid;
    return true;
}
static bool drm_detect_monitor_audio(const struct edid *edid)
{
    (void)edid;
    return true;
}
static unsigned int slept;
static void msleep(unsigned int ms)
{
    slept += ms;
}
static struct psb_intel_sdvo *intel_attached_sdvo(struct drm_connector *connector)
{
    return to_psb_intel_sdvo(&gma_attached_encoder(connector)->base);
}
static bool psb_intel_sdvo_write_cmd(struct psb_intel_sdvo *sdvo, u8 cmd, const void *args, int len)
{
    assert(sdvo && bus_seen.held);
    (void)args;
    return cmd == SDVO_CMD_GET_ATTACHED_DISPLAYS && !len;
}
static bool psb_intel_sdvo_read_response(struct psb_intel_sdvo *sdvo, void *response, int len)
{
    assert(sdvo && bus_seen.held);
    memcpy(response, &sensed, (size_t)len);
    return true;
}
static struct edid *psb_intel_sdvo_get_edid(struct drm_connector *connector)
{
    struct edid *edid = malloc(sizeof(*edid));

    (void)connector;
    edid_reads++;
    if (no_edid) {
        free(edid);
        return NULL;
    }
    allocations++;
    *edid = monitor;
    return edid;
}
#include "sdvo-init.current.inc"

/* The driver's own command path, for the DDC transfer and the exchanges; the init above keeps its
 * stand-ins. */
#define I2C_M_RD 1
#define DRM_ERROR(...) assert(!"too many arguments")
static int gate, gate_users;
static int gma_i2c_get(struct drm_device *dev)
{
    assert(dev == &drm && !bus_seen.held);
    gate_users += !gate;
    return gate;
}
static void gma_i2c_put(struct drm_device *dev)
{
    assert(dev == &drm && !bus_seen.held && gate_users == 1);
    gate_users--;
}
static void psb_intel_sdvo_debug_write(struct psb_intel_sdvo *sdvo, u8 cmd, const void *args,
                                       int len)
{
    (void)sdvo;
    assert(cmd != SDVO_CMD_SET_CONTROL_BUS_SWITCH || (*(const u8 *)args == 4 && len == 1));
}
#define max_t(type, a, b) ((type)(a) > (type)(b) ? (type)(a) : (type)(b))
#define udelay(us) ((void)(us))
#define drm_WARN_ON(dev, condition) assert(dev) /* the kernel compares int with size_t here */
/* As many modes as an answer of three bytes has bits: each is told by its place. */
static struct drm_display_mode sdvo_tv_modes[24];
static u32 modes_added;
static struct drm_display_mode *drm_mode_duplicate(struct drm_device *dev,
                                                   struct drm_display_mode *mode)
{
    assert(dev == &drm);
    return mode;
}
static void drm_mode_probed_add(struct drm_connector *connector,
                                const struct drm_display_mode *mode)
{
    (void)connector;
    modes_added |= 1u << (mode - sdvo_tv_modes);
}
static bool psb_intel_sdvo_set_target_output(struct psb_intel_sdvo *sdvo, u16 outputs)
{
    return outputs == sdvo->attached_output;
}
#define min(a, b) ((a) < (b) ? (a) : (b))
#define BUILD_BUG_ON(condition) _Static_assert(!(condition), #condition)
#define psb_intel_sdvo_read_byte sdvo_read_byte
#define psb_intel_sdvo_write_cmd sdvo_write_cmd
#define psb_intel_sdvo_read_response sdvo_read_response
#define psb_intel_sdvo_exchange sdvo_exchange
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare" /* the kernel builds without it */
#include "sdvo-ddc.current.inc"
#pragma GCC diagnostic pop
#undef psb_intel_sdvo_read_byte
#undef psb_intel_sdvo_write_cmd
#undef psb_intel_sdvo_read_response
#undef psb_intel_sdvo_exchange

/* A command with ARGS arguments and an answer of 2 bytes: all on one hold, which every way out ends. */
static bool exchange(struct psb_intel_sdvo *sdvo, int args, u8 *answer)
{
    static const u8 data[8];
    const int command = tunnel_creek ? args : 0; /* the transfer that the opcode is in */
    bool ok;

    slept = 0;
    ok = sdvo_exchange(sdvo, SDVO_CMD_GET_ATTACHED_DISPLAYS, data, args, answer, 2, 30);
    assert(bus_seen.holds == 1 && !bus_seen.held);
    /* The wait comes after a command that went out, and only then. */
    assert(slept == (bus_seen.fail_at < 0 || bus_seen.fail_at > command ? 30 : 0));
    return ok;
}
static void exchanges(void)
{
    struct psb_intel_sdvo sdvo = {.base.base.dev = &drm, .i2c = &ports[5].adapter};
    u8 answer[2];

    for (int creek = 0; creek < 2; creek++) {
        for (int args = 0; args < 4; args++) {
            const int sent = creek ? args + 1 : 1;

            tunnel_creek = creek;
            /* The command, its status, two bytes. FAIL: which transfer is lost. */
            for (int fail = -1; fail < sent + 3; fail++) {
                memset(&bus_seen, 0, sizeof(bus_seen));
                bus_seen.status = SDVO_CMD_STATUS_SUCCESS;
                bus_seen.fail_at = fail;
                bus_seen.answer = -5;
                assert(exchange(&sdvo, args, answer) == (fail < 0));
                assert(bus_seen.transfers == (fail < 0 ? sent + 3 : fail + 1));
            }
            assert(answer[0] == SDVO_I2C_RETURN_0);
        }
        /* "Pending" is asked again, five times at most; another status is no success. */
        for (int pending = 0; pending < 8; pending++) {
            memset(&bus_seen, 0, sizeof(bus_seen));
            bus_seen.status = SDVO_CMD_STATUS_SUCCESS;
            bus_seen.fail_at = -1;
            bus_seen.pending = pending;
            assert(exchange(&sdvo, 0, answer) == (pending <= 5));
        }
        memset(&bus_seen, 0, sizeof(bus_seen));
        bus_seen.fail_at = -1;
        bus_seen.status = SDVO_CMD_STATUS_NOTSUPP;
        assert(!exchange(&sdvo, 0, answer));
        /* A command without an answer: its status is read all the same, and counts. */
        for (int refused = 0; refused < 2; refused++) {
            static const u8 data[2];

            memset(&bus_seen, 0, sizeof(bus_seen));
            bus_seen.fail_at = -1;
            bus_seen.status = refused ? SDVO_CMD_STATUS_NOTSUPP : SDVO_CMD_STATUS_SUCCESS;
            assert(sdvo_exchange(&sdvo, SDVO_CMD_SET_TARGET_OUTPUT, data, 2, NULL, 0, 0) ==
                   !refused);
            assert(bus_seen.transfers == (creek ? 3 : 1) + 1);
            assert(bus_seen.holds == 1 && !bus_seen.held);
        }
    }
    tunnel_creek = false;
}
/* The TV modes: one for each bit of the answer, whose three bytes are their registers' numbers. */
static void tv_modes(void)
{
    struct psb_intel_sdvo sdvo = {.base.base.dev = &drm, .i2c = &ports[5].adapter};
    struct psb_intel_sdvo_connector connector = {.base = {.base.dev = &drm, .encoder = &sdvo.base}};

    for (int refused = 0; refused < 2; refused++) {
        memset(&bus_seen, 0, sizeof(bus_seen));
        bus_seen.fail_at = -1;
        bus_seen.status = refused ? SDVO_CMD_STATUS_NOTSUPP : SDVO_CMD_STATUS_SUCCESS;
        modes_added = 0;
        psb_intel_sdvo_get_tv_modes(&connector.base.base);
        assert(
            modes_added ==
            (refused ? 0 : SDVO_I2C_RETURN_0 | SDVO_I2C_RETURN_1 << 8 | SDVO_I2C_RETURN_2 << 16));
        assert(bus_seen.holds == 1 && !bus_seen.held);
    }
}

static int monitor_reads;
static int port_xfer(struct i2c_adapter *adapter, struct i2c_msg *msgs, int count)
{
    /* On the hold that the bus switch went out on: a second one would be bus_seen.holds 2. */
    assert(adapter == &ports[5].adapter && bus_seen.held == 1 && bus_seen.holds == 1);
    assert(bus_seen.transfers && gate_users == 1 && msgs->addr == 0x50);
    monitor_reads++;
    return count;
}
static void ddc(void)
{
    static const struct i2c_algorithm port = {.master_xfer = port_xfer};
    struct psb_intel_sdvo sdvo = {.base.base.dev = &drm, .i2c = &ports[5].adapter, .ddc_bus = 4};
    struct i2c_msg read[2] = {{.addr = 0x50}, {.addr = 0x50, .flags = I2C_M_RD}};

    ports[5].adapter.algo = &port;
    sdvo.ddc.algo_data = &sdvo;
    for (int creek = 0; creek < 2; creek++) {
        tunnel_creek = creek;
        /* The switch's transfers: the argument apart on Tunnel Creek. FAIL: which one is lost. */
        for (int fail = -1; fail <= creek; fail++) {
            memset(&bus_seen, 0, sizeof(bus_seen));
            bus_seen.fail_at = fail;
            bus_seen.answer = -5;
            monitor_reads = 0;
            assert(psb_intel_sdvo_ddc_proxy_xfer(&sdvo.ddc, read, 2) == (fail < 0 ? 2 : -EIO));
            assert(monitor_reads == (fail < 0) && bus_seen.holds == 1);
            assert(!bus_seen.held && !gate_users);
        }
        /* A closed gate: the port may be gone, so not even its lock is touched. */
        memset(&bus_seen, 0, sizeof(bus_seen));
        gate = -ENODEV;
        sdvo.i2c = NULL;
        assert(psb_intel_sdvo_ddc_proxy_xfer(&sdvo.ddc, read, 2) == -ENODEV);
        assert(!bus_seen.holds && !bus_seen.transfers && !gate_users);
        gate = 0;
        sdvo.i2c = &ports[5].adapter;
    }
    tunnel_creek = false;
    ports[5].adapter.algo = NULL;
}

/* HW-TNC-015: a command with ARGS arguments, whose transfer number FAIL gives ANSWER. */
static int sends(int args, int fail, int answer)
{
    struct psb_intel_sdvo sdvo = {.base.base.dev = &drm, .i2c = &ports[5].adapter};
    u8 registers[12];
    struct i2c_msg msgs[12] = {0};
    int ret;

    for (int i = 0; i < 12; i++) {
        registers[i] = (u8)(0x40 + i);
        msgs[i].buf = &registers[i];
    }
    memset(&bus_seen, 0, sizeof(bus_seen));
    bus_seen.fail_at = fail;
    bus_seen.answer = answer;
    i2c_lock_bus(sdvo.i2c, I2C_LOCK_SEGMENT);
    ret = psb_intel_sdvo_send(&sdvo, msgs, args);
    i2c_unlock_bus(sdvo.i2c, I2C_LOCK_SEGMENT);
    assert(!bus_seen.held);
    return ret;
}
static void sending(void)
{
    for (int args = 0; args <= 8; args++) {
        tunnel_creek = false;
        assert(sends(args, -1, 0) == args + 3);
        assert(bus_seen.transfers == 1 && bus_seen.count[0] == args + 3);

        tunnel_creek = true;
        assert(sends(args, -1, 0) == args + 3 && bus_seen.transfers == args + 1);
        for (int i = 0; i <= args; i++)
            assert(bus_seen.first[i] == 0x40 + i && bus_seen.count[i] == (i < args ? 1 : 3));
        /* What fails ends the command: no opcode after a lost argument, and no success. */
        for (int fail = 0; fail <= args; fail++) {
            assert(sends(args, fail, -5) == -5 && bus_seen.transfers == fail + 1);
            assert(sends(args, fail, 0) == 0 && bus_seen.transfers == fail + 1);
        }
        assert(sends(args, args, 2) != args + 3);
    }
    tunnel_creek = false;
}

static void detects(struct drm_connector *connector, bool force, enum drm_connector_status now,
                    int reads)
{
    edid_reads = 0;
    connector->status = psb_intel_sdvo_detect_body(connector, force);
    assert(connector->status == now && edid_reads == reads);
}
static void detect_vga(struct drm_connector *connector)
{
    static const struct {
        u16 outputs;
        unsigned int wait;
    } devices[] = {{SDVO_OUTPUT_RGB0, 0},
                   {SDVO_OUTPUT_RGB0 | SDVO_OUTPUT_SVID0, 30},
                   {SDVO_OUTPUT_RGB0 | SDVO_OUTPUT_CVBS0, 30}};
    struct psb_intel_sdvo *sdvo = intel_attached_sdvo(connector);
    const u16 outputs = sdvo->caps.output_flags;

    monitor.input = 0;
    sensed = SDVO_OUTPUT_RGB0;
    connector->status = connector_status_unknown;
    detects(connector, false, connector_status_connected, 1);
    sensed = 0;
    detects(connector, true, connector_status_disconnected, 0);
    sensed = SDVO_OUTPUT_RGB0;
    detects(connector, false, connector_status_connected, 1);
#if LINUX_SERIES < 606
    detects(connector, false, connector_status_connected, 0);
#endif
    detects(connector, true, connector_status_connected, 1);
    sensed = 0;
    detects(connector, false, connector_status_disconnected, 0);
    sensed = SDVO_OUTPUT_RGB0;
    monitor.input = DRM_EDID_INPUT_DIGITAL;
    detects(connector, false, connector_status_disconnected, 1);

    /* A TV output needs time to sense its display, and only a device with one gets it. */
    sensed = 0;
    for (size_t i = 0; i < ARRAY_SIZE(devices); i++) {
        sdvo->caps.output_flags = devices[i].outputs;
        slept = 0;
        detects(connector, true, connector_status_disconnected, 0);
        assert(slept == devices[i].wait);
    }
    sdvo->caps.output_flags = outputs;
}
/* HW-TNC-013: the digital output. A display that stays sensed keeps what its EDID said, unread, in the
 * poll; one that gives no EDID is connected on Tunnel Creek, where "unknown" would hide it. */
static void detect_digital(struct drm_connector *connector)
{
    struct psb_intel_sdvo *sdvo = intel_attached_sdvo(connector);
    const u16 output = to_psb_intel_sdvo_connector(connector)->output_flag;

    sdvo->is_hdmi = true;
    sdvo->caps.output_flags = output;
    monitor.input = DRM_EDID_INPUT_DIGITAL;
    for (int chip = 0; chip < 2; chip++) {
        tunnel_creek = chip;
        no_edid = false;
        sensed = 0;
        detects(connector, true, connector_status_disconnected, 0);
        sensed = output;
        detects(connector, false, connector_status_connected, 1);
        assert(sdvo->has_hdmi_monitor && sdvo->has_hdmi_audio);
        detects(connector, false, connector_status_connected, 0);
        assert(sdvo->has_hdmi_monitor && sdvo->has_hdmi_audio);
        detects(connector, true, connector_status_connected, 1);
        /* Another output's display is not this one's. */
        sensed = SDVO_OUTPUT_RGB0;
        detects(connector, false, connector_status_disconnected, 0);
        sensed = output;
        detects(connector, false, connector_status_connected, 1);
        sensed = 0;
        detects(connector, false, connector_status_disconnected, 0);
        sensed = output;
        no_edid = true;
        detects(connector, false, chip ? connector_status_connected : connector_status_unknown, 1);
        assert(!sdvo->has_hdmi_monitor);
    }
    tunnel_creek = no_edid = false;
}

/* Init with step FAIL failing (-1: none). The other encoder's connector stays listed. */
static struct gma_encoder panel_encoder = {.type = INTEL_OUTPUT_LVDS};
static struct gma_connector panel;
static bool init(int fail)
{
    step = 0;
    fail_at = fail;
    drm.mode_config.connector_list.next = drm.mode_config.connector_list.prev =
        &drm.mode_config.connector_list;
    drm_connector_init(&drm, &panel.base, NULL, DRM_MODE_CONNECTOR_LVDS);
    panel.encoder = &panel_encoder;
    bool ok = psb_intel_sdvo_init(&drm, fail & 1 ? SDVOB : SDVOC);
    assert(drm.mode_config.connector_list.next == &panel.base.head);
    return ok;
}
static void assert_nothing_left(void)
{
    assert(panel.base.head.next == &drm.mode_config.connector_list);
    assert(gma_attached_encoder(&panel.base) == &panel_encoder);
    assert(!allocations && !adapters && !encoders);
}

/* HW-TNC-008: on Tunnel Creek port 5 in hardware, whatever pin the firmware's table names; elsewhere the
 * table's pin and speed, bit-banged. */
static void bus(void)
{
    struct psb_intel_sdvo sdvo = {0};

    for (int row = 0; row < 4; row++) {
        const bool table = row & 1;

        tunnel_creek = row & 2;
        psb.sdvo_mappings[0] = (struct sdvo_device_mapping){table, 2, 7};
        bit_banged = bus_speed = 0;
        psb_intel_sdvo_select_i2c_bus(&psb, &sdvo, SDVOB);
        assert(sdvo.i2c == &ports[table && !tunnel_creek ? 2 : 5].adapter);
        assert(bit_banged == !tunnel_creek && bus_speed == (tunnel_creek ? 0 : table ? 7 : 3));
    }
    tunnel_creek = false;
    memset(psb.sdvo_mappings, 0, sizeof(psb.sdvo_mappings));
}

int main(void)
{
    struct drm_connector *connector, *next;
    struct gma_encoder *encoder = NULL;
    int steps, connectors, vga, hdmi;

    for (int i = 0; i < GMBUS_NUM_PORTS; i++)
        ports[i].adapter.quirks = &limits;
    bus();
    sending();
    ddc();
    exchanges();
    tv_modes();
    /* No known output: a device that answers, and no connector to make. */
    device_outputs = SDVO_OUTPUT_YPRPB0;
    assert(!init(-1));
    assert_nothing_left();

    device_outputs = SDVO_OUTPUT_MASK;
    for (int creek = 1; creek >= 0; creek--) {
        connectors = vga = hdmi = 0;
        tunnel_creek = creek;
        assert(init(-1));
        steps = step;
        list_for_each_entry_safe(connector, next, &drm.mode_config.connector_list, head)
        {
            if (connector == &panel.base)
                continue;
            encoder = gma_attached_encoder(connector);
            assert(encoder->type == INTEL_OUTPUT_SDVO);
            if (connector->connector_type == DRM_MODE_CONNECTOR_VGA && !vga++)
                detect_vga(connector);
            if (connector->connector_type == DRM_MODE_CONNECTOR_HDMIA && !hdmi++) {
                assert(connector->polled == (creek ? 6 : 0));
                detect_digital(connector);
            }
            psb_intel_sdvo_destroy(connector);
            connectors++;
        }
        assert(connectors == 8 && encoders == 1 && adapters == 1);
        psb_intel_sdvo_enc_destroy(&encoder->base);
        assert_nothing_left();
    }

    /* 3 for the encoder and its adapter, 64 register reads, the capabilities, 8 connectors, 2 TV
     * formats, 4 picture properties, the target input and the clock range. */
    assert(steps == 3 + 64 + 1 + 8 + 2 + 4 + 2);
    for (int fail = 0; fail < steps; fail++) {
        assert(!init(fail) && step == fail + 1);
        assert_nothing_left();
    }
    puts("sdvo init PASS");
    return 0;
}
