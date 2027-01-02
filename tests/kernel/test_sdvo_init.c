// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes psb_intel_sdvo_init with its output setup from kernel/gma500: each of its
 * steps fails in turn, on a device with every output. A failed init leaves no connector that
 * names the freed encoder (psb_setup_outputs reads every connector's encoder), no allocation
 * and no DDC adapter, and keeps another encoder's connector; without the chip's GMBUS it makes
 * nothing. And its VGA detection: 6.1's poll reads no EDID of a monitor that is connected already;
 * from 6.6 on nothing polls VGA. And its HDMI
 * detection, polled on Tunnel Creek alone, and which GMBUS port the device is on. And how a
 * command's messages go out: on Tunnel Creek each argument alone. And that a command and its answer
 * have one hold of the bus, with the wait between them; a device with a TV output gets that wait
 * when it is asked for its displays, and its TV modes come from all three bytes of the answer. And
 * the DDC transfer: the bus switch and the
 * monitor's messages on one hold of the bus, behind the gate. And a commit on each of the device's
 * outputs, whatever was detected before or nothing at all: its check, mode set and DPMS name that
 * output alone. And the modes of a monitor and of a panel: whose they are and which one a panel
 * keeps, one copy at a time. */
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
#define DRM_DEBUG(...) ((void)0)
#define DRM_DEBUG_KMS(...) ((void)0)
#define DRM_MODE_FLAG_PHSYNC (1 << 0)
#define DRM_MODE_FLAG_PVSYNC (1 << 2)
#define DRM_MODE_FLAG_DBLSCAN (1 << 5)
enum { DRM_MODE_DPMS_ON, DRM_MODE_DPMS_STANDBY, DRM_MODE_DPMS_SUSPEND, DRM_MODE_DPMS_OFF };
enum drm_mode_status { MODE_OK, MODE_NO_DBLESCAN, MODE_CLOCK_HIGH, MODE_CLOCK_LOW, MODE_PANEL };
#define min(a, b) ((a) < (b) ? (a) : (b))
#define BUILD_BUG_ON(condition) _Static_assert(!(condition), #condition)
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
    char name[I2C_NAME_SIZE];
    bool added;
    const struct i2c_algorithm *algo;
    const int *quirks;
    struct {
        void *parent;
    } dev;
};
/* kernel/compat/poulsback_compat.h's: a word for the I2C core only. */
static void poulsback_i2c_class_ddc(struct i2c_adapter *adapter)
{
    (void)adapter;
}
struct drm_display_mode {
    int clock, hdisplay, hsync_start, hsync_end, htotal, vdisplay, vsync_start, vsync_end, vtotal;
    int crtc_hdisplay, crtc_hblank_start, crtc_hblank_end, crtc_hsync_start, crtc_hsync_end;
    int crtc_vdisplay, crtc_vblank_start, crtc_vblank_end, crtc_vsync_start, crtc_vsync_end;
    u32 flags, type;
    struct list_head head;
};
#define DRM_MODE_TYPE_PREFERRED (1 << 3)
#define DRM_MODE_TYPE_DRIVER (1 << 6)
typedef const struct drm_display_mode poulsback_checked_mode; /* the compat header's */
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
struct drm_crtc {
    int unused;
};
struct gma_crtc {
    struct drm_crtc base;
    int pipe;
};
struct drm_crtc_state {
    struct drm_display_mode mode, adjusted_mode;
};
struct drm_connector {
    struct drm_device *dev;
    struct drm_encoder *encoder;
    struct list_head head;
    struct list_head probed_modes;
    enum drm_connector_status status;
    int connector_type, polled;
    bool interlace_allowed, doublescan_allowed;
    struct {
        int subpixel_order;
    } display_info;
};
struct drm_connector_state {
    struct drm_connector *connector;
};
struct drm_encoder {
    struct drm_device *dev;
    struct drm_crtc *crtc;
    int encoder_type;
};
struct drm_encoder_funcs {
    void (*destroy)(struct drm_encoder *);
};
struct gma_encoder {
    struct drm_encoder base;
    int type, clone_mask, crtc_mask;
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
    struct sdvo_device_mapping sdvo_mappings[2];
    struct intel_gmbus *gmbus;
    struct drm_display_mode *sdvo_lvds_vbt_mode;
};
#define to_gma_crtc(c) container_of(c, struct gma_crtc, base)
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
static int warned;
#define drm_warn(dev, ...) ((void)(dev), warned++)
#include "sdvo-init.current.inc"
#undef drm_warn

