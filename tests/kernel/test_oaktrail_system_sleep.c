// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* tools/check-display-gtt.py compiles the power bodies of
 * poulsback_chip_power.c and oaktrail_device.c with PCI, port,
 * MMIO and panel models. */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "psb_intel_reg.h"
#include "psb_reg.h"
#include "oaktrail-bases.current.inc"

typedef unsigned long long u64;
typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;

#include "oaktrail-state.current.inc"

#define U32_MAX UINT32_MAX
#define U16_MAX UINT16_MAX
#define PAGE_SIZE 4096UL
#define SZ_256K 0x40000
#define SZ_1M 0x100000
#define SZ_8M 0x800000
#define SZ_256M 0x10000000
#define PSB_MMIO_RESOURCE 0
#define PSB_AUX_RESOURCE 0
#define PSB_GATT_RESOURCE 2
#define PSB_GTT_RESOURCE 3
#define pci_resource_len(pci, bar) ((pci)->bar_bytes[bar])
#define pci_resource_start(pci, bar) ((pci)->bar_start[bar])
#define PCI_VENDOR_ID_INTEL 0x8086
#define PCI_DEVFN(slot, function) (((slot) << 3) | (function))
#define POULSBACK_ERRSITE(error) (error)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define FIELD(reg) mmio[(reg) / sizeof(u32)]
#define BACKLIGHT_ON_EVENT 0xffff0000U
#define BACKLIGHT_OFF_EVENT 0xffff0004U
#define IS_TNC(dev) ((void)(dev), gfx.device == 0x4108)
#define VIDEO (PSB_PWRGT_VID_DEC_MASK | PSB_PWRGT_VID_ENC_MASK)
#define APM_ISLANDS (PSB_PWRGT_GFX_MASK | VIDEO)

struct pci_dev;
struct device {
    struct pci_dev *pci;
};
struct pci_bus {
    int domain;
};
struct pci_dev {
    u16 vendor, device, subsystem_vendor, subsystem_device;
    u8 revision;
    struct pci_bus *bus;
    struct device dev;
    unsigned long bar_bytes[4], bar_start[4];
};
struct drm_device {
    struct device *dev;
};
/* The islands' lock (poulsback_island_lock): never taken twice, counted. */
struct mutex {
    bool held;
    unsigned int taken;
};
struct drm_psb_private {
    struct drm_device dev;
    struct psb_save_area regs;
    u32 apm_sts_load;
    u16 apm_base, ospm_base;
    u32 stolen_base;
    unsigned long vram_stolen_size;
    void *backlight_device;
    bool iLVDS_enable, is_lvds_on;
    struct mutex poulsback_island_lock;
    const struct psb_ops *ops;
    unsigned int core_freq;
    const void *regmap;
    void *aux_pdev;
};

static struct drm_psb_private owner;
static unsigned int checks;
static void mutex_lock(struct mutex *m)
{
    assert(!m->held);
    m->held = true;
    m->taken++;
    checks++;
}
static void mutex_unlock(struct mutex *m)
{
    assert(m->held);
    m->held = false;
    checks++;
}
static struct pci_bus bus;
static struct pci_dev gfx, host_bridge, device3;
static u32 mmio[0x80000 / sizeof(u32)], order[512];
static unsigned int steps;
static bool model_unknown;
/* poulsback_sleep.c's: this kernel loads a hibernation image. */
static bool loading_image;
static bool gma_loading_image(void)
{
    return loading_image;
}
static struct {
    u32 apm_base, ospm_base, selector, fuse;
    unsigned int bios_calls, gmbus_setups, device3_puts;
    int gmbus_error, aux_error;
    u32 apm_cmd, apm_status, ospm_cmd, ospm_status;
    unsigned int config_ops, port_reads, port_writes, clock_writes, panel_steps, infos, warns;
    /* the SGX registers the island power-up writes and its posted read */
    unsigned int pipe_b_stops;
    bool backlight_lit, config_error, cfg_locked, stall_port, stall_panel, dsm_fail;
    bool pipe_b_stuck;
    unsigned int pwm_switches, hdmi_teardowns, gmbus_teardowns;
    /* The ports the PUnit decodes (the bases it reports unless a test moves them). */
    u16 apm_port, ospm_port;
    char line[256];
} model;

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        assert(expr);                                                                              \
        checks++;                                                                                  \
    } while (0)

/* Advance the exact production polling predicates against a finite clock. */
#define read_poll_timeout(op, value, stop, delay, budget, before, addr)                            \
    ({                                                                                             \
        CHECK((delay) > 0 && (budget) > 0 && !(before));                                           \
        int poll_result = -ETIMEDOUT;                                                              \
        for (unsigned int tick = 0; tick <= (budget) / (delay); tick++) {                          \
            (value) = op(addr);                                                                    \
            if (stop) {                                                                            \
                poll_result = 0;                                                                   \
                break;                                                                             \
            }                                                                                      \
        }                                                                                          \
        poll_result;                                                                               \
    })

static struct pci_dev *to_pci_dev(struct device *dev)
{
    return dev->pci;
}

static struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    return &owner;
}

static int pci_domain_nr(const struct pci_bus *pci_bus)
{
    return pci_bus->domain;
}

static struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int number,
                                                   unsigned int slot)
{
    CHECK(domain == bus.domain && !number && (!slot || slot == PCI_DEVFN(3, 0)));
    return !slot ? &host_bridge : device3.vendor ? &device3 : NULL;
}

static void pci_cfg_access_lock(struct pci_dev *pci)
{
    CHECK(pci == &host_bridge && !model.cfg_locked);
    model.cfg_locked = true;
}

static void pci_cfg_access_unlock(struct pci_dev *pci)
{
    CHECK(pci == &host_bridge && model.cfg_locked);
    model.cfg_locked = false;
}

static void pci_dev_put(struct pci_dev *pci)
{
    CHECK((pci == &host_bridge || pci == &device3) && !model.cfg_locked);
    model.device3_puts += pci == &device3;
}

static int pci_write_config_dword(struct pci_dev *pci, unsigned int offset, u32 value)
{
    CHECK(pci == &host_bridge && model.cfg_locked && offset == 0xd0);
    model.config_ops++;
    model.selector = value;
    return model.config_error ? 1 : 0;
}

static int pci_read_config_dword(struct pci_dev *pci, unsigned int offset, u32 *value)
{
    CHECK(pci == &host_bridge && model.cfg_locked && offset == 0xd4);
    model.config_ops++;
    switch (model.selector) {
    case 0xd0047a00U:
        *value = model.apm_base;
        break;
    case 0xd0047800U:
        *value = model.ospm_base;
        break;
    case 0xd08109f0U:
        *value = model.fuse;
        break;
    default:
        CHECK(false);
    }
    return 0;
}

static int pcibios_err_to_errno(int value)
{
    return value ? -EIO : 0;
}

static u32 inl(u16 port)
{
    model.port_reads++;
    if (port == model.ospm_port + PSB_PM_SSC)
        return model.ospm_cmd;
    if (port == model.ospm_port + PSB_PM_SSS)
        return model.ospm_status;
    if (port == model.apm_port + PSB_APM_CMD)
        return model.apm_cmd;
    if (port == model.apm_port + PSB_APM_STS)
        return model.apm_status;
    CHECK(false);
    return U32_MAX;
}

