// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Runs kernel/gma500/cdv_device.c, cdv_intel_crt.c and cdv_intel_hdmi.c, whole
 * files, through cdv_chip_ops and the outputs' DRM callbacks on models of the
 * registers, the message bus behind the PCI root and the graphics island's
 * port. The models follow Linux's gma500, not a recording of a board.
 * - An island that does not report power, or whose port is no port, is -EIO
 *   before the setup changes anything else. Without the port's enable bit, as a
 *   Q552's firmware leaves it, no request is sent. The setup leaves the hotplug
 *   sources off and acknowledged, and the panel's backlight active high.
 * - The decoder gets its first access only behind a closed port.
 * - The port straps, the VBT and a panel lit by the firmware decide the outputs.
 *   An output that cannot be made leaves nothing behind and the others in place.
 * - HDMI's null packets and InfoFrames go to every HDMI sink and to no DVI one.
 * - The port and the AVI InfoFrame name the same range of colours.
 * - VGA detection believes the second forced detect and puts the enables back.
 * - The backlight's level reaches the PWM in both duty modes, or waits for the
 *   panel's power.
 * - An event's work has run or is cancelled before the device goes.
 * - A board may sleep with the layout and the panel timings we know. The wake
 *   opens the clock gates before all else and writes back every word it saved,
 *   the panel's power control last and with the panel off. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define __packed __attribute__((packed))