/* The device as a check and a commit see it, from its commands. It works on one output at a time and
 * refuses to target none, or two. Each output timing makes it prefer an input timing of its own, a
 * step of the clock faster and with a stall. It sleeps until it is woken. */
static struct {
    int commands;
    u16 target, targets, mapped, active; /* outputs; TARGETS: every one it was told to target */
    u16 output_clock, input_clock;       /* 10 kHz */
    u8 encode, power;
    bool tv_format, scaled;
} converter;
static u32 port_word;
static bool psb_intel_sdvo_set_value(struct psb_intel_sdvo *sdvo, u8 cmd, const void *value,
                                     int len)
{
    struct psb_intel_sdvo_in_out_map map;
    const u8 *bytes = value;
    u16 word = 0;

    assert(sdvo && len > 0);
    memcpy(&word, value, len > 1 ? 2 : 1);
    converter.commands++;
    switch (cmd) {
    case SDVO_CMD_SET_TARGET_OUTPUT:
        converter.target = word;
        converter.targets |= word;
        return word && !(word & (word - 1));
    case SDVO_CMD_SET_IN_OUT_MAP:
        memcpy(&map, value, sizeof(map));
        assert(!map.in1);
        converter.mapped = map.in0;
        return true;
    case SDVO_CMD_SET_ACTIVE_OUTPUTS:
        converter.active = word;
        return true;
    case SDVO_CMD_SET_OUTPUT_TIMINGS_PART1:
        converter.output_clock = word;
        return true;
    case SDVO_CMD_SET_INPUT_TIMINGS_PART1:
        converter.input_clock = word;
        return true;
    case SDVO_CMD_CREATE_PREFERRED_INPUT_TIMING:
        converter.scaled =
            ((const struct psb_intel_sdvo_preferred_input_timing_args *)value)->scaled;
        return true;
    case SDVO_CMD_SET_TV_FORMAT:
        converter.tv_format = true;
        return true;
    case SDVO_CMD_SET_ENCODE:
        converter.encode = bytes[0];
        return true;
    case SDVO_CMD_SET_DISPLAY_POWER_STATE:
        converter.power = (u8)((converter.power & 0x0f) | bytes[0] << 4);
        return true;
    case SDVO_CMD_SET_ENCODER_POWER_STATE:
        converter.power = (u8)((converter.power & 0xf0) | bytes[0]);
        return true;
    case SDVO_CMD_SET_TARGET_INPUT:
    case SDVO_CMD_SET_OUTPUT_TIMINGS_PART2:
    case SDVO_CMD_SET_INPUT_TIMINGS_PART2:
    case SDVO_CMD_SET_COLORIMETRY:
    case SDVO_CMD_SET_CLOCK_RATE_MULT:
        return true;
    default:
        assert(!"a command that no check and no commit sends");
        return false;
    }
}
static bool psb_intel_sdvo_get_value(struct psb_intel_sdvo *sdvo, u8 cmd, void *value, int len)
{
    static const struct psb_intel_sdvo_dtd stall = {.part2.sdvo_flags = SDVO_NEED_TO_STALL};
    const u16 clock = (u16)(converter.output_clock + 1);

    assert(sdvo && len > 0);
    converter.commands++;
    memset(value, 0, (size_t)len);
    if (cmd == SDVO_CMD_GET_PREFERRED_INPUT_TIMING_PART1)
        memcpy(value, &clock, sizeof(clock));
    else if (cmd == SDVO_CMD_GET_PREFERRED_INPUT_TIMING_PART2)
        memcpy(value, &stall.part2, sizeof(stall.part2));
    else if (cmd == SDVO_CMD_GET_POWER_STATE)
        *(u8 *)value = converter.power;
    else
        assert(cmd == SDVO_CMD_GET_TRAINED_INPUTS);
    return true;
}
static void psb_intel_sdvo_write_sdvox(struct psb_intel_sdvo *sdvo, u32 val)
{
    (void)sdvo;
    port_word = val;
}
static bool psb_intel_sdvo_set_avi_infoframe(struct psb_intel_sdvo *sdvo)
{
    (void)sdvo;
    return false;
}
#define REG_READ(reg) ((void)(reg), port_word)
#define REG_READ_AUX(reg) REG_READ(reg)
#define IS_MRST(dev) ((void)(dev), false)
#define drm_warn(...) assert(!"the receiver does not wake")
static void gma_wait_for_vblank(struct drm_device *dev)
{
    assert(dev == &drm);
}
static void drm_mode_set_crtcinfo(struct drm_display_mode *mode, int flags)
{
    (void)flags;
    mode->crtc_hdisplay = mode->crtc_hblank_start = mode->hdisplay;
    mode->crtc_hsync_start = mode->hsync_start;
    mode->crtc_hsync_end = mode->hsync_end;
    mode->crtc_hblank_end = mode->htotal;
    mode->crtc_vdisplay = mode->crtc_vblank_start = mode->vdisplay;
    mode->crtc_vsync_start = mode->vsync_start;
    mode->crtc_vsync_end = mode->vsync_end;
    mode->crtc_vblank_end = mode->vtotal;
}
struct drm_connector_list_iter {
    struct drm_device *dev;
};
static int walks;
static void drm_connector_list_iter_begin(struct drm_device *dev,
                                          struct drm_connector_list_iter *iter)
{
    assert(!walks++);
    iter->dev = dev;
}
static void drm_connector_list_iter_end(struct drm_connector_list_iter *iter)
{
    assert(iter->dev == &drm && !--walks);
}
#define drm_for_each_connector_iter(connector, iter)                                               \
    list_for_each_entry(connector, &(iter)->dev->mode_config.connector_list, head)