static void outl(u32 value, u16 port)
{
    model.port_writes++;
    if (port == model.ospm_port + PSB_PM_SSC) {
        if (value & PSB_PWRGT_DISPLAY_MASK)
            CHECK((!model.backlight_lit || model.dsm_fail) && !(FIELD(PP_STATUS) & PP_ON) &&
                  !(FIELD(PIPEACONF) & PIPEACONF_ENABLE) &&
                  !(FIELD(MRST_DPLL_A) & DPLL_VCO_ENABLE) &&
                  !(FIELD(DSPACNTR) & DISPLAY_PLANE_ENABLE));
        model.ospm_cmd = value;
        if (!model.stall_port) {
            model.ospm_status = value & PSB_PWRGT_DISPLAY_MASK;
            if (model.ospm_status)
                memset(mmio, 0, sizeof(mmio)); /* the island's registers lose their values */
        }
    } else {
        CHECK(port == model.apm_port + PSB_APM_CMD);
        model.apm_cmd = value;
        if (!model.stall_port)
            model.apm_status = value & APM_ISLANDS;
    }
}

static u32 vdc_read(struct drm_psb_private *p, u32 reg)
{
    CHECK(p == &owner && reg < sizeof(mmio) && !(model.ospm_status & PSB_PWRGT_DISPLAY_MASK));
    if (reg == PP_STATUS && model.panel_steps && !model.stall_panel && !--model.panel_steps)
        FIELD(PP_STATUS) = PP_READY | ((FIELD(PP_CONTROL) & POWER_TARGET_ON) ? PP_ON : 0);
    return FIELD(reg);
}

static void vdc_write(struct drm_psb_private *p, u32 value, u32 reg)
{
    CHECK(p == &owner && reg < sizeof(mmio) && !(model.ospm_status & PSB_PWRGT_DISPLAY_MASK));
    CHECK(steps < sizeof(order) / sizeof(order[0]));
    order[steps++] = reg;
    FIELD(reg) = value;
    if (reg == PP_CONTROL)
        model.panel_steps = 3;
}

static void backlight(struct drm_device *dev, bool on)
{
    CHECK(dev == &owner.dev);
    CHECK(steps < sizeof(order) / sizeof(order[0]));
    if (on)
        CHECK((FIELD(PP_STATUS) & PP_ON) && !model.panel_steps &&
              !(FIELD(PP_STATUS) & PP_SEQUENCE_MASK));
    model.backlight_lit = on;
    order[steps++] = on ? BACKLIGHT_ON_EVENT : BACKLIGHT_OFF_EVENT;
}

/* Without the Q550 method the backlight stays as it is. */
static bool gma_acpi_backlight_power(struct drm_device *dev, bool on)
{
    if (model.dsm_fail)
        return false;
    backlight(dev, on);
    return true;
}

/* poulsback_sgx.c's clock gating, reached only with the graphics island on. */
static void poulsback_sgx_clocks(struct drm_device *dev, bool override)
{
    CHECK(dev == &owner.dev && !override && !(model.apm_status & PSB_PWRGT_GFX_MASK));
    model.clock_writes++;
}

static void drm_err(struct drm_device *dev, const char *format, ...)
{
    CHECK(dev == &owner.dev && format);
}

/* The last log line, formatted, for the reasons and the tester's lines. */
static void log_line(struct drm_device *dev, const char *format, va_list args)
{
    CHECK(dev == &owner.dev && format);
    vsnprintf(model.line, sizeof(model.line), format, args);
}

static void drm_info(struct drm_device *dev, const char *format, ...)
{
    va_list args;

    va_start(args, format);
    log_line(dev, format, args);
    va_end(args);
    model.infos++;
}

static void drm_warn(struct drm_device *dev, const char *format, ...)
{
    va_list args;

    va_start(args, format);
    log_line(dev, format, args);
    va_end(args);
    model.warns++;
}

static void msleep(unsigned int ms)
{
    CHECK(ms == 4 || ms == 8);
}

static void udelay(unsigned int us)
{
    CHECK(us == 150);
}

/* poulsback_hdmi.c's stop of pipe B (test_hdmi.c runs its body). */
static void poulsback_hdmi_pipe_stop(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && (FIELD(PIPEBCONF) & PIPEBCONF_ENABLE));
    /* The blank has pipe A down before pipe B; the loader of an image stops B at the save. */
    CHECK(loading_image || !(FIELD(PIPEACONF) & PIPEACONF_ENABLE));
    model.pipe_b_stops++;
    if (!model.pipe_b_stuck)
        FIELD(PIPEBCONF) &= ~PIPEBCONF_ENABLE;
}

/* Tunnel Creek's setup: its regmap's identity and the BIOS readers, counted. */
static const int oaktrail_regmap[1];
static void psb_intel_opregion_init(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    model.bios_calls++;
}
static void psb_intel_init_bios(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    model.bios_calls++;
}
/* Oak Trail's step for the second display function (test_probe_takeover.c runs its body): before
 * the host bridge's message port and the BIOS readers. */
int oaktrail_aux_setup(struct drm_device *dev, struct pci_dev *aux)
{
    CHECK(dev == &owner.dev && !model.config_ops && !model.bios_calls);
    owner.aux_pdev = aux;
    return model.aux_error;
}
/* HW-TNC-008: device 3's GMBUS, counted. */
static int gma_intel_setup_gmbus(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && owner.aux_pdev && model.bios_calls == 2);
    model.gmbus_setups++;
    return model.gmbus_error;
}

#define PSB_RVDC32(reg) vdc_read(dev_priv, (reg))
#define PSB_WVDC32(value, reg) vdc_write(dev_priv, (value), (reg))
/* backlight.c's PWM switch, and the two teardowns that end the chip's. */
static void gma_backlight_enable(struct drm_device *dev)
{
    model.pwm_switches++;
    backlight(dev, true);
}
static void gma_backlight_disable(struct drm_device *dev)
{
    model.pwm_switches++;
    backlight(dev, false);
}
static void poulsback_hdmi_teardown(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    model.hdmi_teardowns++;
}
static void gma_intel_teardown_gmbus(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    model.gmbus_teardowns++;
}
#define dev_warn(device, ...) drm_warn(&owner.dev, __VA_ARGS__)
#include "oaktrail-pm.current.inc"
#define DRM_MODE_FLAG_PHSYNC (1U << 0)
#define DRM_MODE_FLAG_NHSYNC (1U << 1)
#define DRM_MODE_FLAG_PVSYNC (1U << 2)
#define DRM_MODE_FLAG_NVSYNC (1U << 3)
/* Upstream's (1 << 31) shifts into the sign bit, which UBSAN flags on the host. */
#undef LVDS_PORT_EN
#define LVDS_PORT_EN (1U << 31)
#include "tnc-chip.current.inc"

/* oaktrail_lvds.c's DPMS power step over the same panel model. */
struct gma_encoder;
struct psb_ops {
    void (*lvds_bl_power)(struct drm_device *dev, bool on);
};
static const struct psb_ops lvds_ops = {.lvds_bl_power = oaktrail_lvds_bl_power};
static bool gma_power_begin(struct drm_device *dev, bool force)
{
    CHECK(dev == &owner.dev && force);
    return true;
}
static void gma_power_end(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
}
#define REG_READ(reg) vdc_read(to_drm_psb_private(dev), (reg))
#define REG_WRITE(reg, value) vdc_write(to_drm_psb_private(dev), (value), (reg))
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter" /* the encoder, as in Linux */
#include "oaktrail-lvds-power.current.inc"
#pragma GCC diagnostic pop