#define PAGE_MASK (~4095UL)
#define U16_MAX 0xffffU
#define U32_MAX 0xffffffffU
#define EIO 5
#define ENODEV 19
#define EINVAL 22
#define ETIMEDOUT 110
#define GFP_KERNEL 0
#define SZ_1M 0x100000U
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUILD_BUG_ON(c) _Static_assert(!(c), #c)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define POULSBACK_ERRSITE(err) (err)
#define POULSBACK_REFUSE(err) (err)
#define drm_err(dev, ...) ((void)(dev))
#define drm_warn(dev, ...) ((void)(dev), (void)snprintf(NULL, 0, __VA_ARGS__))
#define drm_dbg_kms(dev, ...) ((void)(dev), (void)snprintf(NULL, 0, __VA_ARGS__))
#define drm_info(dev, ...) ((void)(dev), (void)snprintf(NULL, 0, __VA_ARGS__))
#define drm_info_once drm_info
#include "intel_bios.h"
#include "psb_intel_reg.h"
#include "psb_reg.h"

/* --- DRM and kernel types the bodies use ---------------------------------- */

struct mutex {
    bool held;
};
struct work_struct {
    void (*func)(struct work_struct *);
    bool pending;
};
struct pci_bus {
    int unused;
};
struct pci_dev {
    struct pci_bus *bus;
    u32 bar_bytes[4];
};
#define pci_resource_len(pci, bar) ((pci)->bar_bytes[bar])
struct drm_device {
    struct pci_dev *dev;
};
enum drm_mode_status {
    MODE_OK,
    MODE_NO_DBLESCAN,
    MODE_NO_INTERLACE,
    MODE_CLOCK_LOW,
    MODE_CLOCK_HIGH
};
#define DRM_MODE_FLAG_PHSYNC (1 << 0)
#define DRM_MODE_FLAG_PVSYNC (1 << 2)
#define DRM_MODE_FLAG_INTERLACE (1 << 4)
#define DRM_MODE_FLAG_DBLSCAN (1 << 5)
struct drm_display_mode {
    int clock;
    unsigned int flags;
};
enum { DRM_MODE_DPMS_ON, DRM_MODE_DPMS_OFF = 3 };
enum { DRM_MODE_ENCODER_DAC = 1, DRM_MODE_ENCODER_TMDS };
enum { DRM_MODE_CONNECTOR_VGA = 1, DRM_MODE_CONNECTOR_DVID = 3, DRM_MODE_CONNECTOR_LVDS = 7 };
#define DRM_CONNECTOR_POLL_HPD 1
enum drm_connector_status {
    connector_status_connected = 1,
    connector_status_disconnected,
    connector_status_unknown,
};
struct i2c_adapter {
    int unused;
};
struct gma_i2c_chan {
    struct i2c_adapter base;
    u32 reg;
};
struct drm_property;
struct drm_connector_state;
struct drm_crtc {
    int unused;
};
struct gma_crtc {
    struct drm_crtc base;
    int pipe;
};
struct drm_crtc_state {
    u32 encoder_mask;
};
struct drm_encoder {
    struct drm_device *dev;
    struct drm_crtc *crtc;
    const struct drm_encoder_helper_funcs *helper;
    int type;
    unsigned int index;
};
struct drm_connector {
    struct drm_device *dev;
    struct i2c_adapter *ddc;
    const struct drm_connector_funcs *funcs;
    const struct drm_connector_helper_funcs *helper;
    int type, polled;
    struct {
        bool rgb_quant_range_selectable;
    } display_info;
};
struct drm_encoder_helper_funcs {
    void (*dpms)(struct drm_encoder *, int);
    enum drm_mode_status (*mode_valid)(struct drm_encoder *, const struct drm_display_mode *);
    int (*atomic_check)(struct drm_encoder *, struct drm_crtc_state *,
                        struct drm_connector_state *);
    const void *prepare, *commit;
    void (*mode_set)(struct drm_encoder *, struct drm_display_mode *, struct drm_display_mode *);
};
struct drm_connector_funcs {
    enum drm_connector_status (*detect)(struct drm_connector *, bool);
    void (*destroy)(struct drm_connector *);
    const void *dpms, *fill_modes, *reset, *atomic_duplicate_state, *atomic_destroy_state;
};
struct drm_connector_helper_funcs {
    int (*get_modes)(struct drm_connector *);
    const void *best_encoder;
};
/* Shared code that only the pointers name here. */
static const int gma_encoder_prepare, gma_encoder_commit, drm_helper_connector_dpms,
    drm_helper_probe_single_connector_modes, gma_connector_reset, gma_connector_duplicate_state,
    gma_connector_destroy_state, gma_best_encoder, gma_encoder_funcs;
#define gma_encoder_prepare (&gma_encoder_prepare)
#define gma_encoder_commit (&gma_encoder_commit)
#define drm_helper_connector_dpms (&drm_helper_connector_dpms)
#define drm_helper_probe_single_connector_modes (&drm_helper_probe_single_connector_modes)
#define gma_connector_reset (&gma_connector_reset)
#define gma_connector_duplicate_state (&gma_connector_duplicate_state)
#define gma_connector_destroy_state (&gma_connector_destroy_state)
#define gma_best_encoder (&gma_best_encoder)
struct poulsback_gpu {
    int unused;
};
static const struct poulsback_gpu poulsback_sgx545;
struct poulsback_msvdx_platform {
    int unused;
};
static const struct poulsback_msvdx_platform poulsback_msvdx_cedarview;

#include "cedarview-types.current.inc" /* psb_ops and the structures it names */

struct drm_psb_private {
    struct drm_device dev;
    const struct psb_offset *regmap;
    struct work_struct hotplug_work;
    struct {
        void *vbt;
    } opregion;
    struct child_device_config *child_dev;
    int child_dev_num;
    bool lvds_enabled_in_vbt, use_msi;
    struct bdb_lvds_backlight *lvds_bl;
    int backlight_level;
    struct psb_intel_mode_device mode_dev;
    const struct psb_ops *ops;
    struct {
        struct cdv_state cdv;
    } regs;
    bool cdv_panel;
};
#define to_drm_psb_private(d) container_of(d, struct drm_psb_private, dev)
#define to_pci_dev(d) (d)
#define to_gma_encoder(e) container_of(e, struct gma_encoder, base)
#define to_gma_connector(c) container_of(c, struct gma_connector, base)
#define to_gma_i2c_chan(a) container_of(a, struct gma_i2c_chan, base)
#define to_gma_crtc(c) container_of(c, struct gma_crtc, base)
#define drm_encoder_mask(e) (1U << (e)->index)

static struct pci_bus bus;
static struct pci_dev pdev = {.bus = &bus};
static struct drm_psb_private card;

/* --- Registers ------------------------------------------------------------ */

static u32 regs[0x80000 / 4];
static unsigned int writes;
static u32 written[64]; /* the first writes' registers */
static u32 stuck;       /* a register that keeps its value */
#define reg(where) (regs[(where) / 4])

/* VGA's forced detect ends after some reads. The first of two gives the wrong
 * answer. The interrupt status bits go off on a 1. */
#define HOTPLUG_INT_BITS                                                                           \
    (CRT_HOTPLUG_INT_STATUS | TV_HOTPLUG_INT_STATUS | SDVOB_HOTPLUG_INT_STATUS |                   \
     SDVOC_HOTPLUG_INT_STATUS)
static bool vga_plugged, vga_stuck;
/* The InfoFrame unit: four buffers of 16 words, a count that each data write moves on. */
#define DIP_CTL 0x61170
#define DIP_DATA 0x61178
static u32 dip[4][16];
static u32 dip_rate[4]; /* latched with a buffer's first word */
static bool dip_stuck;
static int dip_busy; /* reads for which a buffer that was being sent stays so */
static u32 dip_port(u32 ctl)
{
    return ctl >> 29 & 3;
}
static unsigned int vga_detects, vga_reads;

static u32 reg_read(struct drm_device *dev, u32 where)
{
    assert(dev == &card.dev);
    if (where == DIP_CTL && (dip_stuck || (dip_busy && dip_busy--)))
        return reg(where) | 1U << 28;
    if (where == PORT_HOTPLUG_EN && reg(where) & CRT_HOTPLUG_FORCE_DETECT && !vga_stuck &&
        ++vga_reads % 4 == 0) {
        bool seen = vga_detects % 2 ? !vga_plugged : vga_plugged;

        reg(where) &= ~CRT_HOTPLUG_FORCE_DETECT;
        reg(PORT_HOTPLUG_STAT) &= ~CRT_HOTPLUG_MONITOR_MASK;
        reg(PORT_HOTPLUG_STAT) |=
            CRT_HOTPLUG_INT_STATUS | (seen ? CRT_HOTPLUG_MONITOR_COLOR : CRT_HOTPLUG_MONITOR_NONE);
    }
    return reg(where);
}
static void reg_write(struct drm_device *dev, u32 where, u32 value)
{
    assert(dev == &card.dev);
    if (writes < ARRAY_SIZE(written))
        written[writes] = where;
    writes++;
    if (where == stuck)
        return;
    if (reg(PP_STATUS) & PP_ON &&
        (where == LVDSPP_ON || where == LVDSPP_OFF || where == PP_DIVISOR))
        return;
    if (where == DIP_CTL) {
        /* The port's field changes only while the unit is off, before and after the write. */
        assert(dip_port(reg(where)) == dip_port(value) || !((reg(where) | value) >> 31));
        assert(!(value >> 31) || reg(dip_port(value) == 1 ? SDVOB : SDVOC) & HDMIB_PORT_EN);
    }
    if (where == DIP_DATA) {
        const u32 ctl = reg(DIP_CTL), buffer = ctl >> 19 & 3;

        assert(ctl >> 31 && !(ctl >> (21 + buffer) & 1) && !dip_busy && !dip_stuck);
        dip[buffer][ctl & 15] = value;
        if (!(ctl & 15))
            dip_rate[buffer] = ctl >> 16 & 3;
        reg(DIP_CTL) = (ctl & ~15U) | ((ctl + 1) & 15);
        return;
    }
    /* A port goes off only after its InfoFrames. */
    if ((where == SDVOB || where == SDVOC) && !(value & HDMIB_PORT_EN))
        assert(!(reg(where) & HDMIB_PORT_EN && reg(DIP_CTL) >> 31 &&
                 dip_port(reg(DIP_CTL)) == (where == SDVOB ? 1 : 2)));
    if (where == PORT_HOTPLUG_STAT) {
        reg(where) &= ~(value & HOTPLUG_INT_BITS);
        return;
    }
    if (where == PORT_HOTPLUG_EN && value & CRT_HOTPLUG_FORCE_DETECT)
        vga_detects++;
    reg(where) = value;
}
#define REG_READ(where) reg_read(dev, (where))
#define REG_WRITE(where, value) reg_write(dev, (where), (value))
#define REGISTER_READ reg_read
#define outb(value, port) ((void)(value), (void)(port))
#define inb(port) ((void)(port), (u8)0)
#define udelay(us) ((void)(us))
#define usleep_range(min, max) ((void)(min), (void)(max))
#define gma_wait_for_vblank(dev) ((void)(dev))

/* iopoll.h's: it reads once more at the end of its time. */
static unsigned long polled_us;
#define read_poll_timeout(op, val, cond, sleep_us, timeout_us, before, ...)                        \
    ({                                                                                             \
        unsigned long left_ = (timeout_us);                                                        \
        while ((val) = op(__VA_ARGS__), !(cond) && left_) {                                        \
            left_ -= (sleep_us);                                                                   \
            polled_us += (sleep_us);                                                               \
        }                                                                                          \
        (cond) ? 0 : -ETIMEDOUT;                                                                   \
    })

/* The PCI root's message bus: D4 holds the data, a write of D0 runs the
 * command {opcode, port, register}. And the display's own backlight byte. */
static u32 message_data, messages[256][256];
static u8 lbpc_byte;
static int root_references;
static struct pci_dev bridge;
#define pci_domain_nr(b) ((void)(b), 0)
static struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int number,
                                                   unsigned int devfn)
{
    assert(!domain && !number && !devfn);
    root_references++;
    return &bridge;
}
static void pci_dev_put(struct pci_dev *dev)
{
    assert(dev == &bridge && root_references-- > 0);
}
static void pci_write_config_dword(struct pci_dev *dev, int where, u32 value)
{
    u32 *message = &messages[value >> 16 & 0xff][value >> 8 & 0xff];

    assert(dev == &bridge && root_references && (where == 0xd0 || where == 0xd4));
    if (where == 0xd4)
        message_data = value;
    else if (value >> 24 == 0x10)
        message_data = *message;
    else if (value >> 24 == 0x11 && (value & 0xf0) == 0xf0) /* every byte */
        *message = message_data;
    else
        assert(!"a message with another opcode");
}
static void pci_read_config_dword(struct pci_dev *dev, int where, u32 *value)
{
    assert(dev == &bridge && root_references && where == 0xd4);
    *value = message_data;
}
static void pci_read_config_byte(struct pci_dev *dev, int where, u8 *value)
{
    assert(dev == &pdev && where == 0xf4);
    *value = lbpc_byte;
}
static void pci_write_config_byte(struct pci_dev *dev, int where, u8 value)
{
    assert(dev == &pdev && where == 0xf4);
    lbpc_byte = value;
}

/* The islands' port: the status follows the command after some reads. */
#define ISLAND_PORT 0x400
static u32 island_command, island_status;
static int island_delay; /* reads until the status follows; negative: never */
static u32 inl(u32 port)
{
    assert(port == ISLAND_PORT + PSB_APM_CMD || port == ISLAND_PORT + PSB_APM_STS);
    if (port == ISLAND_PORT + PSB_APM_CMD)
        return island_command;
    if ((island_command & PSB_PWRGT_GFX_MASK) == 2 && island_delay >= 0 && !island_delay--)
        island_status &= ~PSB_PWRGT_GFX_MASK;
    return island_status;
}
static void outl(u32 value, u32 port)
{
    assert(port == ISLAND_PORT + PSB_APM_CMD);
    island_command = value;
}