#define psb_intel_sdvo_set_target_input commit_set_target_input
#include "sdvo-commit.current.inc"
#undef psb_intel_sdvo_set_target_input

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
    struct psb_intel_sdvo_connector connector = {.base = {.base.dev = &drm, .encoder = &sdvo.base},
                                                 .output_flag = SDVO_OUTPUT_SVID0};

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
        assert(converter.target == connector.output_flag);
    }
}

/* The modes of a monitor and a panel. The EDID's are two, the preferred one second; each copy lies in
 * a place of its own. */
static struct drm_display_mode copies[8], edid_modes[2];
static int copied, copies_most, listed, edid_modes_taken, edid_properties;
static const struct drm_display_mode *ended;
static void list_add_tail(struct list_head *entry, struct list_head *list)
{
    entry->next = list;
    entry->prev = list->prev;
    list->prev->next = entry;
    list->prev = entry;
}
static bool list_empty(const struct list_head *list)
{
    return list->next == list;
}
static struct drm_display_mode *copy_mode(struct drm_device *dev,
                                          const struct drm_display_mode *mode)
{
    assert(dev == &drm && copied < (int)ARRAY_SIZE(copies));
    if (copied == copies_most)
        return NULL;
    copies[copied] = *mode;
    return &copies[copied++];
}
static void end_mode(struct drm_device *dev, struct drm_display_mode *mode)
{
    assert(dev == &drm && !ended);
    ended = mode;
}
static void list_mode(struct drm_connector *connector, struct drm_display_mode *mode)
{
    list_add_tail(&mode->head, &connector->probed_modes);
    listed++;
}
static void add_edid_modes(struct drm_connector *connector)
{
    for (int i = 0; i < 2; i++)
        list_mode(connector, copy_mode(&drm, &edid_modes[i]));
    edid_modes_taken++;
}
static void drm_connector_update_edid_property(struct drm_connector *connector,
                                               const struct edid *edid)
{
    assert(connector->dev == &drm && edid->input == monitor.input);
    edid_properties++;
}
static void drm_add_edid_modes(struct drm_connector *connector, const struct edid *edid)
{
    assert(edid->input == monitor.input);
    add_edid_modes(connector);
}
/* The panel's EDID is on the encoder's own bus, not behind its DDC switch. */
static void psb_intel_ddc_get_modes(struct drm_connector *connector, struct i2c_adapter *adapter)
{
    assert(adapter == &ports[5].adapter);
    if (!no_edid)
        add_edid_modes(connector);
}
#define drm_mode_duplicate copy_mode
#define drm_mode_destroy end_mode
#define drm_mode_probed_add list_mode
#include "sdvo-modes.current.inc"
#undef drm_mode_duplicate
#undef drm_mode_destroy
#undef drm_mode_probed_add