static void reset(bool panel)
{
    bus.domain = 1;
    gfx = (struct pci_dev){
        .vendor = 0x8086,
        .device = 0x4102,
        .subsystem_vendor = 0x10cf,
        .subsystem_device = 0x16b5,
        .revision = 4,
        .bus = &bus,
        .dev = {.pci = &gfx},
        .bar_bytes = {SZ_1M, 8, SZ_256M, SZ_256K},
    };
    device3 = (struct pci_dev){0};
    model.device3_puts = 0;
    host_bridge = (struct pci_dev){.vendor = 0x8086, .device = 0x4110, .revision = 4};
    owner = (struct drm_psb_private){
        .dev = {.dev = &gfx.dev},
        .iLVDS_enable = true,
        .is_lvds_on = panel,
        .stolen_base = 0x7f800000,
        .vram_stolen_size = SZ_8M - SZ_256K - PAGE_SIZE,
    };
    memset(mmio, 0, sizeof(mmio));
    model.apm_base = model.apm_port = 0x1180;
    model.ospm_base = model.ospm_port = 0x1100;
    model.apm_cmd = 0x70;
    model.ospm_cmd = 0x40;
    model.selector = model.apm_status = model.ospm_status = 0;
    model.config_ops = model.port_reads = model.port_writes = model.clock_writes = 0;
    model.panel_steps = model.infos = model.warns = 0;
    model.line[0] = 0;
    model.pipe_b_stops = 0;
    model.pipe_b_stuck = false;
    model.dsm_fail = false;
    model_unknown = false;
    model.backlight_lit = true;
    model.config_error = model.cfg_locked = model.stall_port = model.stall_panel = false;
    FIELD(PP_CONTROL) = panel ? POWER_TARGET_ON : 0;
    FIELD(PP_STATUS) = PP_READY | (panel ? PP_ON : 0);
    FIELD(DSPACNTR) = 0xd8000000U;
    FIELD(PIPEACONF) = (u32)PIPEACONF_ENABLE;
    FIELD(MRST_DPLL_A) = (u32)DPLL_VCO_ENABLE;
    FIELD(DSPASURF) = 0x10000;
    FIELD(DSPALINOFF) = 0x200;
    steps = 0;
}

/* Another Oak Trail board: its own identity and PUnit ports, with or without an
 * LVDS panel (without one, pipe A is the firmware's, lit or not). */
static void other_board(bool lvds, bool pipe_a_lit)
{
    gfx.device = 0x4100;
    gfx.subsystem_vendor = 0x1234;
    gfx.subsystem_device = 0x5678;
    gfx.revision = 2;
    host_bridge.revision = 2;
    model.apm_base = model.apm_port = 0x1080;
    model.ospm_base = model.ospm_port = 0x1000;
    owner.iLVDS_enable = lvds;
    if (lvds)
        return;
    owner.is_lvds_on = false;
    model.backlight_lit = false;
    FIELD(PP_CONTROL) = 0;
    FIELD(PP_STATUS) = 0;
    FIELD(DSPACNTR) = pipe_a_lit ? 0xd8000000U : 0;
    FIELD(PIPEACONF) = pipe_a_lit ? (u32)PIPEACONF_ENABLE : 0;
    FIELD(MRST_DPLL_A) = pipe_a_lit ? (u32)DPLL_VCO_ENABLE : 0;
}

/* The load's ports, then counters from zero. */
static void load(void)
{
    oaktrail_power_bases(&owner.dev);
    CHECK(owner.apm_base == model.apm_base && owner.ospm_base == model.ospm_base);
    CHECK(!model.warns && model.infos == 2);
    model.port_reads = model.infos = 0;
}

/* A load that finds no usable ports: the reason in one warning, nothing set. */
static void refused(const char *reason)
{
    oaktrail_power_bases(&owner.dev);
    CHECK(!owner.apm_base && !owner.ospm_base);
    CHECK(model.warns == 1 && strstr(model.line, reason) && strstr(model.line, "sleep off"));
    CHECK(!oaktrail_sleep_supported(&owner.dev) && !model.port_writes && !steps);
    model.warns = 0;
}

/* The load's line on system sleep, once stolen memory is mapped. */
static void noted(bool admitted, const char *line)
{
    model.infos = model.warns = 0;
    model.line[0] = 0;
    oaktrail_sleep_note(&owner.dev);
    CHECK(oaktrail_sleep_admitted(&owner.dev) == admitted);
    CHECK(model.infos == admitted && model.warns == !admitted && strstr(model.line, line));
}

/* Suspend accepts one memory layout only: a board with another says so at load
 * and is not admitted, while its islands can still be switched. */
static void memory_layout(void)
{
    static const struct {
        unsigned long registers, aperture, table, stolen;
        u32 base;
        const char *line;
    } other[] = {
        {SZ_1M / 2, SZ_256M, SZ_256K, SZ_8M - SZ_256K - PAGE_SIZE, 0x7f800000, "registers 512 KiB"},
        {SZ_1M, SZ_256M / 2, SZ_256K, SZ_8M - SZ_256K - PAGE_SIZE, 0x7f800000,
         "aperture 131072 KiB"},
        {SZ_1M, SZ_256M, SZ_256K / 2, SZ_8M - SZ_256K - PAGE_SIZE, 0x7f800000, "GTT 128 KiB"},
        {SZ_1M, SZ_256M, SZ_256K, SZ_8M / 2 - SZ_256K - PAGE_SIZE, 0x7fc00000,
         "stolen memory 3836 KiB"},
        {SZ_1M, SZ_256M, SZ_256K, SZ_8M - SZ_256K - PAGE_SIZE, 0x7f810000, "at 0x7f810000"},
    };

    for (unsigned int i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
        reset(true);
        other_board(true, false);
        load();
        noted(true, "System sleep enabled, unqualified on this board");
        gfx.bar_bytes[PSB_MMIO_RESOURCE] = other[i].registers;
        gfx.bar_bytes[PSB_GATT_RESOURCE] = other[i].aperture;
        gfx.bar_bytes[PSB_GTT_RESOURCE] = other[i].table;
        owner.vram_stolen_size = other[i].stolen;
        owner.stolen_base = other[i].base;
        noted(false, "System sleep off: memory layout not supported");
        CHECK(strstr(model.line, other[i].line) && oaktrail_sleep_supported(&owner.dev));
    }
    /* Without the ports their own warning was the last word. */
    reset(true);
    host_bridge.device = 0x4115;
    refused("no Oak Trail message port");
    model.infos = 0;
    oaktrail_sleep_note(&owner.dev);
    CHECK(!oaktrail_sleep_admitted(&owner.dev) && !model.infos && !model.warns);
}

/* Admission: any Oak Trail board whose ports were read through the Lincroft
 * host bridge and checked at load; the Q550/C must report its own ports. */
