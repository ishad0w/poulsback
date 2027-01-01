// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `hdmi` host suite's CPU stand-ins for the kernel, DRM and gma500 calls of
 * poulsback_hdmi.c. Four register models sit behind ioread32/iowrite32 and
 * REG_READ/REG_WRITE: the HDMI function's BAR 0 (HISR write 1 to clear, HSR's
 * hotplug level, HDMI_VIDEO), its audio unit behind BAR 1's index and data pair
 * (AUD_CNTL_ST with its ELD size and write pointer, the ELD buffer the codec
 * reads), the SCU's IPC window (busy on request, so that the release never goes
 * out) and the GPU's display registers (pipe B's frame counter moves only while
 * the output runs: PIPEBCONF on and HDMI_VIDEO's enable set, HW-GMA600-013).
 * Locks are flags that refuse to be taken twice; work is recorded for the suite
 * to run; time is a counter the sleeps advance. The DRM probe calls the
 * connector's get_modes with the suite's sink, whose EDID gives its ELD. Every
 * name follows the kernel's; the errsite, DDC and mode headers are the real
 * ones (plain values outside Kbuild). */
#ifndef HDMI_KERNEL_MOCKS_H
#define HDMI_KERNEL_MOCKS_H
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64;
typedef long long s64;
typedef int64_t ktime_t;
#include <sys/types.h> /* ssize_t */

#define __iomem
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define GFP_KERNEL 0
#define PAGE_SIZE 4096u
#define MAX_ELD_BYTES 128

/* Error and warning lines are counted, debug lines dropped. */
static int mock_errors, mock_warnings;
static inline void mock_log(const void *dev, int *count, const char *fmt, ...)
{
    (void)dev, (void)fmt;
    if (count)
        (*count)++;
}
#define drm_err(dev, ...) mock_log(dev, &mock_errors, __VA_ARGS__)
#define drm_warn(dev, ...) mock_log(dev, &mock_warnings, __VA_ARGS__)
#define drm_dbg_kms(dev, ...) mock_log(dev, NULL, __VA_ARGS__)

/* Locks: taken twice is a deadlock, released unheld is unbalanced. */
static int mock_deadlocks, mock_unbalanced;
struct mutex {
    bool held;
    unsigned int takes;
};
typedef struct {
    bool held;
} spinlock_t;
static inline void mock_take(bool *held)
{
    if (*held)
        mock_deadlocks++;
    *held = true;
}
static inline void mock_drop(bool *held)
{
    if (!*held)
        mock_unbalanced++;
    *held = false;
}
#define mutex_init(m) ((m)->held = false)
#define mutex_lock(m) ((m)->takes++, mock_take(&(m)->held))
#define mutex_unlock(m) mock_drop(&(m)->held)
#define spin_lock_init(l) ((l)->held = false)
#define spin_lock(l) mock_take(&(l)->held)
#define spin_unlock(l) mock_drop(&(l)->held)
#define spin_lock_irqsave(l, f) ((void)(f), mock_take(&(l)->held))
#define spin_unlock_irqrestore(l, f) ((void)(f), mock_drop(&(l)->held))

/* Time: the sleeps advance it; nothing really waits. */
static u64 mock_now_us;
static inline void udelay(unsigned long us)
{
    mock_now_us += us;
}
static inline void fsleep(unsigned long us)
{
    mock_now_us += us;
}
static inline void usleep_range(unsigned long min_us, unsigned long max_us)
{
    (void)max_us;
    mock_now_us += min_us;
}
static inline ktime_t ktime_get(void)
{
    return (ktime_t)(mock_now_us * 1000);
}
static inline ktime_t ktime_add_ms(ktime_t t, u64 ms)
{
    return t + (ktime_t)(ms * 1000000);
}
static inline bool ktime_before(ktime_t a, ktime_t b)
{
    return a < b;
}
static inline unsigned long msecs_to_jiffies(unsigned int ms)
{
    return ms;
}