static int modes_of(struct psb_intel_sdvo *sdvo, u16 output)
{
    struct psb_intel_sdvo_connector connector = {.base = {.base.dev = &drm, .encoder = &sdvo->base},
                                                 .output_flag = output};
    struct list_head *const list = &connector.base.base.probed_modes;

    list->next = list->prev = list;
    copied = listed = edid_modes_taken = edid_properties = edid_reads = 0;
    ended = NULL;
    assert(psb_intel_sdvo_get_modes_body(&connector.base.base) == !!listed && !allocations);
    return listed;
}
static void mode_lists(void)
{
    struct psb_intel_sdvo sdvo = {.base.base.dev = &drm, .i2c = &ports[5].adapter};
    struct drm_display_mode firmware = {.clock = 50000, .hdisplay = 1024, .vdisplay = 600};
    struct drm_display_mode former = {.clock = 1000};
    const struct drm_display_mode *panel_mode;

    edid_modes[0] = (struct drm_display_mode){.clock = 40000, .hdisplay = 800};
    edid_modes[1] = (struct drm_display_mode){
        .clock = 65000, .hdisplay = 1024, .type = DRM_MODE_TYPE_PREFERRED};
    copies_most = ARRAY_SIZE(copies);
    /* A monitor's EDID counts on an output of its own kind: the two kinds can share a DDC bus. */
    for (int digital = 0; digital < 2; digital++)
        for (int input = 0; input < 2; input++) {
            const bool fits = digital == input;

            monitor.input = input ? DRM_EDID_INPUT_DIGITAL : 0;
            assert(modes_of(&sdvo, digital ? SDVO_OUTPUT_TMDS0 : SDVO_OUTPUT_RGB0) == 2 * fits);
            assert(edid_reads == 1 && edid_modes_taken == fits && edid_properties == fits);
        }
    no_edid = true;
    assert(!modes_of(&sdvo, SDVO_OUTPUT_TMDS0) && edid_reads == 1 && !edid_properties);
    assert(!sdvo.sdvo_lvds_fixed_mode);

    /* A panel keeps a copy of the mode it prefers: its EDID's, or without one the video BIOS's. */
    for (int have = 0; have < 4; have++) { /* bit 0: an EDID, bit 1: the video BIOS's mode */
        no_edid = !(have & 1);
        psb.sdvo_lvds_vbt_mode = have & 2 ? &firmware : NULL;
        sdvo.sdvo_lvds_fixed_mode = NULL;
        assert(modes_of(&sdvo, SDVO_OUTPUT_LVDS0) == (have & 1 ? 2 : have == 2));
        panel_mode = sdvo.sdvo_lvds_fixed_mode;
        assert(!panel_mode == !have);
        if (!have)
            continue;
        /* a copy of its own, as the list goes */
        assert(copied == listed + 1 && panel_mode == &copies[listed]);
        assert(panel_mode->clock == (have & 1 ? 65000 : 50000));
        assert(panel_mode->type & DRM_MODE_TYPE_PREFERRED);
        assert(panel_mode->crtc_hdisplay == 1024);
    }
    /* Each probe makes the copy anew, and the one before ends then. It stays when there is no memory. */
    no_edid = false;
    for (copies_most = 2; copies_most <= 3; copies_most++) {
        sdvo.sdvo_lvds_fixed_mode = &former;
        assert(modes_of(&sdvo, SDVO_OUTPUT_LVDS0) == 2 && copied == copies_most);
        assert(sdvo.sdvo_lvds_fixed_mode == (copied == 3 ? &copies[2] : &former));
        assert(ended == (copied == 3 ? &former : NULL));
    }
    assert(!firmware.type);
    psb.sdvo_lvds_vbt_mode = &firmware;
    edid_modes[1].type = 0; /* an EDID that prefers none */
    sdvo.sdvo_lvds_fixed_mode = NULL;
    assert(modes_of(&sdvo, SDVO_OUTPUT_LVDS0) == 2 && !sdvo.sdvo_lvds_fixed_mode);
    psb.sdvo_lvds_vbt_mode = NULL;
    no_edid = false;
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
    const struct psb_intel_sdvo_connector *digital = to_psb_intel_sdvo_connector(connector);
    const u16 output = digital->output_flag;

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
        assert(digital->has_hdmi_monitor && digital->has_hdmi_audio);
        detects(connector, false, connector_status_connected, 0);
        assert(digital->has_hdmi_monitor && digital->has_hdmi_audio);
        detects(connector, true, connector_status_connected, 1);
        /* Another output's display is not this one's. */
        sensed = SDVO_OUTPUT_RGB0;
        detects(connector, false, connector_status_disconnected, 0);
        sensed = output;
        detects(connector, false, connector_status_connected, 1);
        sensed = 0;
        detects(connector, false, connector_status_disconnected, 0);
        assert(!digital->has_hdmi_monitor && !digital->has_hdmi_audio);
        sensed = output;
        no_edid = true;
        detects(connector, false, chip ? connector_status_connected : connector_status_unknown, 1);
        assert(!digital->has_hdmi_monitor && !digital->has_hdmi_audio);
    }
    tunnel_creek = no_edid = false;
}