static void admission(void)
{
    reset(true);
    CHECK(!oaktrail_sleep_supported(&owner.dev));
    oaktrail_power_bases(&owner.dev);
    CHECK(owner.apm_base == Q550_APM_BASE && owner.ospm_base == Q550_OSPM_BASE);
    CHECK(model.config_ops == 4 && model.port_reads == 2 && !model.port_writes && !model.warns);
    CHECK(model.infos == 2 && strstr(model.line, "APM 0x1180 OSPM 0x1100"));
    CHECK(oaktrail_sleep_supported(&owner.dev));
    noted(true, "System sleep qualified (Q550/C)");
    /* The gate is the ports, not the identity or the panel. */
    gfx.subsystem_device++;
    owner.iLVDS_enable = false;
    CHECK(oaktrail_sleep_supported(&owner.dev));

    for (int lvds = 0; lvds < 2; lvds++) {
        reset(true);
        other_board(lvds, false);
        oaktrail_power_bases(&owner.dev);
        CHECK(owner.apm_base == 0x1080 && owner.ospm_base == 0x1000 && !model.warns);
        CHECK(strstr(model.line, "APM 0x1080 OSPM 0x1000"));
        CHECK(oaktrail_sleep_supported(&owner.dev));
    }
    /* The Lincroft host bridge at any revision, logged. */
    reset(true);
    host_bridge.revision = 9;
    oaktrail_power_bases(&owner.dev);
    CHECK(oaktrail_sleep_supported(&owner.dev));

    /* Another host bridge: nothing written to it. */
    reset(true);
    host_bridge.device = 0x4115;
    refused("no Oak Trail message port");
    CHECK(!model.config_ops);
    reset(true);
    host_bridge.vendor = 0x1022;
    refused("no Oak Trail message port");
    CHECK(!model.config_ops);
    reset(true);
    model.config_error = true;
    refused("no Oak Trail message port");
    CHECK(model.config_ops == 1);
    /* Ports out of range, or one port for both. */
    const u32 bad[][2] = {
        {0, 0x1000}, {0x1080, 0}, {0xfffe, 0x1000}, {0x1080, 0xfffe}, {0x1080, 0x1080}};
    for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        reset(true);
        other_board(true, false);
        model.apm_base = bad[i][0];
        model.ospm_base = bad[i][1];
        refused("ports out of range");
        CHECK(!model.port_reads);
    }
    /* The Q550/C with other ports is not the Q550/C. */
    reset(true);
    model.ospm_base = model.ospm_port = 0x1000;
    refused("not the Q550/C's ports");
    /* Status ports that read all ones are not the PUnit's. */
    reset(true);
    other_board(true, false);
    model.apm_status = U32_MAX;
    refused("island status unreadable");
    reset(true);
    other_board(false, false);
    model.ospm_status = U32_MAX;
    refused("island status unreadable");
    bool unknown = false;
    CHECK(oaktrail_sleep_ports(&owner.dev, false, &unknown) == -ENODEV && !unknown);
    CHECK(oaktrail_power_down(&owner.dev) == -ENODEV && oaktrail_power_up(&owner.dev) == -ENODEV);
    CHECK(oaktrail_display_island(&owner.dev, false) == -ENODEV);
    CHECK(!model.port_writes && !steps);
}

/* Before S3: bases re-read, display on, video off; a video island on refuses
 * with no write; an unreadable or moved port is unknown. */
static void ports_before_sleep(void)
{
    bool unknown = false;
    reset(true);
    load();
    model.apm_status = VIDEO;
    CHECK(!oaktrail_sleep_ports(&owner.dev, false, &unknown) && !unknown);
    CHECK(model.port_reads == 2 && !model.port_writes && !model.infos);
    model.apm_status = PSB_PWRGT_VID_ENC_MASK;
    CHECK(oaktrail_sleep_ports(&owner.dev, false, &unknown) == -EBUSY && !unknown);
    CHECK(!model.port_writes);
    model.apm_status = VIDEO;
    model.ospm_status = PSB_PWRGT_DISPLAY_MASK;
    CHECK(oaktrail_sleep_ports(&owner.dev, false, &unknown) == -EIO && unknown);
    unknown = false;
    model.ospm_status = 0;
    model.apm_status = U32_MAX;
    CHECK(oaktrail_sleep_ports(&owner.dev, false, &unknown) == -EIO && unknown);
    unknown = false;
    model.apm_status = VIDEO;
    model.apm_base = 0x1200;
    const unsigned int reads = model.port_reads;
    CHECK(oaktrail_sleep_ports(&owner.dev, false, &unknown) == -ENODEV && unknown);
    unknown = false;
    model.apm_base = Q550_APM_BASE;
    model.config_error = true;
    CHECK(oaktrail_sleep_ports(&owner.dev, true, &unknown) == -EIO && unknown);
    CHECK(model.port_reads == reads && !model.port_writes && !steps);
}

/* After S3: video islands the PUnit returned on go off again (bounded); off
 * ones are not written; a stalled or unreadable status is unknown. */
static void ports_after_resume(void)
{
    bool unknown = false;
    reset(true);
    load();
    model.apm_status = VIDEO;
    CHECK(!oaktrail_sleep_ports(&owner.dev, true, &unknown) && !unknown);
    CHECK(!model.port_writes && model.infos == 1);
    model.apm_status = 0;
    model.apm_cmd = 0x40;
    CHECK(!oaktrail_sleep_ports(&owner.dev, true, &unknown) && !unknown);
    CHECK(model.port_writes == 1 && model.apm_cmd == (0x40 | VIDEO) && model.infos == 3);
    CHECK((model.apm_status & VIDEO) == VIDEO);
    model.apm_status = 0;
    model.stall_port = true;
    CHECK(oaktrail_sleep_ports(&owner.dev, true, &unknown) == -ETIMEDOUT && unknown);
    unknown = false;
    model.ospm_status = U32_MAX;
    const unsigned int writes = model.port_writes;
    CHECK(oaktrail_sleep_ports(&owner.dev, true, &unknown) == -EIO && unknown);
    CHECK(model.port_writes == writes && !steps && !model.clock_writes);
}

/* What a system sleep has to bring back for pipe A and its panel, besides the palette. */
static const u32 kept_registers[] = {
    DSPARB,          DSPFW1,           DSPFW2,      DSPFW3,       DSPFW4,         DSPFW5,
    DSPFW6,          DSPCHICKENBIT,    PIPEACONF,   PIPEASRC,     MRST_FPA0,      MRST_FPA1,
    MRST_DPLL_A,     HTOTAL_A,         HBLANK_A,    HSYNC_A,      VTOTAL_A,       VBLANK_A,
    VSYNC_A,         BCLRPAT_A,        DSPACNTR,    DSPASTRIDE,   DSPASURF,       DSPALINOFF,
    DSPATILEOFF,     CURACNTR,         CURABASE,    CURAPOS,      MRST_PERF_MODE, PP_CONTROL,
    PFIT_PGM_RATIOS, PFIT_AUTO_RATIOS, BLC_PWM_CTL, BLC_PWM_CTL2, LVDS,           PFIT_CONTROL,
    LVDSPP_ON,       LVDSPP_OFF,       PP_CYCLE,
};
#define KEPT (sizeof(kept_registers) / sizeof(kept_registers[0]))
static u32 kept[KEPT];

static u32 palette_entry(unsigned int i)
{
    return 0x01000000U + i * 0x010101U;
}

/* Every register its own value, on top of the state reset() gave it. */
static void registers_fill(void)
{
    for (unsigned int i = 0; i < KEPT; i++) {
        FIELD(kept_registers[i]) |= (i + 1) << 20;
        kept[i] = FIELD(kept_registers[i]);
        for (unsigned int j = 0; j < i; j++)
            CHECK(kept[j] != kept[i]);
    }
    for (unsigned int i = 0; i < 256; i++)
        FIELD(PALETTE_A + i * 4) = palette_entry(i);
}