/* Work: queued items are recorded; the suite runs them. A work the suite
 * marks running is one blocked inside its function (on a lock the caller
 * holds): a sync cancel of it would wait forever, so it is counted. */
struct work_struct {
    void (*func)(struct work_struct *);
    bool queued, running;
};
static int mock_sync_cancel_blocked;
#define WORK_BUSY_PENDING 1u
#define WORK_BUSY_RUNNING 2u
struct delayed_work {
    struct work_struct work;
};
#define INIT_WORK(w, f) ((w)->func = (f), (w)->queued = (w)->running = false)
#define INIT_DELAYED_WORK(w, f) INIT_WORK(&(w)->work, f)
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
static inline bool schedule_work(struct work_struct *w)
{
    bool was = w->queued;
    w->queued = true;
    return !was;
}
static inline bool schedule_delayed_work(struct delayed_work *w, unsigned long delay)
{
    (void)delay;
    return schedule_work(&w->work);
}
static inline bool cancel_work(struct work_struct *w)
{
    bool was = w->queued;
    w->queued = false;
    return was;
}
static inline bool cancel_work_sync(struct work_struct *w)
{
    if (w->running)
        mock_sync_cancel_blocked++;
    return cancel_work(w);
}
static inline void mock_run(struct work_struct *w)
{
    if (w->queued) {
        w->queued = false;
        w->func(w);
    }
}
static inline bool flush_work(struct work_struct *w)
{
    bool was = w->queued;
    mock_run(w);
    return was;
}
static inline unsigned int work_busy(struct work_struct *w)
{
    return (w->queued ? WORK_BUSY_PENDING : 0) | (w->running ? WORK_BUSY_RUNNING : 0);
}
static inline bool cancel_delayed_work_sync(struct delayed_work *w)
{
    return cancel_work_sync(&w->work);
}

/* Modules, allocations and the PCI function. */
struct module;
#define THIS_MODULE ((struct module *)0)
static int mock_module_refs;
#define __module_get(m) ((void)(m), mock_module_refs++)
static int mock_allocs;
static inline void kfree(const void *p)
{
    if (p)
        mock_allocs--;
    free((void *)p);
}
struct device {
    void *parent;
};
struct pci_dev {
    struct device dev;
    unsigned int irq;
    int enabled, refs;
    /* The command word (config space): its INTx disable, bit 10. */
    uint16_t command;
    int intx_writes;
};
#define PCI_COMMAND 0x04
#define PCI_COMMAND_INTX_DISABLE 0x400
#ifndef U16_MAX
#define U16_MAX 0xffffu
#endif
static inline int pci_read_config_word(struct pci_dev *p, int where, uint16_t *val)
{
    *val = where == PCI_COMMAND ? p->command : 0;
    return 0;
}
static inline void pci_intx(struct pci_dev *p, int enable)
{
    uint16_t cmd =
        enable ? p->command & ~PCI_COMMAND_INTX_DISABLE : p->command | PCI_COMMAND_INTX_DISABLE;

    if (cmd != p->command) {
        p->command = cmd;
        p->intx_writes++;
    }
}
#define PCI_VENDOR_ID_INTEL 0x8086
#define IORESOURCE_IO 0x100u
static struct pci_dev mock_pdev;
static bool mock_no_function;
static inline struct pci_dev *pci_get_device(unsigned int vendor, unsigned int device,
                                             struct pci_dev *from)
{
    (void)vendor, (void)device, (void)from;
    if (mock_no_function)
        return NULL;
    mock_pdev.refs++;
    return &mock_pdev;
}
static inline void pci_dev_put(struct pci_dev *p)
{
    p->refs--;
}
static int mock_pci_enable_ret;
static inline int pci_enable_device(struct pci_dev *p)
{
    p->enabled += !mock_pci_enable_ret;
    return mock_pci_enable_ret;
}
static inline void pci_disable_device(struct pci_dev *p)
{
    p->enabled--;
}
static inline unsigned long pci_resource_flags(struct pci_dev *p, int bar)
{
    (void)p;
    return bar == 1 ? IORESOURCE_IO : 0;
}
static inline unsigned long pci_resource_len(struct pci_dev *p, int bar)
{
    (void)p;
    return bar == 1 ? 0x20 : 0x8000;
}