/* Another encoder's output. */
static struct gma_encoder panel_encoder = {.type = INTEL_OUTPUT_LVDS};
static struct gma_connector panel;

static struct drm_display_mode mode(int clock, int hdisplay, int vdisplay)
{
    struct drm_display_mode m = {.clock = clock,
                                 .hdisplay = hdisplay,
                                 .hsync_start = hdisplay + 40,
                                 .hsync_end = hdisplay + 160,
                                 .htotal = hdisplay + 256,
                                 .vdisplay = vdisplay,
                                 .vsync_start = vdisplay + 1,
                                 .vsync_end = vdisplay + 5,
                                 .vtotal = vdisplay + 28};

    drm_mode_set_crtcinfo(&m, 0);
    return m;
}
/* The check of a state with MODE on CONNECTOR. Only a TV and a panel make it ask the device, and it
 * leaves the encoder as it was. */
static struct drm_crtc_state checks(struct drm_connector *connector, struct drm_display_mode m)
{
    const struct psb_intel_sdvo_connector *output = to_psb_intel_sdvo_connector(connector);
    struct drm_connector_state conn_state = {connector};
    struct drm_crtc_state state = {m, m};
    struct psb_intel_sdvo *sdvo = intel_attached_sdvo(connector), before;

    memset(&converter, 0, sizeof(converter));
    memcpy(&before, sdvo, sizeof(before));
    assert(!psb_intel_sdvo_atomic_check(&sdvo->base.base, &state, &conn_state));
    assert(!memcmp(&before, sdvo, sizeof(before)));
    if (IS_TV(output) || (IS_LVDS(output) && sdvo->sdvo_lvds_fixed_mode)) {
        assert(converter.targets == output->output_flag);
        assert(state.adjusted_mode.clock == (converter.output_clock + 1) * 10);
    } else
        assert(!converter.commands && !memcmp(&state.adjusted_mode, &m, sizeof(m)));
    return state;
}
/* A commit on CONNECTOR's output, with a check of another mode on it in between: every command names
 * that output, and what the device is told is what that output is and the committed mode. HDMI: a
 * digital output whose own detection found an HDMI monitor with sound. */