/* --- The rest of the kernel and the driver -------------------------------- */

/* A build step fails when fail_step reaches it. */
static int fail_step, live_allocations;
static bool step_fails(void)
{
    return fail_step && !--fail_step;
}
static void *zalloc(size_t size)
{
    if (step_fails())
        return NULL;
    live_allocations++;
    return calloc(1, size);
}
static void kfree(const void *p)
{
    live_allocations -= !!p;
    free((void *)p);
}
#define kzalloc_obj(object) zalloc(sizeof(object))
/* The device's own memory: freed with the device. */
static void *managed[2];
static void *drmm_kzalloc(struct drm_device *dev, size_t size, int flags)
{
    void **slot = managed[0] ? &managed[1] : &managed[0];

    assert(dev == &card.dev && !flags && !*slot);
    return *slot = zalloc(size);
}
static struct gma_i2c_chan *gma_i2c_create(struct drm_device *dev, u32 where, const char *name)
{
    struct gma_i2c_chan *chan = zalloc(sizeof(*chan));

    assert(dev == &card.dev && name);
    if (chan)
        chan->reg = where;
    return chan;
}
static void gma_i2c_destroy(struct gma_i2c_chan *chan)
{
    kfree(chan);
}

static struct drm_connector *connectors[4];
static unsigned int connector_count, encoder_count;
static int drm_connector_init_with_ddc(struct drm_device *dev, struct drm_connector *connector,
                                       const struct drm_connector_funcs *funcs, int type,
                                       struct i2c_adapter *ddc)
{
    if (step_fails())
        return -EINVAL;
    *connector = (struct drm_connector){.dev = dev, .ddc = ddc, .funcs = funcs, .type = type};
    connectors[connector_count++] = connector;
    return 0;
}
static void drm_connector_cleanup(struct drm_connector *connector)
{
    unsigned int i = 0;

    while (connectors[i] != connector)
        assert(++i < connector_count);
    connectors[i] = connectors[--connector_count];
}
static int drm_encoder_init(struct drm_device *dev, struct drm_encoder *encoder, const int *funcs,
                            int type, const char *name)
{
    assert(funcs == &gma_encoder_funcs && !name);
    if (step_fails())
        return -EINVAL;
    encoder->dev = dev;
    encoder->type = type;
    encoder->index = encoder_count++;
    return 0;
}
static void gma_connector_attach_encoder(struct gma_connector *connector,
                                         struct gma_encoder *encoder)
{
    connector->encoder = encoder;
}
#define gma_attached_encoder(c) (to_gma_connector(c)->encoder)
#define drm_encoder_helper_add(e, funcs) ((void)((e)->helper = (funcs)))
#define drm_connector_helper_add(c, funcs) ((void)((c)->helper = (funcs)))

/* The panel's own init (test_lvds_init.c). */
static struct gma_connector lvds_panel;
static void psb_intel_lvds_init(struct drm_device *dev, struct psb_intel_mode_device *mode_dev)
{
    assert(mode_dev == &card.mode_dev);
    lvds_panel.base = (struct drm_connector){.dev = dev, .type = DRM_MODE_CONNECTOR_LVDS};
    connectors[connector_count++] = &lvds_panel.base;
}

/* The display's power, and what answers on a connector's DDC bus. */
#define DRM_EDID_INPUT_DIGITAL (1 << 7)
struct edid {
    u8 input;
    bool audio, hdmi;
};
static bool power_refused;
static int power_references;
static const struct edid *sink;
static int gma_display_get(struct drm_device *dev)
{
    assert(dev == &card.dev);
    if (power_refused)
        return -EIO;
    power_references++;
    return 0;
}
static void gma_display_put(struct drm_device *dev)
{
    assert(dev == &card.dev && power_references-- > 0);
}
static struct edid *drm_get_edid(struct drm_connector *connector, struct i2c_adapter *ddc)
{
    struct edid *edid;

    assert(power_references && ddc && ddc == connector->ddc);
    if (!sink)
        return NULL;
    edid = zalloc(sizeof(*edid));
    *edid = *sink;
    return edid;
}
#define drm_detect_monitor_audio(edid) ((edid)->audio)
#define drm_detect_hdmi_monitor(edid) ((edid)->hdmi)

/* InfoFrames: packed as a header of their own bytes, then bytes that count up, but AVI's with the
 * range in its place. */
#define HDMI_INFOFRAME_SIZE(type) (4 + HDMI_##type##_INFOFRAME_SIZE)
#define HDMI_AVI_INFOFRAME_SIZE 13
#define HDMI_SPD_INFOFRAME_SIZE 25
enum { HDMI_SPD_SDI_PC = 9 };
enum hdmi_quantization_range {
    HDMI_QUANTIZATION_RANGE_DEFAULT,
    HDMI_QUANTIZATION_RANGE_LIMITED,
    HDMI_QUANTIZATION_RANGE_FULL
};
struct hdmi_avi_infoframe {
    int type, range, clock;
};
struct hdmi_spd_infoframe {
    int type, sdi;
};
union hdmi_infoframe {
    int type;
    struct hdmi_avi_infoframe avi;
    struct hdmi_spd_infoframe spd;
};
static bool avi_fails;
static struct drm_connector *framed;
static int drm_hdmi_avi_infoframe_from_display_mode(struct hdmi_avi_infoframe *frame,
                                                    const struct drm_connector *connector,
                                                    const struct drm_display_mode *mode)
{
    assert(connector == framed);
    *frame = (struct hdmi_avi_infoframe){.type = 0x82, .clock = mode->clock};
    return avi_fails ? -EINVAL : 0;
}
/* Television modes but 640x480 have the limited range. */
static enum hdmi_quantization_range drm_default_rgb_quant_range(const struct drm_display_mode *mode)
{
    return mode->clock == 74250 || mode->clock == 148500 ? HDMI_QUANTIZATION_RANGE_LIMITED
                                                         : HDMI_QUANTIZATION_RANGE_FULL;
}
/* As DRM's: a range that is not the mode's own is named only to a sink that lets us choose. */
static void drm_hdmi_avi_infoframe_quant_range(struct hdmi_avi_infoframe *frame,
                                               const struct drm_connector *connector,
                                               const struct drm_display_mode *mode,
                                               enum hdmi_quantization_range range)
{
    assert(connector == framed && frame->type == 0x82 && frame->clock == mode->clock);
    frame->range = connector->display_info.rgb_quant_range_selectable ||
                           range == drm_default_rgb_quant_range(mode)
                       ? range
                       : HDMI_QUANTIZATION_RANGE_DEFAULT;
}
static int hdmi_spd_infoframe_init(struct hdmi_spd_infoframe *frame, const char *vendor,
                                   const char *product)
{
    assert(strlen(vendor) <= 8 && strlen(product) <= 16);
    *frame = (struct hdmi_spd_infoframe){.type = 0x83};
    return 0;
}
static ssize_t hdmi_infoframe_pack(union hdmi_infoframe *frame, void *buffer, size_t size)
{
    const bool avi = frame->type == 0x82;
    const size_t length = avi ? HDMI_INFOFRAME_SIZE(AVI) : HDMI_INFOFRAME_SIZE(SPD);
    u8 *bytes = buffer;

    assert(length <= size && (avi || frame->spd.sdi == HDMI_SPD_SDI_PC));
    for (size_t i = 0; i < length; i++)
        bytes[i] = (u8)(i ? i : (size_t)frame->type);
    if (avi)
        bytes[6] = (u8)(frame->avi.range << 2);
    return (ssize_t)length;
}
static int psb_intel_ddc_get_modes(struct drm_connector *connector, struct i2c_adapter *ddc)
{
    assert(power_references && ddc && ddc == connector->ddc);
    return 3;
}