/* The register windows: BAR 0, BAR 1, the GPIO page and the SCU's IPC. */
static u32 mock_bar0[0x6000 / 4], mock_bar1[0x20 / 4], mock_gpio[PAGE_SIZE / 4],
    mock_scu[0x100 / 4];
static int mock_mapped;
static bool mock_ioremap_fails;
static inline void *pci_iomap(struct pci_dev *p, int bar, unsigned long max)
{
    (void)p, (void)max;
    mock_mapped++;
    return bar ? (void *)mock_bar1 : (void *)mock_bar0;
}
static inline void pci_iounmap(struct pci_dev *p, void *addr)
{
    (void)p, (void)addr;
    mock_mapped--;
}
static inline void *ioremap(u64 addr, unsigned long size)
{
    (void)size;
    if (mock_ioremap_fails)
        return NULL;
    mock_mapped++;
    return addr == 0xff11c000 ? (void *)mock_scu : (void *)mock_gpio;
}
static inline void iounmap(void *addr)
{
    (void)addr;
    mock_mapped--;
}
u32 ioread32(const void *addr);
void iowrite32(u32 value, void *addr);
#define readl_poll_timeout_atomic(addr, val, cond, delay_us, timeout_us)                           \
    ({                                                                                             \
        unsigned long left_ = (timeout_us);                                                        \
        int ret_ = 0;                                                                              \
        for (;;) {                                                                                 \
            (val) = ioread32(addr);                                                                \
            if (cond)                                                                              \
                break;                                                                             \
            if (left_ < (delay_us)) {                                                              \
                ret_ = -ETIMEDOUT;                                                                 \
                break;                                                                             \
            }                                                                                      \
            left_ -= (delay_us);                                                                   \
            udelay(delay_us);                                                                      \
        }                                                                                          \
        ret_;                                                                                      \
    })

/* The sleeping variant: the same polls in the stand-ins' time. */
#define readl_poll_timeout(addr, val, cond, sleep_us, timeout_us)                                  \
    readl_poll_timeout_atomic(addr, val, cond, sleep_us, timeout_us)

/* The function's interrupt line. */
typedef enum { IRQ_NONE, IRQ_HANDLED } irqreturn_t;
#define IRQF_SHARED 0x80u
static irqreturn_t (*mock_irq_handler)(int, void *);
static void *mock_irq_arg;
static inline int request_irq(unsigned int irq, irqreturn_t (*handler)(int, void *),
                              unsigned long flags, const char *name, void *arg)
{
    (void)irq, (void)flags, (void)name;
    mock_irq_handler = handler;
    mock_irq_arg = arg;
    return 0;
}
static inline void free_irq(unsigned int irq, void *arg)
{
    (void)irq, (void)arg;
    mock_irq_handler = NULL;
}
static inline void synchronize_irq(unsigned int irq)
{
    (void)irq;
}