static void registers_restored(void)
{
    for (unsigned int i = 0; i < KEPT; i++)
        CHECK(FIELD(kept_registers[i]) == kept[i]);
    for (unsigned int i = 0; i < 256; i++)
        CHECK(FIELD(PALETTE_A + i * 4) == palette_entry(i));
    CHECK(FIELD(VGACNTRL) == 0x80000000U);
}

/* The step after START that wrote REG, its only one. */
static unsigned int write_step(unsigned int start, u32 reg)
{
    unsigned int found = steps;

    for (unsigned int i = start; i < steps; i++)
        if (order[i] == reg) {
            CHECK(found == steps);
            found = i;
        }
    CHECK(found < steps);
    return found;
}

/* The pipe starts on its running PLL with its mode set, the plane on the running pipe, and the
 * surface, which latches the plane's registers, goes out last. */
static void restore_order(unsigned int start)
{
    static const u32 before_pipe[] = {HTOTAL_A, HBLANK_A, HSYNC_A, VTOTAL_A,
                                      VBLANK_A, VSYNC_A,  PIPEASRC};
    static const u32 before_plane[] = {DSPALINOFF, DSPASTRIDE, DSPATILEOFF};
    const unsigned int pll = write_step(start, MRST_DPLL_A), pipe = write_step(start, PIPEACONF),
                       plane = write_step(start, DSPACNTR);

    CHECK(write_step(start, MRST_FPA0) < pll && write_step(start, MRST_FPA1) < pll);
    for (unsigned int i = 0; i < sizeof(before_pipe) / sizeof(before_pipe[0]); i++)
        CHECK(pll < write_step(start, before_pipe[i]) && write_step(start, before_pipe[i]) < pipe);
    for (unsigned int i = 0; i < sizeof(before_plane) / sizeof(before_plane[0]); i++)
        CHECK(write_step(start, before_plane[i]) < plane);
    CHECK(pipe < plane && plane < write_step(start, DSPASURF));
}

static void panel_cycle(bool on)
{
    bool unknown = false;
    reset(on);
    registers_fill();
    oaktrail_power_bases(&owner.dev);
    model.apm_status = VIDEO;
    CHECK(!oaktrail_sleep_ports(&owner.dev, false, &unknown));
    CHECK(!oaktrail_save_display_registers(&owner.dev) && !steps && !model.port_writes);
    /* The display island's off request is written whole, as the vendor's. */
    CHECK(!oaktrail_power_down(&owner.dev) && model.ospm_cmd == PSB_PWRGT_DISPLAY_MASK);
    CHECK(order[0] == BACKLIGHT_OFF_EVENT && !model.backlight_lit);
    if (on)
        CHECK(order[1] == PP_CONTROL);
    const unsigned int plane = on ? 2 : 1;
    CHECK(steps == plane + 4);
    CHECK(order[plane] == DSPACNTR && order[plane + 1] == DSPASURF &&
          order[plane + 2] == PIPEACONF && order[plane + 3] == MRST_DPLL_A);
    CHECK(!oaktrail_power_up(&owner.dev) && !model.ospm_cmd);
    /* The island alone (the overlay's cycle): no panel or pipe step, the off
     * request still whole. */
    const unsigned int blanked = steps;
    model.ospm_cmd = 0x30;
    CHECK(!oaktrail_display_island(&owner.dev, false) && model.ospm_cmd == PSB_PWRGT_DISPLAY_MASK);
    model.ospm_cmd = 0x30;
    CHECK(!oaktrail_display_island(&owner.dev, true) && model.ospm_cmd == 0x30);
    model.ospm_cmd = 0;
    CHECK(steps == blanked);
    model.backlight_lit = true;
    CHECK(!oaktrail_sleep_blank(&owner.dev) && steps == plane + 5);
    CHECK(order[steps - 1] == BACKLIGHT_OFF_EVENT && !model.backlight_lit);
    if (on) {
        const unsigned int firmware = steps;
        FIELD(PP_CONTROL) = POWER_TARGET_ON;
        FIELD(PP_STATUS) = PP_ON | PP_READY;
        FIELD(PIPEACONF) = PIPEACONF_ENABLE;
        FIELD(DSPACNTR) = DISPLAY_PLANE_ENABLE;
        FIELD(DSPASURF) = 0x30000;
        CHECK(!oaktrail_sleep_blank(&owner.dev) && steps == firmware + 6);
        CHECK(order[firmware] == BACKLIGHT_OFF_EVENT && !FIELD(DSPASURF));
    }
    const unsigned int restore = steps;
    CHECK(!oaktrail_restore_display_registers(&owner.dev));
    CHECK(owner.is_lvds_on == on);
    restore_order(restore);
    registers_restored();
    CHECK(model.backlight_lit == on);
    CHECK(order[steps - 1] == (on ? BACKLIGHT_ON_EVENT : PP_CONTROL));
    /* Off and on for sleep, off and on alone. */
    CHECK(!model.clock_writes && model.port_writes == 4);
}

/* Pipe B lit by a kernel booted before this one's image came back: stopped and
 * verified, with pipe A lit or off; one that stays on fails the resume. */
static void pipe_b_left_lit(bool pipe_a_lit)
{
    reset(true);
    if (!pipe_a_lit) {
        FIELD(PP_STATUS) = PP_READY;
        FIELD(DSPACNTR) = FIELD(PIPEACONF) = FIELD(MRST_DPLL_A) = 0;
    }
    CHECK(!oaktrail_sleep_blank(&owner.dev) && !model.pipe_b_stops && !model.infos);
    reset(true);
    if (!pipe_a_lit) {
        FIELD(PP_STATUS) = PP_READY;
        FIELD(DSPACNTR) = FIELD(PIPEACONF) = FIELD(MRST_DPLL_A) = 0;
    }
    FIELD(PIPEBCONF) = PIPEBCONF_ENABLE;
    CHECK(!oaktrail_sleep_blank(&owner.dev) && model.pipe_b_stops == 1 && model.infos == 1);
    CHECK(!strcmp(model.line, "Pipe B left lit (PIPEBCONF 0x80000000): stopped\n"));
    FIELD(PIPEBCONF) = PIPEBCONF_ENABLE;
    model.pipe_b_stuck = true;
    CHECK(oaktrail_sleep_blank(&owner.dev) == -EIO && model.pipe_b_stops == 2);
    const unsigned int before = steps;
    FIELD(PIPEBCONF) = U32_MAX;
    CHECK(oaktrail_sleep_blank(&owner.dev) == -EIO && model.pipe_b_stops == 2 && steps == before);
}

/* Another board without an LVDS panel: no panel sequence and no backlight; a
 * pipe A the firmware lit is stopped with the Q550's writes and stays off at
 * resume, where only the arbitration, the VGA plane and the performance mode are
 * restored. With a panel, the Q550's cycle at its own ports. */