static void mutex_lock(struct mutex *lock)
{
    assert(!lock->held);
    lock->held = true;
}
static void mutex_unlock(struct mutex *lock)
{
    assert(lock->held);
    lock->held = false;
}

static unsigned int output_polls;
#define INIT_WORK(work, function) ((void)((work)->func = (function)))
static void schedule_work(struct work_struct *work)
{
    assert(work->func);
    work->pending = true;
}
static void flush_work(struct work_struct *work)
{
    if (work->pending) {
        work->pending = false;
        work->func(work);
    }
}
static void cancel_work_sync(struct work_struct *work)
{
    work->pending = false;
}
static void drm_helper_hpd_irq_event(struct drm_device *dev)
{
    assert(dev == &card.dev);
    output_polls++;
}

static struct bdb_lvds_backlight panel_backlight;
static void psb_intel_opregion_init(struct drm_device *dev)
{
    assert(dev == &card.dev);
}
int psb_intel_init_bios(struct drm_device *dev)
{
    assert(dev == &card.dev);
    panel_backlight.pol = 1;
    card.lvds_bl = &panel_backlight;
    return 0;
}
/* The shared parts of a sleep, whose own fixtures run them. */
static int blank_ret;
static unsigned int blanks;
/* A panel still on ignores its delays; it goes off once its target is. */
static int panel_wait_ret;
int psb_intel_lvds_wait_power(struct drm_device *dev, bool on)
{
    assert(dev == &card.dev && card.cdv_panel && !on);
    assert(!(reg(PP_CONTROL) & POWER_TARGET_ON));
    if (!panel_wait_ret)
        reg(PP_STATUS) &= ~PP_ON;
    return panel_wait_ret;
}
static bool loading_image;
int psb_sleep_blank(struct drm_device *dev)
{
    assert(dev == &card.dev);
    blanks++;
    return blank_ret;
}
bool gma_loading_image(void)
{
    return loading_image;
}
int gmch_sleep_config(struct drm_device *dev, bool resume, bool *unknown)
{
    assert(dev == &card.dev);
    *unknown = resume;
    return resume ? -EIO : 0;
}
int gmch_sleep_gtt_wake(struct drm_device *dev, u32 root, bool *unknown)
{
    (void)dev, (void)root, (void)unknown;
    return 0;
}
static bool clocks_gated = true;
static unsigned int core_resets, core_bases;
static void poulsback_sgx_clocks(struct drm_device *dev, bool restore)
{
    assert(dev == &card.dev && !restore);
    clocks_gated = false;
}
static void poulsback_sgx_reset(struct drm_device *dev)
{
    assert(dev == &card.dev && !clocks_gated);
    core_resets++;
}
static void poulsback_sgx_bases(struct drm_device *dev)
{
    assert(dev == &card.dev && core_resets == core_bases + 1);
    core_bases++;
}

#pragma GCC diagnostic ignored "-Wunused-parameter" /* the DRM callbacks' */
#include "cedarview.current.inc"
const struct drm_crtc_helper_funcs {
    int unused;
} cdv_intel_helper_funcs;
const struct gma_clock_funcs {
    int unused;
} cdv_clock_funcs;
struct drm_display_mode *cdv_lit_panel_mode(struct drm_device *dev, struct drm_crtc *crtc)
{
    (void)dev;
    (void)crtc;
    return NULL;
}
static unsigned int panel_reports;
void cdv_lit_panel_report(struct drm_device *dev)
{
    assert(dev == &card.dev && !writes); /* what the firmware left */
    panel_reports++;
}
void cdv_update_wm(struct drm_device *dev, struct drm_crtc *crtc)
{
}

/* --- The cases ------------------------------------------------------------ */

static void reset(void)
{
    memset(&card, 0, sizeof(card));
    memset(regs, 0, sizeof(regs));
    memset(messages, 0, sizeof(messages));
    card.dev.dev = &pdev;
    memset(pdev.bar_bytes, 0, sizeof(pdev.bar_bytes));
    pdev.bar_bytes[PSB_MMIO_RESOURCE] = SZ_1M;
    messages[PSB_PUNIT_PORT][PSB_APMBA] = PSB_IO_BASE_EN | ISLAND_PORT;
    island_command = 0xf0f0f0f3;
    island_status = 0x33;
    island_delay = 0;
    writes = 0;
    polled_us = 0;
    vga_detects = vga_reads = 0;
    vga_plugged = vga_stuck = false;
    memset(dip, 0xff, sizeof(dip));
    memset(dip_rate, 0xff, sizeof(dip_rate));
    dip_stuck = false;
    dip_busy = 0;
}

static void chip_setup(void)
{
    static const struct {
        u32 port;
        int delay, ret;
    } islands[] = {
        {PSB_IO_BASE_EN | ISLAND_PORT, 0, 0},
        {PSB_IO_BASE_EN | ISLAND_PORT, 9000, 0},
        {PSB_IO_BASE_EN | ISLAND_PORT, -1, -EIO},
        {PSB_IO_BASE_EN | ISLAND_PORT, 11000, -EIO},
        {PSB_IO_BASE_EN, 0, -EIO},
        {U32_MAX, 0, -EIO},
        {0, 0, 0},
        {ISLAND_PORT, 0, 0},
    };

    for (size_t i = 0; i < sizeof(islands) / sizeof(islands[0]); i++) {
        reset();
        messages[PSB_PUNIT_PORT][PSB_APMBA] = islands[i].port;
        island_delay = islands[i].delay;
        reg(PORT_HOTPLUG_EN) = CRT_HOTPLUG_INT_EN;
        reg(PORT_HOTPLUG_STAT) = CRT_HOTPLUG_INT_STATUS;
        assert(cdv_chip_ops.chip_setup(&card.dev) == islands[i].ret);
        assert(polled_us <= 100000 && !root_references);
        if (islands[i].ret) {
            assert(!writes && !card.regmap && !card.hotplug_work.func && !card.lvds_bl);
            continue;
        }
        /* The other islands' bits stay, and all of them without the port. */
        if (islands[i].port & PSB_IO_BASE_EN)
            assert(!(island_status & PSB_PWRGT_GFX_MASK) && island_command == 0xf0f0f0f2);
        else
            assert(island_command == 0xf0f0f0f3);
        assert(!reg(PORT_HOTPLUG_EN) && !reg(PORT_HOTPLUG_STAT));
        assert(card.regmap[1].conf == PIPEBCONF && card.use_msi && !panel_backlight.pol);
    }
}

/* Only a closed port lets the decoder's first access through. No island is switched, and
 * the way down asks nothing. */
static void decoder_island(void)
{
    static const struct {
        u32 port;
        int ret;
    } ports[] = {
        {0, 0},
        {ISLAND_PORT, 0},
        {~PSB_IO_BASE_EN, 0},
        {PSB_IO_BASE_EN, -ENODEV},
        {PSB_IO_BASE_EN | ISLAND_PORT, -ENODEV},
        {U32_MAX, -ENODEV},
    };

    assert(cdv_chip_ops.msvdx == &poulsback_msvdx_cedarview);
    for (size_t i = 0; i < ARRAY_SIZE(ports); i++) {
        reset();
        messages[PSB_PUNIT_PORT][PSB_APMBA] = ports[i].port;
        assert(cdv_chip_ops.msvdx_power(&card.dev, true) == ports[i].ret);
        message_data = ~ports[i].port; /* a message would replace it */
        assert(!cdv_chip_ops.msvdx_power(&card.dev, false) && message_data == ~ports[i].port);
        assert(!writes && !root_references && messages[PSB_PUNIT_PORT][PSB_APMBA] == ports[i].port);
        assert(island_command == 0xf0f0f0f3 && island_status == 0x33);
    }
}