/* I2C: the adapter and its bus lock. */
#define I2C_CLASS_DDC 8
#define I2C_LOCK_ROOT_ADAPTER 1
#define I2C_M_RD 0x0001
#define I2C_M_DMA_SAFE 0x0200
#define I2C_FUNC_I2C 0x1
struct i2c_msg {
    u16 addr, flags, len;
    u8 *buf;
};
struct i2c_adapter;
struct i2c_algorithm {
    int (*master_xfer)(struct i2c_adapter *, struct i2c_msg *, int);
    u32 (*functionality)(struct i2c_adapter *);
};
struct i2c_adapter {
    struct module *owner;
    unsigned int class;
    const struct i2c_algorithm *algo;
    struct device dev;
    char name[48];
    void *data;
    bool locked, added;
};
#define i2c_set_adapdata(a, d) ((a)->data = (d))
#define i2c_get_adapdata(a) ((a)->data)
#define i2c_lock_bus(a, f) ((void)(f), mock_take(&(a)->locked))
#define i2c_unlock_bus(a, f) ((void)(f), mock_drop(&(a)->locked))
static int mock_i2c_add_ret;
static inline int i2c_add_adapter(struct i2c_adapter *a)
{
    a->added = !mock_i2c_add_ret;
    return mock_i2c_add_ret;
}
static inline void i2c_del_adapter(struct i2c_adapter *a)
{
    a->added = false;
}
#define strscpy(d, s, n) ((void)snprintf((d), (n), "%s", (s)))

/* DRM's modes, connectors and encoders, as far as the file reads them. */
#define DRM_MODE_FLAG_PHSYNC (1 << 0)
#define DRM_MODE_FLAG_PVSYNC (1 << 2)
#define DRM_MODE_FLAG_INTERLACE (1 << 4)
#define DRM_MODE_FLAG_DBLSCAN (1 << 5)
#define DRM_MODE_DPMS_ON 0
#define DRM_MODE_DPMS_OFF 3
#define DRM_MODE_CONNECTOR_HDMIA 11
#define DRM_MODE_ENCODER_TMDS 2
#define DRM_CONNECTOR_POLL_HPD (1 << 0)
enum drm_mode_status {
    MODE_OK,
    MODE_H_ILLEGAL,
    MODE_VIRTUAL_X,
    MODE_CLOCK_HIGH,
    MODE_CLOCK_LOW,
    MODE_CLOCK_RANGE,
    MODE_NO_INTERLACE,
    MODE_NO_DBLESCAN,
};
enum drm_connector_status { connector_status_connected = 1, connector_status_disconnected };
struct drm_display_mode {
    int clock, hdisplay, vdisplay, htotal, vtotal;
    int crtc_hdisplay, crtc_hblank_start, crtc_hblank_end, crtc_hsync_start, crtc_hsync_end,
        crtc_htotal;
    int crtc_vdisplay, crtc_vblank_start, crtc_vblank_end, crtc_vsync_start, crtc_vsync_end,
        crtc_vtotal;
    unsigned int flags;
};
static inline void drm_mode_copy(struct drm_display_mode *dst, const struct drm_display_mode *src)
{
    *dst = *src;
}
static inline int drm_mode_vrefresh(const struct drm_display_mode *m)
{
    return m->htotal && m->vtotal
               ? (m->clock * 1000 + m->htotal * m->vtotal / 2) / (m->htotal * m->vtotal)
               : 0;
}
struct drm_device;
struct drm_mode_config {
    struct mutex mutex;
    int max_width, max_height;
};
struct drm_crtc;
struct drm_framebuffer;
struct drm_crtc_helper_funcs {
    int (*mode_set_base)(struct drm_crtc *, int, int, struct drm_framebuffer *);
};
struct drm_crtc {
    struct drm_device *dev;
    const struct drm_crtc_helper_funcs *helper_private;
    int vblank_on, vblank_offs;
};
struct drm_encoder;
struct drm_encoder_helper_funcs {
    enum drm_mode_status (*mode_valid)(struct drm_encoder *, const struct drm_display_mode *);
    void (*dpms)(struct drm_encoder *, int);
    void (*prepare)(struct drm_encoder *);
    void (*mode_set)(struct drm_encoder *, struct drm_display_mode *, struct drm_display_mode *);
    void (*commit)(struct drm_encoder *);
};
struct drm_encoder {
    struct drm_device *dev;
    struct drm_crtc *crtc;
    const struct drm_encoder_helper_funcs *helper_private;
};
struct drm_connector;
struct drm_connector_funcs {
    int (*dpms)(struct drm_connector *, int);
    enum drm_connector_status (*detect)(struct drm_connector *, bool);
    int (*fill_modes)(struct drm_connector *, u32, u32);
    void (*destroy)(struct drm_connector *);
    void (*reset)(struct drm_connector *);
    void *(*atomic_duplicate_state)(struct drm_connector *);
    void (*atomic_destroy_state)(struct drm_connector *, void *);
};
struct drm_connector_helper_funcs {
    int (*get_modes)(struct drm_connector *);
    struct drm_encoder *(*best_encoder)(struct drm_connector *);
};
struct drm_display_info {
    bool is_hdmi;
};
struct drm_connector {
    struct drm_device *dev;
    const struct drm_connector_funcs *funcs;
    const struct drm_connector_helper_funcs *helper_private;
    struct drm_display_info display_info;
    enum drm_connector_status status;
    u8 eld[MAX_ELD_BYTES];
    u8 polled;
    bool interlace_allowed, doublescan_allowed, initialised;
    unsigned int index;
};
static inline u32 drm_connector_mask(const struct drm_connector *c)
{
    return 1U << c->index;
}
/* The CRTC state atomic check passes: the connectors it routes. */
struct drm_crtc_state {
    bool active;
    u32 connector_mask;
};
struct edid {
    u8 bytes[128];
};