static void other_board_cycle(bool lvds, bool pipe_a_lit)
{
    bool unknown = false;
    reset(true);
    other_board(lvds, pipe_a_lit);
    load();
    model.apm_status = VIDEO;
    CHECK(!oaktrail_sleep_ports(&owner.dev, false, &unknown) && !unknown);
    CHECK(model.port_reads == 2 && !model.port_writes);
    CHECK(!oaktrail_save_display_registers(&owner.dev) && !steps);
    CHECK(!oaktrail_power_down(&owner.dev) && model.ospm_cmd == PSB_PWRGT_DISPLAY_MASK);
    CHECK(strstr(model.line, "System sleep: Oak Trail islands APM_STS"));
    CHECK(!oaktrail_power_up(&owner.dev) && !model.ospm_cmd);
    CHECK(!oaktrail_sleep_ports(&owner.dev, true, &unknown) && !unknown);
    if (lvds) {
        CHECK(order[0] == BACKLIGHT_OFF_EVENT && order[1] == PP_CONTROL && steps == 6);
    } else {
        CHECK(steps == (pipe_a_lit ? 4u : 0u));
        if (pipe_a_lit)
            CHECK(order[0] == DSPACNTR && order[1] == DSPASURF && order[2] == PIPEACONF &&
                  order[3] == MRST_DPLL_A);
    }
    const unsigned int restore = steps;
    CHECK(!oaktrail_restore_display_registers(&owner.dev));
    if (lvds) {
        CHECK(owner.is_lvds_on && model.backlight_lit && order[steps - 1] == BACKLIGHT_ON_EVENT);
        CHECK(FIELD(DSPASURF) == 0x10000);
    } else {
        const u32 written[] = {DSPARB, DSPFW1, DSPFW2,        DSPFW3,   DSPFW4,
                               DSPFW5, DSPFW6, DSPCHICKENBIT, VGACNTRL, MRST_PERF_MODE};
        CHECK(steps - restore == sizeof(written) / sizeof(written[0]));
        for (unsigned int i = 0; i < sizeof(written) / sizeof(written[0]); i++)
            CHECK(order[restore + i] == written[i]);
        CHECK(!owner.is_lvds_on && !model.backlight_lit);
        CHECK(!(FIELD(PIPEACONF) & PIPEACONF_ENABLE) && !(FIELD(DSPACNTR) & DISPLAY_PLANE_ENABLE));
        CHECK(!(FIELD(PP_CONTROL) & POWER_TARGET_ON));
    }
    CHECK(model.port_writes == 2 && !model.clock_writes);
}

static void save_unreadable(void)
{
    const u32 registers[] = {PIPEBCONF, PIPEACONF, DSPACNTR, MRST_DPLL_A, DSPASURF, PP_CONTROL};
    for (unsigned int i = 0; i < sizeof(registers) / sizeof(registers[0]); i++) {
        reset(true);
        FIELD(registers[i]) = U32_MAX;
        CHECK(oaktrail_save_display_registers(&owner.dev) == -EIO);
        CHECK(!steps && !model.port_writes);
    }
    reset(true);
    FIELD(PIPEBCONF) = (u32)PIPEBCONF_ENABLE;
    CHECK(oaktrail_save_display_registers(&owner.dev) == -EOPNOTSUPP && !steps);
    /* The loader of an image stops it instead, and refuses one that stays lit. */
    loading_image = true;
    CHECK(!oaktrail_save_display_registers(&owner.dev) && model.pipe_b_stops == 1 && !steps);
    FIELD(PIPEBCONF) = (u32)PIPEBCONF_ENABLE;
    model.pipe_b_stuck = true;
    CHECK(oaktrail_save_display_registers(&owner.dev) == -EOPNOTSUPP && !steps);
    loading_image = false;
}

/* Every wait is bounded and an all-ones status is unknown, not a state. The
 * graphics island the idle power-down already cut is not written again. */
static void power_failures(void)
{
    reset(true);
    oaktrail_power_bases(&owner.dev);
    FIELD(PP_STATUS) = U32_MAX;
    CHECK(oaktrail_power_down(&owner.dev) == -EIO && !model.port_writes && !steps);
    FIELD(PP_STATUS) = PP_ON;
    model.stall_panel = true;
    CHECK(oaktrail_power_down(&owner.dev) == -ETIMEDOUT && !model.port_writes && steps == 2);
    CHECK(FIELD(DSPASURF) == 0x10000 && FIELD(PIPEACONF));
    model.stall_panel = false;
    model.stall_port = true;
    CHECK(oaktrail_power_down(&owner.dev) == -ETIMEDOUT && model.port_writes == 1);
    CHECK(oaktrail_sgx_power(&owner.dev, false) == -ETIMEDOUT && model.port_writes == 2);
    model.apm_status = PSB_PWRGT_GFX_MASK | VIDEO;
    CHECK(!oaktrail_sgx_power(&owner.dev, false) && model.port_writes == 2);
    model.apm_status = U32_MAX;
    CHECK(oaktrail_sgx_power(&owner.dev, false) == -EIO && model.port_writes == 2);
    CHECK(oaktrail_sgx_power(&owner.dev, true) == -EIO && !model.clock_writes);
    model.stall_port = false;
    /* Every graphics island change under the islands' lock (the overlay's
     * display island cycle holds it). */
    unsigned int taken = owner.poulsback_island_lock.taken;
    CHECK(!oaktrail_sgx_power(&owner.dev, true) && model.clock_writes == 1);
    /* Poulsbo's power-on CLKGATECTL, every unit's clock on, then its posted read;
     * CLKGATECTLOVR keeps what the firmware left. */
    CHECK(owner.poulsback_island_lock.taken == taken + 1 && !owner.poulsback_island_lock.held);
    CHECK(!(model.apm_status & PSB_PWRGT_GFX_MASK));
    model.ospm_status = U32_MAX;
    model.stall_port = true;
    CHECK(oaktrail_power_up(&owner.dev) == -EIO);
    model.ospm_cmd = U32_MAX;
    const unsigned int writes = model.port_writes;
    CHECK(oaktrail_power_up(&owner.dev) == -EIO && model.port_writes == writes);
    owner.ospm_base = 0;
    const unsigned int reads = model.port_reads;
    CHECK(oaktrail_power_up(&owner.dev) == -ENODEV && model.port_reads == reads);
    CHECK(oaktrail_power_down(&owner.dev) == -ENODEV && model.port_reads == reads);
}

/* The video decoder's island switches alone, under the islands' lock; a unit without the
 * PUnit's port is left as it is. */
static void video_island(void)
{
    reset(true);
    oaktrail_power_bases(&owner.dev);
    const u32 others = model.apm_cmd & ~PSB_PWRGT_VID_DEC_MASK;
    const unsigned int taken = owner.poulsback_island_lock.taken;
    CHECK(!oaktrail_msvdx_power(&owner.dev, false) &&
          model.apm_cmd == (others | PSB_PWRGT_VID_DEC_MASK));
    CHECK(!oaktrail_msvdx_power(&owner.dev, true) && model.apm_cmd == others);
    CHECK(owner.poulsback_island_lock.taken == taken + 2 && !owner.poulsback_island_lock.held);
    model.stall_port = true;
    CHECK(oaktrail_msvdx_power(&owner.dev, false) == -ETIMEDOUT);
    owner.apm_base = 0;
    const unsigned int writes = model.port_writes;
    CHECK(!oaktrail_msvdx_power(&owner.dev, true) && model.port_writes == writes);
}

/* The load turns the SGX unit's clocks on and records which islands the firmware left off (a set
 * status bit) before it cuts the video ones. The teardown powers those again unless both were off,
 * and the graphics island, which the engine's sleep may have cut, unless it was off too. A status
 * of all ones is unknown: at load the islands count as on, at the teardown graphics stays. */