static void commits(struct drm_connector *connector, bool hdmi)
{
    const struct psb_intel_sdvo_connector *output = to_psb_intel_sdvo_connector(connector);
    struct psb_intel_sdvo *sdvo = intel_attached_sdvo(connector);
    const struct drm_display_mode *lvds = IS_LVDS(output) ? sdvo->sdvo_lvds_fixed_mode : NULL;
    const bool preferred = IS_TV(output) || lvds;
    struct drm_encoder *encoder = &sdvo->base.base;
    struct gma_crtc crtc = {.pipe = tunnel_creek};
    struct drm_crtc_state state = checks(connector, mode(40000, 800, 600));
    int clock = lvds ? lvds->clock / 10 : 4000;

    checks(connector, mode(65000, 1024, 768));
    memset(&converter, 0, sizeof(converter));
    port_word = 0;
    connector->encoder = encoder;
    encoder->crtc = &crtc.base;
    psb_intel_sdvo_mode_set(encoder, &state.mode, &state.adjusted_mode);
    psb_intel_sdvo_dpms(encoder, DRM_MODE_DPMS_ON);
    assert(converter.targets == output->output_flag);
    assert(converter.mapped == output->output_flag && converter.active == output->output_flag);
    assert(converter.output_clock == clock && converter.input_clock == clock + preferred);
    assert(converter.scaled == !!lvds);
    assert(converter.tv_format == !!IS_TV(output));
    assert(converter.encode == (hdmi ? SDVO_ENCODE_HDMI : SDVO_ENCODE_DVI));
    assert(converter.power == (tunnel_creek ? 0x11 : 0));
    assert(port_word & SDVO_ENABLE);
    if (!tunnel_creek) {
        assert(!(port_word & SDVO_STALL_SELECT) == !preferred);
        assert(!(port_word & SDVO_AUDIO_ENABLE) == !hdmi);
    }
    psb_intel_sdvo_dpms(encoder, DRM_MODE_DPMS_OFF);
    assert(!converter.active && !(port_word & SDVO_ENABLE));
    connector->encoder = NULL;
    encoder->crtc = NULL;
}
/* Every output of the device in a commit: before anything was detected, as for a connector that the
 * user forces on, then after a display was detected on each of them in turn, and on all at once; then
 * the same with a panel that has a mode of its own. A digital output keeps HDMI from its own
 * detection on, whatever is detected on another later. */
static void outputs(void)
{
    struct list_head *const list = &drm.mode_config.connector_list;
    struct drm_display_mode lvds = mode(50000, 1024, 600), big = mode(65000, 1024, 768);
    struct drm_connector *connector, *other;
    struct psb_intel_sdvo *sdvo = NULL;
    u16 hdmi = 0; /* the outputs with an HDMI monitor detected */

    monitor.input = DRM_EDID_INPUT_DIGITAL;
    for (int with_panel = 0; with_panel < 2; with_panel++) {
        list_for_each_entry(connector, list, head)
        {
            if (connector == &panel.base)
                continue;
            sdvo = intel_attached_sdvo(connector);
            sdvo->pixel_clock_max = 200000;
            sdvo->sdvo_lvds_fixed_mode = with_panel ? &lvds : NULL;
            /* The panel's size bounds its own modes only. */
            assert(psb_intel_sdvo_mode_valid(connector, &big) ==
                   (with_panel && IS_LVDS(to_psb_intel_sdvo_connector(connector)) ? MODE_PANEL
                                                                                  : MODE_OK));
            commits(connector, hdmi & to_psb_intel_sdvo_connector(connector)->output_flag);
        }
        list_for_each_entry(other, list, head)
        {
            if (other == &panel.base)
                continue;
            sensed = to_psb_intel_sdvo_connector(other)->output_flag;
            psb_intel_sdvo_detect_body(other, true);
            hdmi |= sensed & (SDVO_OUTPUT_TMDS0 | SDVO_OUTPUT_TMDS1);
            list_for_each_entry(connector, list, head)
            {
                if (connector != &panel.base)
                    commits(connector, hdmi & to_psb_intel_sdvo_connector(connector)->output_flag);
            }
        }
        sensed = SDVO_OUTPUT_MASK;
        list_for_each_entry(connector, list, head)
        {
            if (connector == &panel.base)
                continue;
            psb_intel_sdvo_detect_body(connector, true);
            commits(connector, hdmi & to_psb_intel_sdvo_connector(connector)->output_flag);
        }
    }
    sdvo->sdvo_lvds_fixed_mode = NULL;
}

/* Init with step FAIL failing (-1: none). The other encoder's connector stays listed. */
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
    mode_lists();
    /* Without the buses of the chip's setup there is no device to ask. */
    psb.gmbus = NULL;
    for (int creek = 0; creek < 2; creek++) {
        tunnel_creek = creek;
        assert(!init(-1) && warned == creek + 1);
        assert_nothing_left();
    }
    tunnel_creek = false;
    psb.gmbus = ports;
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
        outputs();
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