/* gma500's objects. */
#define INTEL_OUTPUT_HDMI 6
struct gma_encoder {
    struct drm_encoder base;
    int type;
};
struct gma_connector {
    struct drm_connector base;
    struct gma_encoder *encoder;
};
struct gma_crtc {
    struct drm_crtc base;
    int pipe;
};
#define to_gma_crtc(c) container_of(c, struct gma_crtc, base)
struct poulsback_hdmi;
struct drm_device {
    struct drm_mode_config mode_config;
};
struct drm_psb_private {
    struct drm_device dev;
    struct poulsback_hdmi *hdmi;
    bool poulsback_shut_down;
};
#define to_drm_psb_private(d) container_of(d, struct drm_psb_private, dev)
static inline void *drmm_kzalloc(struct drm_device *dev, size_t size, int gfp)
{
    (void)dev, (void)gfp;
    mock_allocs++;
    return calloc(1, size);
}
static inline void drmm_kfree(struct drm_device *dev, void *p)
{
    (void)dev;
    kfree(p);
}

/* The GPU's display registers (REG_READ, REG_WRITE, REGISTER_READ). */
#define VGACNTRL 0x71400
#define VGA_DISP_DISABLE (1u << 31)
#define HTOTAL_B 0x61000
#define HBLANK_B 0x61004
#define HSYNC_B 0x61008
#define VTOTAL_B 0x6100c
#define VBLANK_B 0x61010
#define VSYNC_B 0x61014
#define PIPEBSRC 0x6101c
#define DSPBPOS 0x7118C
#define DSPBCNTR 0x71180
#define DISPPLANE_GAMMA_ENABLE (1u << 30)
#define DISPPLANE_SEL_PIPE_B (1u << 24)
#define DSPBSURF 0x7119C
#define DISPLAY_PLANE_ENABLE (1u << 31)
#define PIPEBCONF 0x71008
#define PIPEACONF_ENABLE (1u << 31)
#define PIPEACONF_PIPE_STATE (1u << 30)
#define PIPEBFRAMEHIGH 0x71040
#define PIPEBFRAMEPIXEL 0x71044
#define PIPE_FRAME_HIGH_MASK 0x0000ffff
#define PIPE_FRAME_LOW_MASK 0xff000000
#define PIPE_FRAME_LOW_SHIFT 24
u32 mock_reg_read(u32 reg);
void mock_reg_write(u32 reg, u32 value);
#define REG_READ(reg) ((void)dev, mock_reg_read(reg))
#define REG_WRITE(reg, value) ((void)dev, mock_reg_write((reg), (value)))
#define REGISTER_READ(d, reg) ((void)(d), mock_reg_read(reg))