/* From the chip's setup to its teardown. */
static void hotplug_life(void)
{
    struct drm_device *dev = &card.dev;

    reset();
    assert(!cdv_chip_ops.chip_setup(dev));
    /* The chip has an overlay plane; its setup writes nothing to it (test_overlay_plane.c). */
    assert(cdv_chip_ops.overlay == POULSBACK_OVERLAY_CEDARVIEW);
    cdv_chip_ops.init_pm(dev);
    assert(!clocks_gated);
    cdv_chip_ops.errata(dev);
    assert(messages[3][0x30] == 0x08027108 && !root_references);

    reg(PORT_HOTPLUG_EN) = TV_HOTPLUG_INT_EN;
    cdv_chip_ops.hotplug_enable(dev, true);
    assert(reg(PORT_HOTPLUG_EN) == (TV_HOTPLUG_INT_EN | CRT_HOTPLUG_INT_EN | HDMIB_HOTPLUG_INT_EN |
                                    HDMIC_HOTPLUG_INT_EN | HDMID_HOTPLUG_INT_EN));

    /* The interrupt acknowledges what came; the work reads the outputs. */
    reg(PORT_HOTPLUG_STAT) = CRT_HOTPLUG_INT_STATUS | SDVOB_HOTPLUG_INT_STATUS;
    output_polls = 0;
    assert(cdv_chip_ops.hotplug(dev) == 1);
    assert(!reg(PORT_HOTPLUG_STAT) && card.hotplug_work.pending && !output_polls);
    cdv_chip_ops.hotplug_flush(dev);
    assert(output_polls == 1);

    /* One more before the sources go off: it never runs. */
    assert(cdv_chip_ops.hotplug(dev) == 1);
    reg(PORT_HOTPLUG_STAT) = SDVOC_HOTPLUG_INT_STATUS;
    cdv_chip_ops.hotplug_enable(dev, false);
    assert(!reg(PORT_HOTPLUG_EN) && !reg(PORT_HOTPLUG_STAT));
    cdv_chip_ops.chip_teardown(dev);
    assert(!card.hotplug_work.pending && output_polls == 1);
}

static struct drm_connector *output(int type, u32 ddc)
{
    for (unsigned int i = 0; i < connector_count; i++)
        if (connectors[i]->type == type &&
            (!ddc || to_gma_i2c_chan(connectors[i]->ddc)->reg == ddc))
            return connectors[i];
    return NULL;
}
static void outputs_destroy(void)
{
    while (connector_count) {
        struct drm_connector *connector = connectors[0];
        struct gma_encoder *encoder = gma_attached_encoder(connector);

        if (connector == &lvds_panel.base)
            drm_connector_cleanup(connector);
        else
            connector->funcs->destroy(connector);
        kfree(encoder);
    }
    for (int i = 0; i < 2; i++) {
        kfree(managed[i]);
        managed[i] = NULL;
    }
    encoder_count = 0;
    assert(!live_allocations);
}

static void outputs_exist(void)
{
    /* The VBT's child devices: none, a panel with its table's offset, one
     * without, and a CRT. */
    static struct child_device_config children[4] = {
        [1] = {.device_type = DEVICE_TYPE_INT_LFP, .addin_offset = 0x100},
        [2] = {.device_type = DEVICE_TYPE_LFP},
        [3] = {.device_type = DEVICE_TYPE_CRT, .addin_offset = 0x100},
    };
    static int vbt;
    static const struct {
        bool enabled, opregion;
        int child;
        bool panel, lit;
    } vbts[] = {
        {false, false, 1, false, false},
        {true, false, 0, true, false},
        {true, false, 1, true, false},
        {true, false, 2, false, false},
        {true, true, 2, true, false},
        {true, true, 3, false, false},
        /* Lit by the firmware: no VBT, one that says no, one that names another. */
        {false, false, 0, true, true},
        {false, false, 1, true, true},
        {true, true, 3, true, true},
    };

    for (size_t i = 0; i < sizeof(vbts) / sizeof(vbts[0]); i++) {
        bool b = i & 1, c = i & 2;

        reset();
        card.lvds_enabled_in_vbt = vbts[i].enabled;
        card.opregion.vbt = vbts[i].opregion ? &vbt : NULL;
        card.child_dev = &children[vbts[i].child];
        card.child_dev_num = !!vbts[i].child;
        reg(LVDS) = vbts[i].lit ? LVDS_PORT_EN : 0;
        reg(DSPCLK_GATE_D) = 0x10040000; /* two bits of the firmware's own */
        panel_reports = 0;
        reg(SDVOB) = b ? SDVO_DETECTED : 0;
        reg(SDVOC) = c ? SDVO_DETECTED : 0;
        assert(!cdv_chip_ops.output_init(&card.dev));
        assert(connector_count == 1U + vbts[i].panel + b + c);
        assert(output(DRM_MODE_CONNECTOR_VGA, GPIOA));
        assert(!!output(DRM_MODE_CONNECTOR_LVDS, 0) == vbts[i].panel);
        assert(panel_reports == vbts[i].lit && reg(DSPCLK_GATE_D) == 0x53042840);
        assert(!!output(DRM_MODE_CONNECTOR_DVID, GPIOE) == b);
        assert(!!output(DRM_MODE_CONNECTOR_DVID, GPIOD) == c);
        if (b)
            assert(gma_attached_encoder(output(DRM_MODE_CONNECTOR_DVID, GPIOE))->ddi_select ==
                   DDI0_SELECT);
        if (c)
            assert(gma_attached_encoder(output(DRM_MODE_CONNECTOR_DVID, GPIOD))->ddi_select ==
                   DDI1_SELECT);
        outputs_destroy();
    }

    /* Five steps make VGA, six the port: each failure costs its own output. */
    for (int step = 1; step <= 12; step++) {
        reset();
        reg(SDVOB) = SDVO_DETECTED;
        fail_step = step;
        assert(!cdv_chip_ops.output_init(&card.dev));
        assert(!!output(DRM_MODE_CONNECTOR_VGA, GPIOA) == (step > 5));
        assert(!!output(DRM_MODE_CONNECTOR_DVID, GPIOE) == (step <= 5 || step > 11));
        fail_step = 0;
        outputs_destroy();
    }
}