static void islands_load_to_teardown(void)
{
    static const u32 loads[] = {0, PSB_PWRGT_VID_ENC_MASK, VIDEO};
    for (unsigned int i = 0; i < sizeof(loads) / sizeof(loads[0]); i++) {
        reset(true);
        model.apm_status = loads[i];
        model.apm_cmd = 0x700 | loads[i];
        oaktrail_init_pm(&owner.dev);
        CHECK(owner.apm_sts_load == loads[i] && model.apm_status == VIDEO && !model.warns);
        CHECK(model.clock_writes == 1);
        model.apm_status |= PSB_PWRGT_GFX_MASK;
        model.apm_cmd |= PSB_PWRGT_GFX_MASK;
        model.hdmi_teardowns = model.gmbus_teardowns = 0;
        oaktrail_teardown(&owner.dev);
        CHECK(model.apm_status == (loads[i] == VIDEO ? VIDEO : 0));
        CHECK((model.apm_cmd & ~APM_ISLANDS) == 0x700 && !model.warns);
        CHECK(model.hdmi_teardowns == 1 && model.gmbus_teardowns == 1);
    }
    static const struct {
        u32 load, status, after;
    } teardowns[] = {
        {PSB_PWRGT_GFX_MASK | VIDEO, PSB_PWRGT_GFX_MASK | VIDEO, PSB_PWRGT_GFX_MASK | VIDEO},
        {PSB_PWRGT_GFX_MASK, PSB_PWRGT_GFX_MASK | VIDEO, PSB_PWRGT_GFX_MASK},
        {U32_MAX, PSB_PWRGT_GFX_MASK | VIDEO, 0},
        {VIDEO, U32_MAX, U32_MAX},
    };
    for (unsigned int i = 0; i < sizeof(teardowns) / sizeof(teardowns[0]); i++) {
        reset(true);
        oaktrail_power_bases(&owner.dev);
        owner.apm_sts_load = teardowns[i].load;
        model.apm_status = teardowns[i].status;
        model.apm_cmd = 0x700 | (teardowns[i].status & APM_ISLANDS);
        oaktrail_teardown(&owner.dev);
        CHECK(model.apm_status == teardowns[i].after && !model.warns);
    }
    /* No usable ports: no island is touched, the rest is still torn down. */
    reset(true);
    model.apm_base = 0;
    oaktrail_init_pm(&owner.dev);
    CHECK(owner.apm_sts_load == U32_MAX && !owner.apm_base);
    model.hdmi_teardowns = model.gmbus_teardowns = 0;
    oaktrail_teardown(&owner.dev);
    CHECK(!model.port_writes && model.hdmi_teardowns == 1 && model.gmbus_teardowns == 1);
}

/* The panel's backlight goes through the firmware's method, else through the PWM the driver
 * registered, else it is left as it is. */
static void backlight_switch(void)
{
    reset(true);
    model.pwm_switches = 0;
    owner.backlight_device = &owner;
    oaktrail_lvds_bl_power(&owner.dev, false);
    CHECK(!model.backlight_lit && !model.pwm_switches);
    model.dsm_fail = true;
    oaktrail_lvds_bl_power(&owner.dev, true);
    CHECK(model.backlight_lit && model.pwm_switches == 1);
    oaktrail_lvds_bl_power(&owner.dev, false);
    CHECK(!model.backlight_lit && model.pwm_switches == 2);
    owner.backlight_device = NULL;
    oaktrail_lvds_bl_power(&owner.dev, true);
    CHECK(!model.backlight_lit && model.pwm_switches == 2);
}

/* Without the backlight method the panel sequence still runs. */
static void backlight_dsm_missing(void)
{
    reset(true);
    oaktrail_power_bases(&owner.dev);
    CHECK(!oaktrail_save_display_registers(&owner.dev));
    model.dsm_fail = true;
    CHECK(!oaktrail_power_down(&owner.dev) && model.backlight_lit);
    CHECK(!oaktrail_power_up(&owner.dev));
    CHECK(!oaktrail_restore_display_registers(&owner.dev) && owner.is_lvds_on);
}

static void panel_restore_failure(bool unreadable)
{
    reset(true);
    oaktrail_power_bases(&owner.dev);
    CHECK(!oaktrail_save_display_registers(&owner.dev));
    CHECK(!oaktrail_power_down(&owner.dev));
    CHECK(!oaktrail_power_up(&owner.dev));
    model.stall_panel = true;
    if (unreadable)
        FIELD(PP_STATUS) = U32_MAX;
    CHECK(oaktrail_restore_display_registers(&owner.dev) == (unreadable ? -EIO : -ETIMEDOUT));
    CHECK(order[steps - 1] == PP_CONTROL);
    CHECK(!model.clock_writes);
}

/* The LVDS DPMS power step: the panel recorded on and its backlight lit only
 * once the sequencer reached on; a stalled or all-ones status leaves both as
 * they were. */
static void lvds_set_power(void)
{
    reset(false);
    owner.ops = &lvds_ops;
    model.backlight_lit = false;
    oaktrail_lvds_set_power(&owner.dev, NULL, true);
    CHECK(owner.is_lvds_on && model.backlight_lit);
    oaktrail_lvds_set_power(&owner.dev, NULL, false);
    CHECK(!owner.is_lvds_on && !model.backlight_lit);
    model.stall_panel = true;
    oaktrail_lvds_set_power(&owner.dev, NULL, true);
    CHECK(!owner.is_lvds_on && !model.backlight_lit);
    model.stall_panel = false;
    model.panel_steps = 0;
    FIELD(PP_STATUS) = U32_MAX;
    oaktrail_lvds_set_power(&owner.dev, NULL, true);
    CHECK(!owner.is_lvds_on && !model.backlight_lit);
    /* An off whose sequencer stalls: the backlight is already off, so the
     * panel is recorded off (a brightness write must not relight it). */
    FIELD(PP_STATUS) = 0;
    model.panel_steps = 0;
    oaktrail_lvds_set_power(&owner.dev, NULL, true);
    CHECK(owner.is_lvds_on && model.backlight_lit);
    model.stall_panel = true;
    oaktrail_lvds_set_power(&owner.dev, NULL, false);
    CHECK(!owner.is_lvds_on && !model.backlight_lit);
    model.stall_panel = false;
    /* HW-TNC-006: on 4108 each power-target write comes after the unlock word
     * and before power down on reset, three PP_CONTROL writes in a row. */
    for (int on = 1; on >= 0; on--) {
        reset(false);
        gfx.device = 0x4108;
        owner.ops = &lvds_ops;
        oaktrail_lvds_set_power(&owner.dev, NULL, on);
        CHECK(owner.is_lvds_on == on && model.backlight_lit == on);
        unsigned int first = on ? 0 : 1; /* off: the backlight goes off first */
        CHECK(order[first] == PP_CONTROL && order[first + 1] == PP_CONTROL &&
              order[first + 2] == PP_CONTROL);
        CHECK(FIELD(PP_CONTROL) ==
              (TNC_PANEL_UNLOCK | (on ? POWER_TARGET_ON : 0) | POWER_DOWN_ON_RESET));
    }
    owner.ops = NULL;
}

/* HW-TNC-003: Tunnel Creek's core clock comes from the fuse word's SKU, read
 * over the host bridge's message port alone (unit 0x81, register 9, all byte
 * lanes); an unsourced SKU or a config error refuses before any other setup. */