/* gma500's power, display gate, I2C gate and CRTC helpers. */
static int mock_power_refs, mock_display_users, mock_i2c_users, mock_luts;
static bool mock_power_off, mock_display_closed, mock_plane_shown = true;
static inline bool gma_power_begin(struct drm_device *dev, bool force)
{
    (void)dev, (void)force;
    if (mock_power_off)
        return false;
    mock_power_refs++;
    return true;
}
static inline void gma_power_end(struct drm_device *dev)
{
    (void)dev;
    mock_power_refs--;
}
static inline int gma_display_get(struct drm_device *dev)
{
    (void)dev;
    if (mock_display_closed)
        return -EBUSY;
    mock_display_users++;
    return 0;
}
/* drm_drv.h: the device's logical removal (drm_dev_unplug) ends every
 * drm_dev_enter section; the suite sets mock_unplugged. */
static bool mock_unplugged;
static int mock_dev_sections;
static inline bool drm_dev_enter(struct drm_device *dev, int *idx)
{
    (void)dev;
    *idx = 0;
    if (mock_unplugged)
        return false;
    mock_dev_sections++;
    return true;
}
static inline void drm_dev_exit(int idx)
{
    (void)idx;
    if (!mock_dev_sections--)
        abort();
}
static inline void gma_display_put(struct drm_device *dev)
{
    (void)dev;
    mock_display_users--;
}
static inline int gma_i2c_get(struct drm_device *dev)
{
    (void)dev;
    mock_i2c_users++;
    return 0;
}
static inline void gma_i2c_put(struct drm_device *dev)
{
    (void)dev;
    mock_i2c_users--;
}
void mock_vblank_wait(void);
static inline void gma_wait_for_vblank(struct drm_device *dev)
{
    (void)dev;
    mock_vblank_wait();
}
static inline bool gma_crtc_plane_shown(struct drm_crtc *crtc)
{
    (void)crtc;
    return mock_plane_shown;
}
static inline void gma_crtc_load_lut(struct drm_crtc *crtc)
{
    (void)crtc;
    mock_luts++;
}
static inline void gma_encoder_prepare(struct drm_encoder *encoder)
{
    (void)encoder;
}
static inline void gma_encoder_commit(struct drm_encoder *encoder)
{
    (void)encoder;
}
static inline void gma_connector_reset(struct drm_connector *connector)
{
    (void)connector;
}
static inline void *gma_connector_duplicate_state(struct drm_connector *connector)
{
    (void)connector;
    return NULL;
}
static inline void gma_connector_destroy_state(struct drm_connector *connector, void *state)
{
    (void)connector, (void)state;
}
static inline struct drm_encoder *gma_best_encoder(struct drm_connector *connector)
{
    (void)connector;
    return NULL;
}
static inline void gma_connector_attach_encoder(struct gma_connector *c, struct gma_encoder *e)
{
    c->encoder = e;
}

/* DRM's vblank switches, hotplug event and connector registration. */
static int mock_hpd_events;
static inline void drm_crtc_vblank_on(struct drm_crtc *crtc)
{
    crtc->vblank_on++;
}
static inline void drm_crtc_vblank_off(struct drm_crtc *crtc)
{
    crtc->vblank_offs++;
}
static inline bool drm_helper_hpd_irq_event(struct drm_device *dev)
{
    (void)dev;
    mock_hpd_events++;
    return true;
}
static bool mock_connector_init_fails;
static inline int drm_connector_init_with_ddc(struct drm_device *dev, struct drm_connector *c,
                                              const struct drm_connector_funcs *funcs, int type,
                                              struct i2c_adapter *ddc)
{
    (void)type, (void)ddc;
    if (mock_connector_init_fails)
        return -ENOMEM;
    c->dev = dev;
    c->funcs = funcs;
    c->initialised = true;
    return 0;
}
static inline int drm_simple_encoder_init(struct drm_device *dev, struct drm_encoder *e, int type)
{
    (void)type;
    e->dev = dev;
    return 0;
}
static inline void drm_connector_cleanup(struct drm_connector *c)
{
    c->initialised = false;
}
static inline void drm_connector_unregister(struct drm_connector *c)
{
    (void)c;
}
#define drm_encoder_helper_add(e, f) ((e)->helper_private = (f))
#define drm_connector_helper_add(c, f) ((c)->helper_private = (f))