static void detection(void)
{
    static const struct edid hdmi = {DRM_EDID_INPUT_DIGITAL, true, true},
                             dvi = {DRM_EDID_INPUT_DIGITAL, false, false}, analog = {0, true, true};
    const u32 enabled = CRT_HOTPLUG_INT_EN | HDMIB_HOTPLUG_INT_EN;
    struct drm_connector *vga, *port;
    const struct cdv_hdmi *sound;
    struct drm_crtc_state state;
    struct drm_encoder *encoder;

    reset();
    reg(SDVOC) = SDVO_DETECTED;
    assert(!cdv_chip_ops.output_init(&card.dev));
    vga = output(DRM_MODE_CONNECTOR_VGA, GPIOA);
    port = output(DRM_MODE_CONNECTOR_DVID, GPIOD);
    assert(vga->polled == DRM_CONNECTOR_POLL_HPD && port->polled == DRM_CONNECTOR_POLL_HPD);

    reg(PORT_HOTPLUG_EN) = enabled;
    for (int plugged = 0; plugged < 2; plugged++) {
        vga_plugged = plugged;
        assert(vga->funcs->detect(vga, false) ==
               (plugged ? connector_status_connected : connector_status_disconnected));
        assert(vga_detects == 2U + 2U * (unsigned int)plugged);
        assert(reg(PORT_HOTPLUG_EN) == enabled);
        assert(!(reg(PORT_HOTPLUG_STAT) & CRT_HOTPLUG_INT_STATUS));
    }
    /* A detect that never ends is bounded and keeps the last answer. */
    vga_stuck = true;
    polled_us = 0;
    assert(vga->funcs->detect(vga, false) == connector_status_connected);
    assert(polled_us == 2000000 && reg(PORT_HOTPLUG_EN) == enabled);

    sound = gma_attached_encoder(port)->dev_priv;
    sink = &hdmi;
    assert(port->funcs->detect(port, false) == connector_status_connected && sound->audio);
    sink = &dvi;
    assert(port->funcs->detect(port, false) == connector_status_connected && !sound->audio);
    sink = &hdmi;
    port->funcs->detect(port, false);
    sink = &analog;
    assert(port->funcs->detect(port, false) == connector_status_disconnected && !sound->audio);
    sink = NULL;
    assert(port->funcs->detect(port, false) == connector_status_disconnected);

    assert(vga->helper->get_modes(vga) == 3 && port->helper->get_modes(port) == 3);
    writes = 0;
    power_refused = true; /* an unknown state is no unplugged monitor */
    assert(vga->funcs->detect(vga, false) == connector_status_unknown);
    assert(port->funcs->detect(port, false) == connector_status_unknown);
    assert(!vga->helper->get_modes(vga) && !writes);
    power_refused = false;
    assert(!power_references);

    /* One output on a pipe. */
    encoder = &gma_attached_encoder(port)->base;
    state.encoder_mask = drm_encoder_mask(encoder);
    assert(!encoder->helper->atomic_check(encoder, &state, NULL));
    state.encoder_mask |= drm_encoder_mask(&gma_attached_encoder(vga)->base);
    assert(encoder->helper->atomic_check(encoder, &state, NULL) == -EINVAL);
    outputs_destroy();
}

/* The port's word for a DVI sink, an HDMI one without sound and one with it. */
static void port_words(void)
{
    static const struct {
        struct edid edid;
        u32 word;
    } sinks[] = {
        {{DRM_EDID_INPUT_DIGITAL, false, false}, 0x800},
        {{DRM_EDID_INPUT_DIGITAL, false, true}, 0xb00},
        {{DRM_EDID_INPUT_DIGITAL, true, true}, 0xb40},
        {{DRM_EDID_INPUT_DIGITAL, true, false}, 0x800},
        {{0, true, true}, 0x800},
    };
    struct drm_display_mode mode = {74250, DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC};
    struct gma_crtc crtc = {.pipe = 0};
    struct drm_connector *port;
    struct drm_encoder *encoder;

    reset();
    reg(SDVOB) = SDVO_DETECTED;
    assert(!cdv_chip_ops.output_init(&card.dev));
    port = framed = output(DRM_MODE_CONNECTOR_DVID, GPIOE);
    encoder = &gma_attached_encoder(port)->base;
    encoder->crtc = &crtc.base;
    for (size_t i = 0; i < sizeof(sinks) / sizeof(sinks[0]); i++) {
        sink = &sinks[i].edid;
        port->funcs->detect(port, false);
        encoder->helper->mode_set(encoder, &mode, &mode);
        assert(reg(SDVOB) == (sinks[i].word | 0x18));
    }
    sink = NULL;
    outputs_destroy();
}

/* Both InfoFrames in their buffers, sent in every vertical blank by the port that is on; none for
 * a DVI sink, and none once the port is off. */
static void infoframes(void)
{
    static const struct edid hdmi = {DRM_EDID_INPUT_DIGITAL, false, true},
                             dvi = {DRM_EDID_INPUT_DIGITAL, false, false};
    static const u32 avi[8] = {0x020182, 0x04050403, 0x0a090807, 0x0e0d0c0b, 0x100f},
                     spd[8] = {0x020183,   0x06050403, 0x0a090807, 0x0e0d0c0b,
                               0x1211100f, 0x16151413, 0x1a191817, 0x1c1b};
    struct drm_display_mode mode = {74250, 0};
    struct gma_crtc crtc = {.pipe = 0};

    for (int c = 0; c < 2; c++) {
        const u32 where = c ? SDVOC : SDVOB, port = c ? 2U << 29 : 1U << 29;
        const struct drm_encoder_helper_funcs *helper;
        struct drm_encoder *encoder;
        struct drm_connector *connector;

        reset();
        reg(where) = SDVO_DETECTED;
        assert(!cdv_chip_ops.output_init(&card.dev));
        connector = framed = output(DRM_MODE_CONNECTOR_DVID, c ? GPIOD : GPIOE);
        encoder = &gma_attached_encoder(connector)->base;
        encoder->crtc = &crtc.base;
        helper = encoder->helper;

        /* A DVI sink: the unit is not touched. */
        reg(DIP_CTL) = 0x1234;
        sink = &dvi;
        connector->funcs->detect(connector, false);
        helper->mode_set(encoder, &mode, &mode);
        helper->dpms(encoder, DRM_MODE_DPMS_ON);
        helper->dpms(encoder, DRM_MODE_DPMS_OFF);
        assert(reg(DIP_CTL) == 0x1234 && dip[0][0] == U32_MAX);

        /* The same sink where the firmware lit the port with InfoFrames: they end before the port,
         * and it comes on without. */
        reg(where) |= HDMIB_PORT_EN;
        reg(DIP_CTL) = 1U << 31 | port | 1 << 24 | 1 << 21 | 1 << 16;
        helper->dpms(encoder, DRM_MODE_DPMS_OFF);
        assert(reg(DIP_CTL) == port && !(reg(where) & HDMIB_PORT_EN));
        helper->mode_set(encoder, &mode, &mode);
        helper->dpms(encoder, DRM_MODE_DPMS_ON);
        assert(reg(DIP_CTL) == port && dip[0][0] == U32_MAX);
        helper->dpms(encoder, DRM_MODE_DPMS_OFF);

        /* An HDMI one, with the unit as a firmware may leave it: on the other port, at work. */
        reg(c ? SDVOB : SDVOC) |= HDMIB_PORT_EN;
        reg(DIP_CTL) = 1U << 31 | (3U << 29 ^ port) | 1 << 21 | 7;
        sink = &hdmi;
        connector->funcs->detect(connector, false);
        helper->mode_set(encoder, &mode, &mode);
        dip_busy = 5;
        helper->dpms(encoder, DRM_MODE_DPMS_ON);
        assert(!memcmp(dip[0], avi, sizeof(avi)) && !memcmp(dip[3], spd, sizeof(spd)));
        assert(dip_rate[0] == 1 && dip_rate[3] == 1); /* every vertical blank */
        assert(dip[0][8] == U32_MAX && dip[3][8] == U32_MAX && dip[1][0] == U32_MAX);
        assert((reg(DIP_CTL) & ~15U) ==
               (1U << 31 | port | 1U << 24 | 1U << 21 | 3U << 19 | 1U << 16));
        helper->dpms(encoder, DRM_MODE_DPMS_OFF);
        assert(reg(DIP_CTL) == port && !(reg(where) & HDMIB_PORT_EN));

        /* The other port's InfoFrames go on when this one goes off. */
        reg(where) |= HDMIB_PORT_EN;
        reg(DIP_CTL) = 1U << 31 | (3U << 29 ^ port) | 1 << 21 | 1 << 16;
        helper->dpms(encoder, DRM_MODE_DPMS_OFF);
        assert(reg(DIP_CTL) == (1U << 31 | (3U << 29 ^ port) | 1 << 21 | 1 << 16));
        reg(DIP_CTL) = port;

        /* No AVI InfoFrame: the other one goes alone. */
        avi_fails = true;
        helper->mode_set(encoder, &mode, &mode);
        helper->dpms(encoder, DRM_MODE_DPMS_ON);
        assert((reg(DIP_CTL) >> 21 & 15) == 8);
        helper->dpms(encoder, DRM_MODE_DPMS_OFF);
        avi_fails = false;

        /* A unit that never says that it is done: its buffers stay as they are, the port on. */
        memset(dip, 0xff, sizeof(dip));
        dip_stuck = true;
        polled_us = 0;
        helper->mode_set(encoder, &mode, &mode);
        helper->dpms(encoder, DRM_MODE_DPMS_ON);
        assert(polled_us == 100000 && dip[0][0] == U32_MAX && dip[3][0] == U32_MAX);
        assert(!(reg(DIP_CTL) >> 21 & 15) && reg(where) & HDMIB_PORT_EN);
        sink = NULL;
        outputs_destroy();
    }
}