static void tnc_fuse_core_clock(void)
{
    static const struct {
        u32 fuse;
        int ret;
        unsigned int mhz;
    } cases[] = {
        {0x00300000U, 0, 200},     {0x00001000U, 0, 100},     {0x00702000U, 0, 166},
        {0x00003000U, -ENODEV, 0}, {0x00004000U, -ENODEV, 0}, {0x00777000U, -ENODEV, 0},
    };
    unsigned int i;
    for (i = 0; i <= ARRAY_SIZE(cases); i++) {
        reset(false);
        gfx.device = 0x4108;
        host_bridge.device = 0x4114;
        model.fuse = i < ARRAY_SIZE(cases) ? cases[i].fuse : 0;
        model.config_error = i == ARRAY_SIZE(cases);
        model.bios_calls = 0;
        CHECK(tnc_chip_setup(&owner.dev) == (i < ARRAY_SIZE(cases) ? cases[i].ret : -EIO));
        CHECK(model.selector == 0xd08109f0U && !model.cfg_locked);
        CHECK(model.config_ops == (i < ARRAY_SIZE(cases) ? 2U : 1U));
        CHECK(!steps && !model.port_reads && !model.port_writes && !model.clock_writes);
        if (i < ARRAY_SIZE(cases) && !cases[i].ret) {
            CHECK(owner.core_freq == cases[i].mhz);
            CHECK(owner.regmap == oaktrail_regmap && model.bios_calls == 2 && model.infos == 1);
            CHECK(!model.gmbus_setups && !model.warns); /* no device 3 */
        } else {
            CHECK(!owner.core_freq && !owner.regmap && !model.bios_calls && !model.infos);
        }
    }
    /* Only on a Tunnel Creek host bridge (4114, the ULP parts' 4115): any other refuses
     * before the message port is written. */
    static const struct {
        u16 vendor, device;
        int ret;
    } bridges[] = {{0x8086, 0x4115, 0}, {0x8086, 0x4110, -ENODEV}, {0x1022, 0x4114, -ENODEV}};
    for (i = 0; i < ARRAY_SIZE(bridges); i++) {
        reset(false);
        gfx.device = 0x4108;
        host_bridge.vendor = bridges[i].vendor;
        host_bridge.device = bridges[i].device;
        model.fuse = 0x00300000U;
        model.bios_calls = 0;
        CHECK(tnc_chip_setup(&owner.dev) == bridges[i].ret);
        CHECK(model.config_ops == (bridges[i].ret ? 0U : 2U) && !model.cfg_locked);
    }
}

/* HW-TNC-006: the port word: the firmware's bits in
 * 0x3e007803 (pipe B select dropped), port, A pairs, SPWG order, a
 * polarity bit per active-low sync, no border bit, 18 bits dithered unless the
 * panel reports 8 bits per colour (A3 pair; the firmware's dither bit kept). */
static void tnc_lvds_port_word(void)
{
    static const struct {
        u32 firmware, flags;
        unsigned int bpc;
        u32 port;
    } cases[] = {
        {0, DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC, 0, 0x83300300U},
        {0, DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC, 6, 0x83300300U},
        {0xffffffffU, DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC, 0, 0xbf307b03U},
        {LVDS_PIPEB_SELECT, DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC, 0, 0x83000300U},
        {0, DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC, 8, 0x812003c0U},
        {MRST_PANEL_8TO6_DITHER_ENABLE, DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC, 8,
         0x833003c0U},
        {0, DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_PVSYNC, 0, 0x83100300U},
    };
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(cases); i++)
        CHECK(tnc_lvds_port(cases[i].firmware, cases[i].flags, cases[i].bpc) == cases[i].port);
}

/* HW-TNC-004: device 3 is the second display function only as 8086:8182 with its registers
 * assigned; any other goes back. Its setup's error ends the chip's. */
static void tnc_second_function(void)
{
    static const struct {
        u16 vendor, device;
        unsigned long start, bytes;
        bool taken;
    } cases[] = {
        {0x8086, 0x8182, 0xd0000000UL, SZ_1M, true},  {0x8086, 0x8183, 0xd0000000UL, SZ_1M, false},
        {0x1022, 0x8182, 0xd0000000UL, SZ_1M, false}, {0x8086, 0x8182, 0, SZ_1M, false},
        {0x8086, 0x8182, 0xd0000000UL, 0, false},     {0, 0, 0, 0, false},
    };
    for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
        reset(false);
        gfx.device = 0x4108;
        host_bridge.device = 0x4114;
        device3 = (struct pci_dev){.vendor = cases[i].vendor,
                                   .device = cases[i].device,
                                   .bar_start = {cases[i].start},
                                   .bar_bytes = {cases[i].bytes}};
        model.fuse = 0x00300000U;
        model.bios_calls = model.gmbus_setups = 0;
        CHECK(tnc_chip_setup(&owner.dev) == 0);
        CHECK(owner.aux_pdev == (cases[i].taken ? &device3 : NULL));
        CHECK(model.gmbus_setups == cases[i].taken);
        CHECK(model.device3_puts == (cases[i].vendor && !cases[i].taken));
    }
    reset(false);
    model.bios_calls = 0;
    model.aux_error = -ENOMEM;
    CHECK(tnc_chip_setup(&owner.dev) == -ENOMEM && !model.config_ops && !model.bios_calls);
    model.aux_error = 0;
}

/* HW-TNC-008: with device 3 mapped, its GMBUS after the BIOS readers; a failure warns and still
 * binds. The chip's teardown ends that bus and nothing of Oak Trail's. */
static void tnc_gmbus_setup(void)
{
    int error;
    for (error = 0; error >= -12; error -= 12) {
        reset(false);
        gfx.device = 0x4108;
        host_bridge.device = 0x4114;
        device3 = (struct pci_dev){
            .vendor = 0x8086, .device = 0x8182, .bar_start = {0xd0000000UL}, .bar_bytes = {SZ_1M}};
        model.fuse = 0x00300000U;
        model.bios_calls = model.gmbus_setups = model.warns = 0;
        model.gmbus_error = error;
        CHECK(tnc_chip_setup(&owner.dev) == 0 && owner.core_freq == 200);
        CHECK(model.gmbus_setups == 1);
        CHECK(model.warns == (error ? 1U : 0U));
        model.gmbus_error = 0;
        model.hdmi_teardowns = model.gmbus_teardowns = 0;
        tnc_chip_teardown(&owner.dev);
        CHECK(model.gmbus_teardowns == 1 && !model.hdmi_teardowns && !model.port_writes);
    }
}

int main(void)
{
    tnc_fuse_core_clock();
    tnc_second_function();
    tnc_gmbus_setup();
    tnc_lvds_port_word();
    admission();
    memory_layout();
    ports_before_sleep();
    ports_after_resume();
    pipe_b_left_lit(true);
    pipe_b_left_lit(false);
    panel_cycle(false);
    panel_cycle(true);
    other_board_cycle(true, false);
    other_board_cycle(false, false);
    other_board_cycle(false, true);
    save_unreadable();
    power_failures();
    video_island();
    islands_load_to_teardown();
    backlight_switch();
    backlight_dsm_missing();
    panel_restore_failure(false);
    panel_restore_failure(true);
    lvds_set_power();
    printf("oaktrail-pm: %u checks\n", checks);
    return 0;
}