/* The sink behind the DDC: its EDID (none: no sink answers) and the ELD DRM
 * computes from it (drm_add_edid_modes). A probe of an uninitialised
 * connector is a crash in the kernel: counted. */
static struct edid *mock_sink_edid;
static u8 mock_sink_eld[MAX_ELD_BYTES];
static bool mock_sink_hdmi = true;
static int mock_probes, mock_bad_probes;
static inline struct edid *drm_get_edid(struct drm_connector *c, struct i2c_adapter *ddc)
{
    struct edid *e;
    (void)c, (void)ddc;
    if (!mock_sink_edid)
        return NULL;
    e = malloc(sizeof(*e));
    mock_allocs++;
    *e = *mock_sink_edid;
    return e;
}
static inline void drm_connector_update_edid_property(struct drm_connector *c, const struct edid *e)
{
    c->display_info.is_hdmi = e && mock_sink_hdmi;
}
static inline int drm_add_edid_modes(struct drm_connector *c, struct edid *e)
{
    (void)e;
    memcpy(c->eld, mock_sink_eld, sizeof(c->eld));
    return 1;
}
static inline int drm_helper_probe_single_connector_modes(struct drm_connector *c, u32 w, u32 h)
{
    (void)w, (void)h;
    mock_probes++;
    if (!c->initialised || !c->helper_private) {
        mock_bad_probes++;
        return 0;
    }
    /* As the probe helper: the status from detect, modes only when connected. */
    c->status = c->funcs->detect(c, true);
    return c->status == connector_status_connected ? c->helper_private->get_modes(c) : 0;
}
static inline int drm_helper_connector_dpms(struct drm_connector *c, int mode)
{
    (void)c, (void)mode;
    return 0;
}

/* InfoFrames: packed as their type's size of marker bytes. */
#define HDMI_INFOFRAME_SIZE(type) (4 + HDMI_##type##_INFOFRAME_SIZE)
#define HDMI_AVI_INFOFRAME_SIZE 13
#define HDMI_SPD_INFOFRAME_SIZE 25
#define HDMI_SPD_SDI_PC 9
struct hdmi_avi_infoframe {
    int type;
};
struct hdmi_spd_infoframe {
    int type, sdi;
};
union hdmi_infoframe {
    int type;
    struct hdmi_avi_infoframe avi;
    struct hdmi_spd_infoframe spd;
};
static inline int drm_hdmi_avi_infoframe_from_display_mode(struct hdmi_avi_infoframe *f,
                                                           const struct drm_connector *c,
                                                           const struct drm_display_mode *m)
{
    (void)c, (void)m;
    f->type = 0x82;
    return 0;
}
static inline int hdmi_spd_infoframe_init(struct hdmi_spd_infoframe *f, const char *vendor,
                                          const char *product)
{
    (void)vendor, (void)product;
    f->type = 0x83;
    return 0;
}
static inline ssize_t hdmi_infoframe_pack(union hdmi_infoframe *f, void *buf, size_t size)
{
    size_t len = f->type == 0x82 ? HDMI_INFOFRAME_SIZE(AVI) : HDMI_INFOFRAME_SIZE(SPD);
    if (len > size)
        return -ENOSPC;
    memset(buf, f->type, len);
    return (ssize_t)len;
}

#endif