/* The port's word and the AVI InfoFrame name one range, whatever the sink and the mode. */
static void color_range(void)
{
    static const struct {
        bool hdmi, selectable;
        int clock; /* 640x480, 1920x1080, 1280x1024 */
        enum hdmi_quantization_range range;
    } cases[] = {
        {true, false, 25175, HDMI_QUANTIZATION_RANGE_FULL},
        {true, true, 25175, HDMI_QUANTIZATION_RANGE_FULL},
        {true, false, 148500, HDMI_QUANTIZATION_RANGE_LIMITED},
        {true, true, 148500, HDMI_QUANTIZATION_RANGE_FULL},
        {true, false, 108000, HDMI_QUANTIZATION_RANGE_FULL},
        {false, false, 25175, HDMI_QUANTIZATION_RANGE_FULL},
        {false, false, 148500, HDMI_QUANTIZATION_RANGE_FULL},
    };
    struct gma_crtc crtc = {.pipe = 0};

    for (int c = 0; c < 2; c++) {
        const u32 where = c ? SDVOC : SDVOB;
        struct drm_encoder *encoder;
        struct drm_connector *connector;

        reset();
        reg(where) = SDVO_DETECTED;
        assert(!cdv_chip_ops.output_init(&card.dev));
        connector = framed = output(DRM_MODE_CONNECTOR_DVID, c ? GPIOD : GPIOE);
        encoder = &gma_attached_encoder(connector)->base;
        encoder->crtc = &crtc.base;
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            const struct edid edid = {DRM_EDID_INPUT_DIGITAL, false, cases[i].hdmi};
            struct drm_display_mode mode = {cases[i].clock, 0};
            bool limited;

            sink = &edid;
            connector->display_info.rgb_quant_range_selectable = cases[i].selectable;
            connector->funcs->detect(connector, false);
            memset(dip, 0xff, sizeof(dip));
            encoder->helper->mode_set(encoder, &mode, &mode);
            encoder->helper->dpms(encoder, DRM_MODE_DPMS_ON);
            limited = reg(where) >> 8 & 1;
            assert(limited == (cases[i].range == HDMI_QUANTIZATION_RANGE_LIMITED));
            if (cases[i].hdmi)
                assert((dip[0][1] >> 26 & 3) == cases[i].range);
            else
                assert(dip[0][1] == U32_MAX);
            encoder->helper->dpms(encoder, DRM_MODE_DPMS_OFF);
        }
        sink = NULL;
        outputs_destroy();
    }
}

/* What HDMI says of MODE after a load with the display clock's CODE. */
static enum drm_mode_status hdmi_mode(u32 code, const struct drm_display_mode *mode)
{
    enum drm_mode_status status;
    struct drm_encoder *encoder;

    reset();
    reg(SDVOB) = SDVO_DETECTED;
    reg(POULSBACK_OVL_DISPLAY_CLOCK) = 0xffffff0fU | code << 4;
    assert(!cdv_chip_ops.output_init(&card.dev));
    encoder = &gma_attached_encoder(output(DRM_MODE_CONNECTOR_DVID, GPIOE))->base;
    status = encoder->helper->mode_valid(encoder, mode);
    outputs_destroy();
    return status;
}

static void modes(void)
{
    static const struct {
        struct drm_display_mode mode;
        enum drm_mode_status vga, port;
    } cases[] = {
        {{19999, 0}, MODE_CLOCK_LOW, MODE_CLOCK_LOW},
        {{20000, 0}, MODE_OK, MODE_OK},
        {{165000, 0}, MODE_OK, MODE_OK},
        {{165001, 0}, MODE_OK, MODE_CLOCK_HIGH},
        {{355000, 0}, MODE_OK, MODE_CLOCK_HIGH},
        {{355001, 0}, MODE_CLOCK_HIGH, MODE_CLOCK_HIGH},
        {{74250, DRM_MODE_FLAG_INTERLACE}, MODE_NO_INTERLACE, MODE_NO_INTERLACE},
        {{25000, DRM_MODE_FLAG_DBLSCAN}, MODE_NO_DBLESCAN, MODE_NO_DBLESCAN},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        assert(cdv_intel_crt_helper_funcs.mode_valid(NULL, &cases[i].mode) == cases[i].vga);
        assert(hdmi_mode(1, &cases[i].mode) == cases[i].port);
    }
    /* 90 % of a display clock of 160 MHz: no 1920x1080 at 60 Hz with its usual blanking. */
    for (u32 code = 0; code < 16; code++) {
        const bool slow = code == 0 || code > 5;

        assert(hdmi_mode(code, &(struct drm_display_mode){144000, 0}) == MODE_OK);
        assert(hdmi_mode(code, &(struct drm_display_mode){144001, 0}) ==
               (slow ? MODE_CLOCK_HIGH : MODE_OK));
        assert(hdmi_mode(code, &(struct drm_display_mode){165001, 0}) == MODE_CLOCK_HIGH);
    }
}

/* The light in percent: the PWM's duty, scaled by the byte in combination mode. */
static u32 light(bool combination)
{
    u32 ctl = reg(BLC_PWM_CTL);
    u64 duty = ctl & 0xffff, max = ctl >> 16;

    assert(duty <= max);
    if (combination) {
        duty *= lbpc_byte;
        max *= 0xff;
    }
    return (u32)((duty * 100 + max / 2) / max);
}
static bool near(u32 value, u32 wanted)
{
    return value <= wanted + 1 && wanted <= value + 1;
}
static void backlight(void)
{
    static const u32 levels[] = {0, 1, 50, 99, 100}, periods[] = {0x1000, 0xffff};
    struct drm_device *dev = &card.dev;

    for (int combination = 0; combination < 2; combination++) {
        for (int p = 0; p < 2; p++) {
            const u32 period = periods[p] << 16;

            reset();
            reg(BLC_PWM_CTL2) = combination ? PWM_LEGACY_MODE : 0;
            reg(PP_CONTROL) = POWER_TARGET_ON;
            reg(BLC_PWM_CTL) = period | 0x123;
            for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
                cdv_chip_ops.backlight_set(dev, (int)levels[i]);
                assert(near(light(combination), levels[i]));
                assert((reg(BLC_PWM_CTL) & 0xffff0000U) == period);
                assert(levels[i] || !(reg(BLC_PWM_CTL) & 0xffff)); /* 0 is dark */
            }
            /* The load keeps the firmware's level; a dark one becomes full. */
            cdv_chip_ops.backlight_set(dev, 40);
            assert(!cdv_chip_ops.backlight_init(dev) && near((u32)card.backlight_level, 40));
            assert(near(light(combination), (u32)card.backlight_level));
            cdv_chip_ops.backlight_set(dev, 0);
            assert(!cdv_chip_ops.backlight_init(dev) && card.backlight_level == 100);
            assert(near(light(combination), 100));

            /* A dark panel's level waits for its power. */
            reg(PP_CONTROL) = 0;
            const u32 lit = reg(BLC_PWM_CTL);
            cdv_chip_ops.backlight_set(dev, 50);
            assert(reg(BLC_PWM_CTL) == lit);
            reg(BLC_PWM_CTL) = period | (u32)card.mode_dev.backlight_duty_cycle;
            assert(near(light(combination), 50) && !card.mode_dev.backlight_lock.held);
        }
    }
    reset(); /* no period: the firmware's */
    assert(cdv_chip_ops.backlight_init(dev) == -ENODEV && !writes);
}

/* No board is admitted; then one sleep and its wake. */
static void sleep_cycle(void)
{
    struct drm_device *dev = &card.dev;
    u32 kept[ARRAY_SIZE(cdv_sleep_regs)], aperture = 1, window = 1;
    bool unknown = false;

    for (int panel = 0; panel < 2; panel++) {
        reset();
        reg(LVDS) = panel ? LVDS_PORT_EN : 0;
        assert(!cdv_chip_ops.output_init(dev));
        assert(!cdv_chip_ops.sleep_supported(dev) && card.cdv_panel == panel);
        outputs_destroy();
    }

    reset();
    assert(cdv_chip_ops.sleep_pipes_off && cdv_chip_ops.sleep_no_gtt_bars);
    assert(!cdv_chip_ops.sleep_window(dev, false, &aperture, &window, &unknown));
    assert(!aperture && !window && !unknown);
    assert(cdv_chip_ops.sleep_window(dev, true, &aperture, &window, &unknown) == -EIO && unknown);

    /* What the driver has to keep over a sleep, in the order of the way back: the clock
     * gates first, then the FIFO, the VGA port, the panel, its delays, its power control. */
    static const u32 back[] = {0x6014,  0x6018,  0x6200,  0x6210,  0x70034, 0x70038, 0x7003c,
                               0x70070, 0x70074, 0x70078, 0x70030, 0x61100, 0x61250, 0x61180,
                               0x61230, 0x61234, 0x61254, 0x61208, 0x6120c, 0x61210, 0x61204};
    static const u32 delays[] = {0x61208, 0x6120c, 0x61210};
    static const u32 outside[] = {0xe000e000, 0xe000e000, 0x000000e0};
    for (size_t i = 0; i < ARRAY_SIZE(kept); i++)
        reg(cdv_sleep_regs[i]) = kept[i] = 0x01000000U * (u32)(i + 1) + 0x40;
    reg(PP_CONTROL) = 0xabcd0003; /* its target on, as a hotplug may leave it */
    lbpc_byte = 0x5a;
    writes = 0;
    assert(!cdv_chip_ops.save_regs(dev) && !writes);
    assert(card.regs.cdv.pp_control == 0xabcd0002 && card.regs.cdv.lbpc == 0x5a);
    reg(PP_STATUS) = U32_MAX;
    assert(cdv_chip_ops.save_regs(dev) == -EIO);

    blanks = 0;
    assert(!cdv_chip_ops.sgx_power(dev, false) && !cdv_chip_ops.power_down(dev) && blanks == 1);
    blank_ret = -EIO;
    assert(cdv_chip_ops.power_down(dev) == -EIO);
    loading_image = true; /* the image's kernel tries again */
    assert(!cdv_chip_ops.power_down(dev));
    loading_image = false;
    blank_ret = 0;

    /* The firmware's console is back, and nothing of ours. */
    reset();
    card.regs.cdv.pp_control = 0xabcd0002;
    memcpy(card.regs.cdv.regs, kept, sizeof(kept));
    card.regs.cdv.lbpc = 0x5a;
    card.cdv_panel = true;
    lbpc_byte = 0xff;
    reg(FW_BLC_SELF) = FW_BLC_SELF_EN;
    reg(DPLL_A) = DPLL_VGA_MODE_DIS;
    /* Self-refresh is off before anything stops the firmware's pipe or its page table. */
    assert(!cdv_chip_ops.power_up(dev));
    assert(!(island_status & PSB_PWRGT_GFX_MASK));
    assert(writes == 3 && written[0] == DSPCLK_GATE_D && reg(DSPCLK_GATE_D) == 0x43002840);
    assert(written[1] == FW_BLC_SELF && !(reg(FW_BLC_SELF) & FW_BLC_SELF_EN));
    assert(written[2] == VGACNTRL && reg(VGACNTRL) == VGA_DISP_DISABLE);
    writes = 0;
    assert(!cdv_chip_ops.restore_regs(dev));
    assert(writes == ARRAY_SIZE(back) && !memcmp(written, back, sizeof(back)));
    for (size_t i = 0; i < ARRAY_SIZE(kept); i++)
        assert(reg(cdv_sleep_regs[i]) == kept[i]);
    assert(lbpc_byte == 0x5a && reg(PP_CONTROL) == 0xabcd0002);
    assert(messages[3][0x30] == 0x08027108 && !root_references);
    assert(reg(DPLL_A) == (DPLL_VGA_MODE_DIS | DPLL_SYNCLOCK_ENABLE));
    assert(reg(DPLL_B) == DPLL_SYNCLOCK_ENABLE);
    /* A delay of the panel that does not come back keeps the panel off. */
    for (size_t i = 0; i < ARRAY_SIZE(delays); i++) {
        reg(delays[i]) = 0;
        stuck = delays[i];
        assert(cdv_chip_ops.restore_regs(dev) == -EIO && !(reg(PP_CONTROL) & POWER_TARGET_ON));
        card.cdv_panel = false; /* a board without one has no use for them */
        assert(!cdv_chip_ops.restore_regs(dev));
        card.cdv_panel = true;
        /* the bits outside the fields */
        reg(delays[i]) = kept[ARRAY_SIZE(kept) - ARRAY_SIZE(delays) + i] ^ outside[i];
        assert(!cdv_chip_ops.restore_regs(dev));
        stuck = 0;
    }
    assert(!cdv_chip_ops.restore_regs(dev));
    /* The firmware left the panel on, with no pipe lit or on its way off. */
    for (u32 target = 0; target < 2; target++) {
        for (size_t i = 0; i < ARRAY_SIZE(delays); i++)
            reg(delays[i]) = 0;
        reg(PP_CONTROL) = target;
        reg(PP_STATUS) = PP_ON;
        assert(!cdv_chip_ops.restore_regs(dev) && !(reg(PP_STATUS) & PP_ON));
        assert(reg(PP_CONTROL) == 0xabcd0002);
    }
    panel_wait_ret = -ETIMEDOUT; /* one that stays on: only its target is written */
    for (u32 target = 0; target < 2; target++) {
        reg(PP_CONTROL) = target;
        reg(DPLL_A) = reg(DPLL_B) = 0; /* a step past the panel would write these */
        writes = 0;
        assert(cdv_chip_ops.restore_regs(dev) == -ETIMEDOUT && writes == target);
        assert(!(reg(PP_CONTROL) & POWER_TARGET_ON));
    }
    panel_wait_ret = 0;
    INIT_WORK(&card.hotplug_work, cdv_hotplug_work_func);
    writes = 0;
    cdv_chip_ops.sleep_probe(dev);
    assert(card.hotplug_work.pending && !writes);
    /* The clock words before the core's reset, which needs them. */
    clocks_gated = true;
    card.ops = &cdv_chip_ops;
    assert(!psb_sgx_restore(dev) && !clocks_gated && core_resets == 1 && core_bases == 1);

    /* An island that stays off ends the wake before any display write. */
    reset();
    island_delay = -1;
    assert(cdv_chip_ops.power_up(dev) == -EIO && !writes);
}

int main(void)
{
    chip_setup();
    decoder_island();
    hotplug_life();
    outputs_exist();
    detection();
    port_words();
    infoframes();
    color_range();
    modes();
    backlight();
    sleep_cycle();
    puts("cedarview PASS");
    return 0;
}
