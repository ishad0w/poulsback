// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes the module's entry points, psb_pci_probe, psb_driver_load and the takeover of a series' gma500
 * (LINUX_SERIES: 601 for 6.1) with gma_backlight_init/enable/disable/set
 * from backlight.c: the firmware's framebuffer (efifb, vesafb, simpledrm) and
 * vgacon are removed only after the load's checks passed. A refusal before
 * the takeover (the SGX identity gate, a chip setup, GTT, stolen memory, MMU
 * or SGX init failure, a Cedarview whose firmware lights only DisplayPort)
 * unwinds and removes nothing, so the console stays; a passed gate removes
 * both once, before the CRTCs and the fbdev console. A
 * failed removal fails the load through the unwind. An LVDS panel whose
 * backlight init fails keeps the firmware's level: the load succeeds with a
 * warning and the backlight helpers never call ops->backlight_set. Else its class
 * device sets and reads the level with the display's power held, never below 1, and
 * goes at the unload before ACPI's view does. The fbdev
 * console's own setup and teardown (framebuffer.c, or fbdev.c's DRM client from
 * 6.6 on) run in the load and the unload: with a framebuffer, with none (no
 * connected output, fbdev emulation off) and after each failed setup. */
#include <assert.h>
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
typedef unsigned long kernel_ulong_t;
typedef uint64_t resource_size_t;
#define __iomem
#define POULSBACK_ERRSITE(err) (err)
#define __maybe_unused __attribute__((unused))
#define PCI_VENDOR_ID_INTEL 0x8086
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define ENODEV 19
#define ENOENT 2
#define EIO 5
#define ENOMEM 12
#define EBUSY 16
#define EINVAL 22
#define EOPNOTSUPP 95
#define GFP_DMA32 0x4u
#define GFP_KERNEL 0xcc0u
#define __GFP_ZERO 0x100u
#define WQ_UNBOUND (1 << 1)
#define WQ_HIGHPRI (1 << 4)
#define BACKLIGHT_RAW 1
#define CONFIG_BACKLIGHT_CLASS_DEVICE 1
#define PCI_DEVFN(slot, func) ((((slot) & 0x1f) << 3) | ((func) & 0x07))
#define DRM_DEBUG_KMS(...) ((void)0)

static void *ERR_PTR(long error)
{
    return (void *)error;
}
static long PTR_ERR(const void *ptr)
{
    return (long)ptr;
}
static bool IS_ERR(const void *ptr)
{
    return (unsigned long)ptr >= (unsigned long)-4095;
}

/* Every boundary the bodies cross, in call order. */
enum event {
    E_MATCH,
    E_DEV_WARN,
    E_EPOCH_BOUND,
    E_PCIM_ENABLE,
    E_DMA_MASK,
    E_DEV_ALLOC,
    E_SET_DRVDATA,
    E_SET_MASTER,
    E_IOREMAP,
    E_DOMAIN_SLOT,
    E_OPREGION_SETUP,
    E_CHIP_SETUP,
    E_CDV_SETUP, /* cdv_chip_setup's steps */
    E_POWER_INIT,
    E_ALLOC_PAGE,
    E_PAGES_UC,
    E_GTT_INIT,
    E_GEM_INIT,
    E_SLEEP_NOTE,
    E_SGX_INIT,
    E_DO_INIT,
    E_SGX_KNOWN,
    E_REMOVE_FB,
    E_REMOVE_PCI_FB,
    E_SGX_BASES,
    E_ACPI_VIDEO,
    E_VBLANK_INIT,
    E_VDC_WRITE,
    E_IRQ_INSTALL,
    E_COLOUR_INIT,
    E_ALLOC_WQ,
    E_MODESET_INIT,
    E_FBDEV_ALLOC,
    E_FBDEV_CLIENT,
    E_FBDEV_HELPER,
    E_FBDEV_INIT,
    E_FBDEV_FINI,
    E_POLL_INIT,
    E_BL_HW_INIT,
    E_BL_REGISTER,
    E_ACPI_REGISTER_BL,
    E_ACPI_BL_INIT,
    E_WARN,
    E_INFO,
    E_ASLE,
    E_DEVM_ACTION,
    E_UNLOAD,
    E_DEV_REGISTER,
    E_POLL_FINI,
    E_HOTPLUG_FLUSH,
    E_SHUTDOWN,
    E_DRAIN,
    E_COLOUR_DEBUGFS,
    E_VIDEO_DEBUGFS,
    E_BL_SET,
    E_DISPLAY_GET,
    E_DISPLAY_PUT,
    E_BL_UNREGISTER,
    E_ACPI_BL_EXIT,
    /* the module's own starts, each followed by its stop, and the unload's barrier */
    E_DIAG_START,
    E_DIAG_STOP,
    E_METRICS_START,
    E_METRICS_STOP,
    E_CPU_START,
    E_CPU_STOP,
    E_PM_REGISTER,
    E_PM_UNREGISTER,
    E_PCI_REGISTER,
    E_PCI_UNREGISTER,
    E_RCU_BARRIER,
    E_COLOUR_FINI,
};
static struct {
    enum event event;
    long arg;
} fx_log[128];
static int fx_events;
/* One injected failure: the fx_fail_nth call of fx_fail returns fx_fail_ret. */
static enum event fx_fail;
static int fx_fail_nth, fx_fail_ret;

static int fx_count(enum event event)
{
    int n = 0;
    for (int i = 0; i < fx_events; i++)
        n += fx_log[i].event == event;
    return n;
}
static int fx_first(enum event event)
{
    for (int i = 0; i < fx_events; i++)
        if (fx_log[i].event == event)
            return i;
    return -1;
}
/* Records the call; true when it is the injected failure. */
static bool fx_hit(enum event event, long arg)
{
    assert(fx_events < (int)(sizeof(fx_log) / sizeof(fx_log[0])));
    fx_log[fx_events].event = event;
    fx_log[fx_events].arg = arg;
    fx_events++;
    return event == fx_fail && fx_count(event) == fx_fail_nth;
}
static void fx_unexpected(const char *name)
{
    fprintf(stderr, "unexpected call: %s\n", name);
    abort();
}

#include "probe-takeover-defines.current.inc"

struct device {
    int unused;
};
struct pci_bus {
    int domain;
};
struct pci_dev {
    struct device dev;
    unsigned short vendor, device;
    struct pci_bus *bus;
    void *drvdata;
};
#define to_pci_dev(d) container_of(d, struct pci_dev, dev)
struct pci_device_id {
    kernel_ulong_t driver_data;
};
struct drm_fb_helper;
struct drm_device {
    struct device *dev;
    u32 max_vblank_count;
    struct {
        bool poll_running;
    } mode_config;
    struct drm_fb_helper *fb_helper;
    int clientlist, clientlist_mutex;
};
struct drm_driver {
    const char *name;
    u32 driver_features;
    const struct drm_ioctl_desc *ioctls;
    int num_ioctls;
};
#define DRIVER_RENDER 0x8U
#define FX_FEATURES 0x1bU /* DRIVER_RENDER among others */
struct page {
    int unused;
};
struct workqueue_struct {
    int unused;
};
struct backlight_properties {
    int brightness, max_brightness, type;
};
struct backlight_device {
    struct backlight_properties props;
    void *data;
    const struct backlight_ops *ops;
    bool blank;
};
struct backlight_ops {
    int (*get_brightness)(struct backlight_device *bd);
    int (*update_status)(struct backlight_device *bd);
};
static void *bl_get_data(struct backlight_device *bd)
{
    return bd->data;
}
/* As the kernel's: a blanked panel's level is 0. */
static int backlight_get_brightness(const struct backlight_device *bd)
{
    return bd->blank ? 0 : bd->props.brightness;
}
typedef struct {
    bool locked;
} spinlock_t;
struct poulsback_gpu {
    const char *name;
};
struct psb_ops {
    const char *name;
    const struct poulsback_gpu *gpu;
    int pipes;
    u32 max_vblank_count;
    u32 sgx_offset;
    int (*chip_setup)(struct drm_device *dev);
    void (*hotplug_flush)(struct drm_device *dev);
    int (*backlight_init)(struct drm_device *dev);
    void (*backlight_set)(struct drm_device *dev, int level);
    const char *backlight_name;
};
/* The fields the bodies use; the unload's are psb_driver_unload's own fixture's. */
struct drm_psb_private {
    struct drm_device dev;
    const struct psb_ops *ops;
    int num_pipe;
    unsigned long vdc_phys_start;
    uint8_t __iomem *vdc_reg, *sgx_reg, *aux_reg, *gmbus_reg;
    struct pci_dev *aux_pdev, *lpc_pdev;
    u16 lpc_gpio_base;
    bool chip_initialized, gtt_initialized, gem_initialized;
    struct page *scratch_page;
    u32 vdc_irq_mask, pipestat[3];
    spinlock_t irqmask_lock;
    struct workqueue_struct *poulsback_display_wq;
    struct backlight_device *backlight_device;
    bool backlight_enabled, backlight_uncontrolled, taken_over, modeset;
    int backlight_level;
    struct drm_fb_helper *fb_helper;
    struct page *tnc_gtt_table;
    /* Cedarview's chip setup */
    int hotplug_work;
    bool use_msi;
    const struct psb_offset *regmap;
    struct {
        u8 pol;
    } *lvds_bl;
};
static struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    return container_of(dev, struct drm_psb_private, dev);
}

/* The driver and its device table: only their addresses and the name matter here. */
#define U32_MAX UINT32_MAX
static struct drm_driver driver;
static const struct pci_device_id pciidlist[1];
struct drm_ioctl_desc {
    int unused;
};
#define ARRAY_SIZE(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* The PCI function: BAR 0 is the MMIO window, the VDC at its start and the
 * SGX at ops->sgx_offset. */
#define FX_BAR0 0xfdf00000UL
static struct pci_bus fx_bus;
static struct pci_dev fx_pdev;
static struct pci_device_id fx_entry;
static bool fx_in_table, fx_epoch_bound;
static uint8_t fx_vdc[PSB_VDC_SIZE], fx_sgx[PSB_SGX_SIZE];
static bool fx_core_known;

static const struct pci_device_id *pci_match_id(const struct pci_device_id *ids,
                                                struct pci_dev *pdev)
{
    assert(ids == pciidlist && pdev == &fx_pdev);
    fx_hit(E_MATCH, 0);
    return fx_in_table ? &fx_entry : NULL;
}
__attribute__((format(printf, 2, 3))) static void dev_warn(struct device *dev, const char *fmt, ...)
{
    assert(dev == &fx_pdev.dev && fmt);
    fx_hit(E_DEV_WARN, 0);
}
static bool poulsback_epoch_pci_bound(struct pci_dev *pdev)
{
    assert(pdev == &fx_pdev);
    fx_hit(E_EPOCH_BOUND, 0);
    return fx_epoch_bound;
}
static int pcim_enable_device(struct pci_dev *pdev)
{
    assert(pdev == &fx_pdev);
    return fx_hit(E_PCIM_ENABLE, 0) ? fx_fail_ret : 0;
}
#define DMA_BIT_MASK(n) ((1ULL << (n)) - 1)
static int dma_set_mask_and_coherent(struct device *dev, unsigned long long mask)
{
    assert(dev == &fx_pdev.dev && mask == 0xffffffffULL);
    return fx_hit(E_DMA_MASK, 0) ? fx_fail_ret : 0;
}
static struct drm_psb_private fx_priv;
static void *fx_dev_alloc(struct device *parent, const struct drm_driver *drv)
{
    assert(parent == &fx_pdev.dev && drv == &driver);
    if (fx_hit(E_DEV_ALLOC, 0))
        return ERR_PTR(fx_fail_ret);
    fx_priv.dev.dev = parent;
    return &fx_priv;
}
#define devm_drm_dev_alloc(parent, drv, type, member) ((type *)fx_dev_alloc(parent, drv))
static void pci_set_drvdata(struct pci_dev *pdev, void *data)
{
    fx_hit(E_SET_DRVDATA, 0);
    pdev->drvdata = data;
}
static void pci_set_master(struct pci_dev *pdev)
{
    assert(pdev == &fx_pdev);
    fx_hit(E_SET_MASTER, 0);
}
static resource_size_t pci_resource_start(struct pci_dev *pdev, int bar)
{
    assert(pdev == &fx_pdev && bar == PSB_MMIO_RESOURCE);
    return FX_BAR0;
}
static resource_size_t pci_resource_len(struct pci_dev *pdev, int bar)
{
    (void)pdev;
    (void)bar;
    fx_unexpected("pci_resource_len");
    return 0;
}
static int pci_domain_nr(struct pci_bus *bus)
{
    assert(bus == &fx_bus);
    return bus->domain;
}
/* Neither the aux VDC (00:03.0) nor the LPC bridge (00:1f.0) is found. */
static struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus, unsigned int devfn)
{
    assert(!domain && !bus && (devfn == PCI_DEVFN(3, 0) || devfn == PCI_DEVFN(31, 0)));
    fx_hit(E_DOMAIN_SLOT, (long)devfn);
    return NULL;
}
static int pci_read_config_word(struct pci_dev *pdev, int where, u16 *value)
{
    (void)pdev;
    (void)where;
    (void)value;
    fx_unexpected("pci_read_config_word");
    return 0;
}
static int pci_write_config_dword(struct pci_dev *pdev, int where, u32 value)
{
    (void)pdev;
    (void)where;
    (void)value;
    fx_unexpected("pci_write_config_dword");
    return 0;
}
static void pci_dev_put(struct pci_dev *pdev)
{
    (void)pdev;
    fx_unexpected("pci_dev_put");
}
static void *ioremap(unsigned long offset, unsigned long size)
{
    const struct psb_ops *ops = fx_priv.ops;
    int nth = fx_count(E_IOREMAP) + 1;

    if (fx_hit(E_IOREMAP, (long)offset))
        return NULL;
    if (nth == 1) {
        assert(offset == FX_BAR0 + PSB_VDC_OFFSET && size == PSB_VDC_SIZE);
        return fx_vdc;
    }
    assert(nth == 2 && offset == FX_BAR0 + ops->sgx_offset && size == PSB_SGX_SIZE);
    return fx_sgx;
}
static void iowrite32(u32 value, void __iomem *addr)
{
    uintptr_t at = (uintptr_t)addr, vdc = (uintptr_t)fx_vdc;

    if (at < vdc || at >= vdc + sizeof(fx_vdc))
        fx_unexpected("iowrite32 outside the VDC");
    assert(fx_priv.irqmask_lock.locked);
    fx_hit(E_VDC_WRITE, (long)(at - vdc));
    (void)value;
}
static int psb_intel_opregion_setup(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_OPREGION_SETUP, 0);
    return 0;
}
__attribute__((format(printf, 2, 3))) static void drm_err(struct drm_device *dev, const char *fmt,
                                                          ...)
{
    assert(dev == &fx_priv.dev && fmt);
}
int oaktrail_aux_setup(struct drm_device *dev, struct pci_dev *aux);
static int cdv_chip_setup(struct drm_device *dev);
static int fx_chip_setup(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    if (fx_hit(E_CHIP_SETUP, 0))
        return fx_fail_ret;
    if (fx_pdev.device == 0x0be1)
        return cdv_chip_setup(dev);
    return fx_pdev.device == 0x8108
               ? 0
               : oaktrail_aux_setup(dev, pci_get_domain_bus_and_slot(0, 0, PCI_DEVFN(3, 0)));
}
/* What Cedarview's chip setup calls once the outputs are known to be the driver's. */
static u32 fx_reg_read(struct drm_device *dev, u32 where)
{
    u32 value;

    assert(dev == &fx_priv.dev && where <= sizeof(fx_vdc) - sizeof(value));
    memcpy(&value, fx_vdc + where, sizeof(value));
    return value;
}
#define REG_READ(where) fx_reg_read(dev, (where))
static const struct psb_offset {
    u32 conf;
} cdv_regmap[2];
static int cdv_gfx_island_on(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    return fx_hit(E_CDV_SETUP, 0) ? fx_fail_ret : 0;
}
#define cdv_hotplug_work_func 0
#define INIT_WORK(work, function) (*(work) = (function), (void)fx_hit(E_CDV_SETUP, 1))
#define psb_intel_opregion_init(dev) ((void)(dev), (void)fx_hit(E_CDV_SETUP, 2))
#define psb_intel_init_bios(dev) ((void)(dev), (void)fx_hit(E_CDV_SETUP, 3))
#define cdv_hotplug_enable(dev, on) ((void)(dev), (void)fx_hit(E_CDV_SETUP, 4 + (on)))
static void gma_power_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_POWER_INIT, 0);
}
static struct page fx_scratch;
static struct page *alloc_page(unsigned int gfp)
{
    assert(gfp == (GFP_DMA32 | __GFP_ZERO));
    return fx_hit(E_ALLOC_PAGE, 0) ? NULL : &fx_scratch;
}
static int set_pages_uc(struct page *page, int pages)
{
    assert(page == &fx_scratch && pages == 1);
    fx_hit(E_PAGES_UC, 0);
    return 0;
}
static int psb_gtt_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev && fx_priv.chip_initialized);
    return fx_hit(E_GTT_INIT, 0) ? fx_fail_ret : 0;
}
static int psb_gem_mm_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev && fx_priv.gtt_initialized);
    return fx_hit(E_GEM_INIT, 0) ? fx_fail_ret : 0;
}
static void oaktrail_sleep_note(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev && fx_priv.gem_initialized);
    fx_hit(E_SLEEP_NOTE, 0);
}
static int poulsback_sgx_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    return fx_hit(E_SGX_INIT, 0) ? -ENOMEM : 0;
}
static int psb_do_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev && fx_count(E_SGX_INIT));
    return fx_hit(E_DO_INIT, 0) ? fx_fail_ret : 0;
}
#if LINUX_SERIES >= 606
static int aperture_remove_conflicting_devices(resource_size_t base, resource_size_t size,
                                               const char *name)
{
    assert(!base && size == U32_MAX && name == driver.name);
    return fx_hit(E_REMOVE_FB, 0) ? fx_fail_ret : 0;
}
static int __aperture_remove_legacy_vga_devices(struct pci_dev *pdev)
{
    assert(pdev == &fx_pdev);
    return fx_hit(E_REMOVE_PCI_FB, 0) ? fx_fail_ret : 0;
}
#else
static int drm_aperture_remove_framebuffers(const struct drm_driver *req_driver)
{
    assert(req_driver == &driver);
    return fx_hit(E_REMOVE_FB, 0) ? fx_fail_ret : 0;
}
static int drm_aperture_remove_conflicting_pci_framebuffers(struct pci_dev *pdev,
                                                            const struct drm_driver *req_driver)
{
    assert(pdev == &fx_pdev && req_driver == &driver);
    return fx_hit(E_REMOVE_PCI_FB, 0) ? fx_fail_ret : 0;
}
#endif
static bool poulsback_sgx_known(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_SGX_KNOWN, 0);
    return fx_core_known;
}
static void poulsback_sgx_bases(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_SGX_BASES, 0);
}
static int acpi_video_register(void)
{
    fx_hit(E_ACPI_VIDEO, 0);
    return 0;
}
static int drm_vblank_init(struct drm_device *dev, int num_crtcs)
{
    assert(dev == &fx_priv.dev && num_crtcs == fx_priv.ops->pipes);
    return fx_hit(E_VBLANK_INIT, 0) ? fx_fail_ret : 0;
}
static unsigned long fx_lock(spinlock_t *lock)
{
    assert(!lock->locked);
    lock->locked = true;
    return 0x200;
}
static void fx_unlock(spinlock_t *lock, unsigned long flags)
{
    assert(lock->locked && flags == 0x200);
    lock->locked = false;
}
#define spin_lock_irqsave(lock, flags) ((flags) = fx_lock(lock))
#define spin_unlock_irqrestore(lock, flags) fx_unlock(lock, flags)
static int gma_irq_install(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    return fx_hit(E_IRQ_INSTALL, 0) ? fx_fail_ret : 0;
}
static void poulsback_colour_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_COLOUR_INIT, 0);
}
static struct workqueue_struct fx_wq;
static struct workqueue_struct *alloc_workqueue(const char *name, unsigned int flags, int active)
{
    assert(!strcmp(name, "poulsback-display") && flags == (WQ_UNBOUND | WQ_HIGHPRI) && !active);
    return fx_hit(E_ALLOC_WQ, 0) ? NULL : &fx_wq;
}
static int psb_modeset_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    if (fx_hit(E_MODESET_INIT, 0))
        return fx_fail_ret;
    fx_priv.modeset = true;
    return 0;
}
/* drm_probe_helper.c: it queues the poll unless poll_running is set, which the console's probe does
 * on 6.1: no poll runs from the load on there, but on Tunnel Creek (HW-TNC-013). */
static void drm_kms_helper_poll_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    assert(dev->mode_config.poll_running ==
           (LINUX_SERIES < 606 && fx_count(E_FBDEV_INIT) && !IS_TNC(dev)));
    fx_hit(E_POLL_INIT, 0);
}
static void drm_kms_helper_poll_fini(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_POLL_FINI, 0);
}

/* How far the helper's setup of the console gets. */
static enum fx_console { CONSOLE_NONE, CONSOLE_FBDEV, CONSOLE_FB } fx_console;
struct drm_fb_helper_funcs {
    int unused;
};
/* The console's one framebuffer and its private id. */
struct drm_framebuffer {
    bool live, id;
};
static struct drm_framebuffer fx_fb;
static inline void drm_framebuffer_unregister_private(struct drm_framebuffer *fb)
{
    assert(fb == &fx_fb && fb->live && fb->id);
    fb->id = false;
}
static inline void drm_framebuffer_put(struct drm_framebuffer *fb)
{
    assert(fb == &fx_fb && fb->live && !fb->id);
    fb->live = false;
}
#if LINUX_SERIES >= 606
/* The DRM client core and fb helper around fbdev.c's client: one client, listed from
 * its registration to its unregistering, one framebuffer device, whose last user's
 * end calls fb_destroy, and one framebuffer; no call may take a dead or absent one. */
struct fb_info {
    struct drm_fb_helper *par;
    bool registered;
};
struct drm_client_buffer {
    struct drm_framebuffer *fb;
};
struct drm_client_funcs;
struct drm_client_dev {
    struct drm_device *dev;
    const struct drm_client_funcs *funcs;
    int list;
};
struct drm_client_funcs {
    const void *owner;
    void (*free)(struct drm_client_dev *client);
    void (*unregister)(struct drm_client_dev *client);
    void (*restore)(void);
    int (*hotplug)(struct drm_client_dev *client);
};
struct drm_fb_helper {
    struct drm_client_dev client;
    struct drm_device *dev;
    struct drm_client_buffer *buffer;
    struct drm_framebuffer *fb;
    struct fb_info *info;
};
static __attribute__((unused)) int fx_module;
#define THIS_MODULE (&fx_module)
#define drm_fb_helper_from_client(c) container_of(c, struct drm_fb_helper, client)
/* The mode set fixture runs it. */
#define psb_fbdev_client_restore NULL
static const struct drm_fb_helper_funcs psb_fbdev_fb_helper_funcs;
static struct drm_fb_helper fx_fb_helper;
static struct drm_client_buffer fx_buffer = {&fx_fb};
static struct fb_info fx_fbdev;
static bool fx_helper_live, fx_helper_prepared, fx_client_live, fx_fbdev_open;
static struct drm_client_dev *fx_client;
static bool fx_hotplug_failed;
static int fx_disables;

static void psb_fbdev_fb_destroy(struct fb_info *info);

static void fx_make_console(void)
{
    assert(fx_helper_live && fx_client_live && !fx_fb_helper.info);
    if (fx_console >= CONSOLE_FBDEV) {
        fx_fbdev.par = &fx_fb_helper;
        fx_fb_helper.info = &fx_fbdev;
    }
    if (fx_console == CONSOLE_FB) {
        fx_fb = (struct drm_framebuffer){true, true};
        fx_fb_helper.fb = &fx_fb;
        fx_fb_helper.buffer = &fx_buffer;
    }
}
static void kfree(const void *ptr)
{
    assert(ptr == &fx_fb_helper && fx_helper_live && !fx_priv.dev.fb_helper);
    assert(!fx_helper_prepared && !fx_client_live && !fx_client && !fx_fb.live);
    fx_helper_live = false;
}
static void drm_fb_helper_prepare(struct drm_device *dev, struct drm_fb_helper *helper, int bpp,
                                  const struct drm_fb_helper_funcs *funcs)
{
    assert(fx_helper_live && bpp == 32 && funcs == &psb_fbdev_fb_helper_funcs);
    helper->dev = dev;
    fx_helper_prepared = true;
}
static void drm_fb_helper_unprepare(struct drm_fb_helper *helper)
{
    assert(helper == &fx_fb_helper && fx_helper_prepared);
    fx_helper_prepared = false;
}
static int drm_client_init(struct drm_device *dev, struct drm_client_dev *client, const char *name,
                           const struct drm_client_funcs *funcs)
{
    assert(fx_helper_prepared && !fx_client_live && !strcmp(name, "fbdev-gma500"));
    /* Before 6.12 a client holds its owner's module: the driver could not be unloaded. */
    assert(LINUX_SERIES >= 612 || !funcs->owner);
    if (fx_hit(E_FBDEV_CLIENT, 0))
        return fx_fail_ret;
    client->dev = dev;
    client->funcs = funcs;
    fx_client_live = true;
    return 0;
}
/* A hotplug that failed is the client's last; the registration's own does not count. */
static void fx_hotplug(void)
{
    if (!fx_hotplug_failed && fx_client->funcs->hotplug(fx_client))
        fx_hotplug_failed = true;
}
static void drm_client_register(struct drm_client_dev *client)
{
    assert(fx_client_live && !fx_client && fx_disables == 1);
    fx_client = client;
    (void)client->funcs->hotplug(client);
}
/* From Linux 7.3 on the release frees the client, before its caller did. */
static void drm_client_release(struct drm_client_dev *client)
{
    assert(fx_client_live && !fx_client && client == &fx_fb_helper.client);
    fx_client_live = false;
    if (LINUX_SERIES >= 703)
        client->funcs->free(client);
    else
        assert(!client->funcs->free);
}
#if LINUX_SERIES >= 612
static void drm_client_dev_unregister(struct drm_device *dev)
{
    struct drm_client_dev *client = fx_client;

    assert(dev == &fx_priv.dev);
    fx_client = NULL;
    if (client)
        client->funcs->unregister(client);
}
#else
#define mutex_lock(lock) ((void)(lock))
#define mutex_unlock(lock) ((void)(lock))
#define list_for_each_entry_safe(entry, next, head, member)                                        \
    for ((void)(head), next = NULL, entry = fx_client; entry; entry = next)
static void list_del(const int *list)
{
    assert(fx_client && list == &fx_client->list);
    fx_client = NULL;
}
#endif
static int drm_fb_helper_init(struct drm_device *dev, struct drm_fb_helper *helper)
{
    assert(fx_helper_prepared && helper->dev == dev && !dev->fb_helper);
    if (fx_hit(E_FBDEV_HELPER, 0))
        return fx_fail_ret;
    dev->fb_helper = helper;
    return 0;
}
static void psb_intel_disable_unused(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev && fx_client_live);
    fx_disables++;
}
/* 0 with no framebuffer when no output is connected or fbdev emulation is off. */
static int drm_fb_helper_initial_config(struct drm_fb_helper *helper)
{
    bool failed = fx_hit(E_FBDEV_INIT, 0);

    assert(helper == &fx_fb_helper);
    fx_make_console();
    fx_fbdev.registered = fx_console == CONSOLE_FB && !failed;
    return failed ? fx_fail_ret : 0;
}
/* A helper that waited for an output makes its console now. */
static int drm_fb_helper_hotplug_event(struct drm_fb_helper *helper)
{
    return helper->info ? 0 : drm_fb_helper_initial_config(helper);
}
static void fx_fbdev_close(void)
{
    fx_fbdev_open = false;
    if (!fx_fbdev.registered)
        psb_fbdev_fb_destroy(&fx_fbdev);
}
static void drm_fb_helper_unregister_info(struct drm_fb_helper *helper)
{
    assert(fx_helper_live && helper->info == &fx_fbdev && fx_fbdev.registered);
    fx_fbdev.registered = false;
    if (!fx_fbdev_open)
        psb_fbdev_fb_destroy(&fx_fbdev);
}
static void drm_fb_helper_fini(struct drm_fb_helper *helper)
{
    assert(fx_helper_prepared && helper == &fx_fb_helper && !fx_fbdev.registered);
    fx_hit(E_FBDEV_FINI, 0);
    helper->dev->fb_helper = NULL;
    helper->info = NULL;
}
#if LINUX_SERIES >= 703
static void drm_client_buffer_delete(struct drm_client_buffer *buffer)
{
    if (!buffer)
        return;
    assert(buffer == &fx_buffer && buffer->fb->live && fx_client_live);
    buffer->fb->live = false;
}
#endif
#else
/* The DRM fb helper around fbdev_6_1.c's bodies: one helper, one
 * framebuffer device and one framebuffer, each live from its making to its
 * free, and no call may take a dead or absent one. */
struct fb_info {
    bool registered;
};
struct drm_fb_helper {
    struct drm_device *dev;
    struct drm_framebuffer *fb;
    struct fb_info *fbdev;
};
static const struct drm_fb_helper_funcs psb_fb_helper_funcs;
static struct drm_fb_helper fx_fb_helper;
static struct fb_info fx_fbdev;
static bool fx_helper_live;

static void fx_make_console(enum fx_console console, bool registered)
{
    assert(fx_helper_live);
    if (console >= CONSOLE_FBDEV)
        fx_fb_helper.fbdev = &fx_fbdev;
    if (console == CONSOLE_FB) {
        fx_fb = (struct drm_framebuffer){true, true};
        fx_fb_helper.fb = &fx_fb;
    }
    fx_fbdev.registered = registered;
}
static void kfree(const void *ptr)
{
    assert(ptr == &fx_fb_helper && fx_helper_live && !fx_priv.dev.fb_helper && !fx_fb.live);
    fx_helper_live = false;
}
__attribute__((format(printf, 2, 3))) static void dev_err(struct device *dev, const char *fmt, ...)
{
    assert(dev == &fx_pdev.dev && fmt);
}
static void drm_fb_helper_prepare(struct drm_device *dev, struct drm_fb_helper *helper,
                                  const struct drm_fb_helper_funcs *funcs)
{
    assert(fx_helper_live && funcs == &psb_fb_helper_funcs);
    helper->dev = dev;
}
static int drm_fb_helper_init(struct drm_device *dev, struct drm_fb_helper *helper)
{
    assert(fx_helper_live && helper->dev == dev);
    if (fx_hit(E_FBDEV_HELPER, 0))
        return fx_fail_ret;
    dev->fb_helper = helper;
    return 0;
}
static void psb_intel_disable_unused(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
}
/* 0 with no framebuffer when no output is connected or fbdev emulation is off. */
static int drm_fb_helper_initial_config(struct drm_fb_helper *helper, int bpp)
{
    bool failed = fx_hit(E_FBDEV_INIT, 0);

    assert(helper == &fx_fb_helper && bpp == 32);
    /* Its probe of the connectors, before polling is initialised; later series check that. */
    helper->dev->mode_config.poll_running = true;
    fx_make_console(fx_console, fx_console == CONSOLE_FB && !failed);
    return failed ? fx_fail_ret : 0;
}
static void drm_fb_helper_unregister_fbi(struct drm_fb_helper *helper)
{
    assert(fx_helper_live && helper == &fx_fb_helper);
    if (!helper->fbdev)
        return;
    assert(helper->fbdev->registered);
    helper->fbdev->registered = false;
}
static void drm_fb_helper_fini(struct drm_fb_helper *helper)
{
    assert(fx_helper_live && helper == &fx_fb_helper);
    assert(!helper->fbdev || !helper->fbdev->registered);
    fx_hit(E_FBDEV_FINI, 0);
    helper->dev->fb_helper = NULL;
    helper->fbdev = NULL;
}
#endif
#define kzalloc_obj(object) kzalloc(sizeof(object), GFP_KERNEL)
static void *kzalloc(size_t size, unsigned int flags)
{
    assert(size == sizeof(fx_fb_helper) && flags == GFP_KERNEL && !fx_helper_live);
    if (fx_hit(E_FBDEV_ALLOC, 0))
        return NULL;
    memset(&fx_fb_helper, 0, sizeof(fx_fb_helper));
    fx_helper_live = true;
    return &fx_fb_helper;
}

/* The connectors psb_modeset_init made, each with its encoder's type. */
struct gma_encoder {
    int type;
};
struct drm_connector {
    struct gma_encoder *encoder;
};
struct drm_connector_list_iter {
    int next;
    bool open;
};
static struct drm_connector *fx_connectors[2];
static int fx_nconnectors;
static void drm_connector_list_iter_begin(struct drm_device *dev,
                                          struct drm_connector_list_iter *iter)
{
    assert(dev == &fx_priv.dev);
    iter->next = 0;
    iter->open = true;
}
static struct drm_connector *drm_connector_list_iter_next(struct drm_connector_list_iter *iter)
{
    assert(iter->open);
    return iter->next < fx_nconnectors ? fx_connectors[iter->next++] : NULL;
}
static void drm_connector_list_iter_end(struct drm_connector_list_iter *iter)
{
    assert(iter->open);
    iter->open = false;
}
#define drm_for_each_connector_iter(connector, iter)                                               \
    while ((connector = drm_connector_list_iter_next(iter)))
static struct gma_encoder *gma_attached_encoder(struct drm_connector *connector)
{
    return connector->encoder;
}
static void acpi_video_register_backlight(void)
{
    fx_hit(E_ACPI_REGISTER_BL, 0);
}
static void gma_acpi_backlight_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_ACPI_BL_INIT, 0);
}
static char fx_warning[64];
__attribute__((format(printf, 2, 3))) static void drm_warn(struct drm_device *dev, const char *fmt,
                                                           ...)
{
    va_list args;

    assert(dev == &fx_priv.dev);
    fx_hit(E_WARN, 0);
    va_start(args, fmt);
    vsnprintf(fx_warning, sizeof(fx_warning), fmt, args);
    va_end(args);
}
__attribute__((format(printf, 2, 3))) static void drm_info(struct drm_device *dev, const char *fmt,
                                                           ...)
{
    assert(dev == &fx_priv.dev && fmt);
    fx_hit(E_INFO, 0);
}
static void psb_intel_opregion_enable_asle(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_ASLE, 0);
}
/* The managed release: recorded, run by the case that checks it. */
static void (*fx_action)(void *);
static void *fx_action_data;
static int devm_add_action(struct device *dev, void (*action)(void *), void *data)
{
    assert(dev == &fx_pdev.dev);
    if (fx_hit(E_DEVM_ACTION, 0))
        return -ENOMEM;
    fx_action = action;
    fx_action_data = data;
    return 0;
}
/* The unwind: counted, with the one step of its body (test_sleep_unwind.c) that
 * ends the fbdev console. */
void psb_modeset_cleanup(struct drm_device *dev);
static void psb_driver_unload(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_UNLOAD, 0);
    psb_modeset_cleanup(dev);
}
static int drm_dev_register(struct drm_device *dev, unsigned long flags)
{
    assert(dev == &fx_priv.dev && flags == fx_entry.driver_data);
    return fx_hit(E_DEV_REGISTER, 0) ? fx_fail_ret : 0;
}
/* The console's end where the load fails after it (psb_outputs_off). */
static void fx_hotplug_flush(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_HOTPLUG_FLUSH, 0);
}
static void drm_atomic_helper_shutdown(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_SHUTDOWN, 0);
}
static void poulsback_display_psb_drain(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_DRAIN, 0);
}
static void poulsback_colour_debugfs_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_COLOUR_DEBUGFS, 0);
}
static void poulsback_video_debugfs_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_VIDEO_DEBUGFS, 0);
}

/* backlight.c's surroundings: the native backlight class device. */
static const struct backlight_ops gma_backlight_ops;
static bool acpi_video_backlight_use_native(void)
{
    return true;
}
static int gma_display_get(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    return fx_hit(E_DISPLAY_GET, 0) ? fx_fail_ret : 0;
}
static void gma_display_put(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_DISPLAY_PUT, 0);
}
static struct backlight_device fx_backlight;
static struct backlight_device *backlight_device_register(const char *name, struct device *parent,
                                                          void *devdata,
                                                          const struct backlight_ops *ops,
                                                          const struct backlight_properties *props)
{
    assert(!strcmp(name, "fx-bl") && parent == &fx_pdev.dev && devdata == &fx_priv.dev);
    assert(ops == &gma_backlight_ops && props->type == BACKLIGHT_RAW);
    assert(props->brightness == 100 && props->max_brightness == PSB_MAX_BRIGHTNESS);
    fx_backlight = (struct backlight_device){.props = *props, .data = devdata, .ops = ops};
    return fx_hit(E_BL_REGISTER, 0) ? ERR_PTR(fx_fail_ret) : &fx_backlight;
}
static void backlight_device_unregister(struct backlight_device *bd)
{
    assert(bd == &fx_backlight);
    fx_hit(E_BL_UNREGISTER, 0);
}
static void gma_acpi_backlight_exit(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_ACPI_BL_EXIT, 0);
}
static int fx_backlight_init(struct drm_device *dev)
{
    assert(dev == &fx_priv.dev);
    return fx_hit(E_BL_HW_INIT, 0) ? fx_fail_ret : 0;
}
static void fx_backlight_set(struct drm_device *dev, int level)
{
    assert(dev == &fx_priv.dev);
    fx_hit(E_BL_SET, level);
}

/* The module's entry points as the module loader names them. */
#define __init
#define __exit
#define late_initcall(fn)                                                                          \
    static int init_module(void)                                                                   \
    {                                                                                              \
        return fn();                                                                               \
    }
#define module_exit(fn)                                                                            \
    static void cleanup_module(void)                                                               \
    {                                                                                              \
        fn();                                                                                      \
    }
static bool fx_firmware_drivers_only;
static bool drm_firmware_drivers_only(void)
{
    return fx_firmware_drivers_only;
}
#define FX_START(event) (fx_hit(event, 0) ? fx_fail_ret : 0)
#define poulsback_diag_start() FX_START(E_DIAG_START)
#define poulsback_diag_stop() ((void)fx_hit(E_DIAG_STOP, 0))
#define poulsback_metrics_start() ((void)fx_hit(E_METRICS_START, 0))
#define poulsback_metrics_stop() ((void)fx_hit(E_METRICS_STOP, 0))
#define poulsback_cpu_power_control_start() ((void)fx_hit(E_CPU_START, 0))
#define poulsback_cpu_power_control_stop() ((void)fx_hit(E_CPU_STOP, 0))
#define gma_pm_notifier_register() FX_START(E_PM_REGISTER)
#define gma_pm_notifier_unregister() ((void)fx_hit(E_PM_UNREGISTER, 0))
#define pci_register_driver(driver) ((void)(driver), FX_START(E_PCI_REGISTER))
#define pci_unregister_driver(driver) ((void)(driver), (void)fx_hit(E_PCI_UNREGISTER, 0))
#define rcu_barrier() ((void)fx_hit(E_RCU_BARRIER, 0))
/* No reference is left: the exit returns (test_sleep_unwind.c has the one that does not). */
#define module_refcount(module) (-1)
#define schedule_timeout_idle(timeout) assert(!"the exit waits")
#ifndef pr_err
#define pr_err(...) ((void)0)
#endif
#define poulsback_colour_fini() ((void)fx_hit(E_COLOUR_FINI, 0))
static const int psb_pci_driver;
#include "probe-takeover.current.inc"

static struct poulsback_gpu fx_gpu;
static const struct psb_ops fx_ops = {
    .name = "fixture",
    .gpu = &fx_gpu,
    .pipes = 2,
    .max_vblank_count = 0xffff,
    .sgx_offset = 0x40000,
    .chip_setup = fx_chip_setup,
    .hotplug_flush = fx_hotplug_flush,
    .backlight_init = fx_backlight_init,
    .backlight_set = fx_backlight_set,
    .backlight_name = "fx-bl",
};
static struct gma_encoder fx_lvds = {INTEL_OUTPUT_LVDS}, fx_sdvo = {3};
static struct drm_connector fx_lvds_connector = {&fx_lvds}, fx_sdvo_connector = {&fx_sdvo};

/* A qualified SGX535 on a Poulsbo (8108) with no failure injected. */
static void fx_reset(unsigned short device)
{
    memset(&fx_priv, 0, sizeof(fx_priv));
    driver =
        (struct drm_driver){.name = "fixture", .driver_features = FX_FEATURES, .num_ioctls = 1};
    memset(fx_log, 0, sizeof(fx_log));
    fx_events = 0;
    fx_fail = E_MATCH;
    fx_fail_nth = 0;
    fx_fail_ret = 0;
    fx_bus.domain = 0;
    fx_pdev = (struct pci_dev){.vendor = 0x8086, .device = device, .bus = &fx_bus};
    fx_entry.driver_data = (kernel_ulong_t)&fx_ops;
    fx_in_table = true;
    fx_epoch_bound = false;
    fx_core_known = true;
    fx_connectors[0] = &fx_sdvo_connector;
    fx_connectors[1] = &fx_lvds_connector;
    fx_nconnectors = 2;
    fx_action = NULL;
    fx_action_data = NULL;
    fx_warning[0] = '\0';
    fx_helper_live = false;
    fx_fbdev.registered = false;
    fx_fb.live = false;
    fx_console = CONSOLE_FB;
#if LINUX_SERIES >= 606
    fx_helper_prepared = fx_client_live = fx_fbdev_open = false;
    fx_client = NULL;
    fx_hotplug_failed = false;
    fx_disables = 0;
#endif
}
static void fx_inject(enum event event, int nth, int ret)
{
    fx_fail = event;
    fx_fail_nth = nth;
    fx_fail_ret = ret;
}
static int fx_probe(void)
{
    /* driver_override's entry carries no ops: the probe takes the table's. */
    static const struct pci_device_id override_entry = {0};

    return psb_pci_probe(&fx_pdev, &override_entry);
}

/* A load that stopped before or at the takeover: no removal, one unwind as
 * the last step, nothing of the display side started, nothing registered. */
static void fx_assert_kept_console(void)
{
    /* Not taken over: the unwind keeps the scratch page the console may reach. */
    assert(!fx_priv.taken_over);
    assert(!fx_count(E_REMOVE_FB) && !fx_count(E_REMOVE_PCI_FB));
    assert(fx_count(E_UNLOAD) == 1 && fx_log[fx_events - 1].event == E_UNLOAD);
    assert(!fx_count(E_SGX_BASES) && !fx_count(E_ACPI_VIDEO) && !fx_count(E_VBLANK_INIT));
    assert(!fx_count(E_IRQ_INSTALL) && !fx_count(E_MODESET_INIT) && !fx_count(E_FBDEV_INIT));
    assert(!fx_count(E_DEVM_ACTION) && !fx_count(E_DEV_REGISTER));
}

/* The module's load: what a start refuses is returned after the starts before it are stopped in
 * reverse, and with the firmware's drivers alone asked for nothing starts. Its unload ends every
 * device first and frees the page pools only after the last RCU callback. */
static void module_entry(void)
{
    static const enum event starts[] = {E_DIAG_START, E_METRICS_START, E_CPU_START, E_PM_REGISTER,
                                        E_PCI_REGISTER};
    static const enum event unload[] = {E_PCI_UNREGISTER, E_PM_UNREGISTER, E_RCU_BARRIER,
                                        E_COLOUR_FINI,    E_CPU_STOP,      E_METRICS_STOP,
                                        E_DIAG_STOP};
    const int n = sizeof(starts) / sizeof(starts[0]);
    fx_reset(0x8108);
    assert(!init_module() && fx_events == n);
    for (int i = 0; i < n; i++)
        assert(fx_log[i].event == starts[i]);
    cleanup_module();
    assert(fx_events == n + (int)(sizeof(unload) / sizeof(unload[0])));
    for (int i = n; i < fx_events; i++)
        assert(fx_log[i].event == unload[i - n]);
    for (int fail = 0; fail < n; fail++) {
        if (starts[fail] == E_METRICS_START || starts[fail] == E_CPU_START)
            continue; /* cannot fail */
        fx_reset(0x8108);
        fx_inject(starts[fail], 1, -EBUSY);
        assert(init_module() == -EBUSY && fx_events == 2 * fail + 1);
        for (int i = 0; i < fail; i++)
            assert(fx_log[fail + 1 + i].event == starts[fail - 1 - i] + 1);
    }
    fx_reset(0x8108);
    fx_firmware_drivers_only = true;
    assert(init_module() == -ENODEV && !fx_events);
    fx_firmware_drivers_only = false;
}

/* Devices the probe refuses: nothing touched. */
static void refusals_before_the_device(void)
{
    fx_reset(0x8108);
    fx_in_table = false;
    assert(fx_probe() == -ENODEV);
    assert(fx_events == 2 && fx_log[0].event == E_MATCH && fx_log[1].event == E_DEV_WARN);

    fx_reset(0x8108);
    fx_epoch_bound = true;
    assert(fx_probe() == -EBUSY);
    assert(fx_events == 2 && fx_log[1].event == E_EPOCH_BOUND);

    /* No device memory or private data: no load, no unwind, no removal. */
    fx_reset(0x8108);
    fx_inject(E_PCIM_ENABLE, 1, -EIO);
    assert(fx_probe() == -EIO && fx_events == 3);
    fx_reset(0x8108);
    fx_inject(E_DMA_MASK, 1, -EIO);
    assert(fx_probe() == -EIO && fx_events == 4);
    fx_reset(0x8108);
    fx_inject(E_DEV_ALLOC, 1, -ENOMEM);
    assert(fx_probe() == -ENOMEM && fx_events == 5 && !fx_count(E_SET_DRVDATA));
}

/* The SGX identity gate: a core the engine does not know refuses the device with its console
 * kept. */
static void identity_gate_refusals(void)
{
    fx_reset(0x8108);
    fx_core_known = false;
    assert(fx_probe() == -EOPNOTSUPP);
    assert(fx_count(E_SGX_KNOWN) == 1 && fx_first(E_DO_INIT) < fx_first(E_SGX_KNOWN));
    fx_assert_kept_console();
}

/* Each earlier failure (MMIO maps, chip setup and its VBT, scratch page, GTT,
 * stolen memory, SGX directory and reset) returns its error before the gate is read. */
static void failures_before_the_gate(void)
{
    static const struct {
        enum event event;
        int nth, injected, ret;
    } failures[] = {
        {E_IOREMAP, 1, 0, -ENOMEM},          {E_IOREMAP, 2, 0, -ENOMEM},
        {E_CHIP_SETUP, 1, -ENODEV, -ENODEV}, {E_ALLOC_PAGE, 1, 0, -ENOMEM},
        {E_GTT_INIT, 1, -EIO, -EIO},         {E_GEM_INIT, 1, -EINVAL, -EINVAL},
        {E_SGX_INIT, 1, 0, -ENOMEM},         {E_DO_INIT, 1, -EIO, -EIO},
    };

    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        fx_reset(0x8108);
        fx_inject(failures[i].event, failures[i].nth, failures[i].injected);
        assert(fx_probe() == failures[i].ret);
        assert(fx_count(failures[i].event) == failures[i].nth);
        assert(!fx_count(E_SGX_KNOWN));
        fx_assert_kept_console();
    }
}

/* Cedarview: a firmware that lights only DisplayPort or eDP keeps its console. */
static void displayport_only(void)
{
    static const struct {
        u32 dp, other, enable;
        bool loads;
    } lit[] = {
        {DP_B, 0, 0, false},
        {DP_C, 0, 0, false},
        {0, 0, 0, true},
        {0, ADPA, ADPA_DAC_ENABLE, true},
        {DP_B, ADPA, ADPA_DAC_ENABLE, true},
        {DP_B, SDVOC, HDMIB_PORT_EN, true},
        {DP_C, SDVOB, HDMIB_PORT_EN, true},
        {DP_C, LVDS, LVDS_PORT_EN, true},
    };
    const u32 port = DP_PORT_EN;

    for (size_t i = 0; i < sizeof(lit) / sizeof(lit[0]); i++) {
        fx_reset(0x0be1);
        memset(fx_vdc, 0, sizeof(fx_vdc));
        if (lit[i].dp)
            memcpy(fx_vdc + lit[i].dp, &port, sizeof(port));
        if (lit[i].other)
            memcpy(fx_vdc + lit[i].other, &lit[i].enable, sizeof(lit[i].enable));
        assert(fx_probe() == (lit[i].loads ? 0 : -ENODEV));
        if (lit[i].loads) {
            assert(fx_priv.taken_over && fx_priv.regmap == cdv_regmap);
            assert(fx_count(E_CDV_SETUP) == 5);
            continue;
        }
        fx_assert_kept_console();
        assert(!fx_count(E_CDV_SETUP));
    }
    /* So does one whose graphics island stays off (test_cedarview.c). */
    fx_reset(0x0be1);
    fx_inject(E_CDV_SETUP, 1, -EIO);
    assert(fx_probe() == -EIO && fx_count(E_CDV_SETUP) == 1);
    fx_assert_kept_console();
    memset(fx_vdc, 0, sizeof(fx_vdc));
}

/* A passed gate: both removals once, in that order, after every check and
 * before the SGX bases, IRQs, CRTCs and the fbdev console. */
static void takeover_after_the_checks(unsigned short device)
{
    static const enum event order[] = {
        E_PCIM_ENABLE,    E_DMA_MASK,    E_DEV_ALLOC,  E_SET_MASTER,   E_IOREMAP,
        E_OPREGION_SETUP, E_CHIP_SETUP,  E_ALLOC_PAGE, E_GTT_INIT,     E_GEM_INIT,
        E_SLEEP_NOTE,     E_SGX_INIT,    E_DO_INIT,    E_SGX_KNOWN,    E_REMOVE_FB,
        E_REMOVE_PCI_FB,  E_SGX_BASES,   E_ACPI_VIDEO, E_VBLANK_INIT,  E_VDC_WRITE,
        E_IRQ_INSTALL,    E_COLOUR_INIT, E_ALLOC_WQ,   E_MODESET_INIT, E_FBDEV_INIT,
        E_POLL_INIT,      E_BL_HW_INIT,  E_ASLE,       E_DEVM_ACTION,  E_DEV_REGISTER,
        E_INFO,
    };

    fx_reset(device);
    assert(fx_probe() == 0);
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        assert(fx_first(order[i]) >= 0);
        assert(!i || fx_first(order[i - 1]) < fx_first(order[i]));
    }
    assert(fx_count(E_REMOVE_FB) == 1 && fx_count(E_REMOVE_PCI_FB) == 1 && fx_priv.taken_over);
    assert(fx_count(E_IOREMAP) == 2 && fx_count(E_FBDEV_INIT) == 1 && !fx_count(E_UNLOAD));
    /* The one line on system sleep, once the memory it checks is known. */
    assert(fx_count(E_SLEEP_NOTE) == 1);
    /* The interrupt registers are masked before the handler goes in. */
    assert(fx_count(E_VDC_WRITE) == 3 && fx_log[fx_first(E_VDC_WRITE)].arg == PSB_HWSTAM);
    assert(fx_log[fx_first(E_VDC_WRITE) + 1].arg == PSB_INT_ENABLE_R);
    assert(fx_log[fx_first(E_VDC_WRITE) + 2].arg == PSB_INT_MASK_R);
    assert(fx_pdev.drvdata == &fx_priv.dev && fx_priv.ops == &fx_ops);
    assert(fx_priv.num_pipe == fx_ops.pipes && fx_priv.dev.max_vblank_count == 0xffff);
    assert(fx_priv.chip_initialized && fx_priv.gtt_initialized && fx_priv.gem_initialized);
    if (device == 0x8108) {
        assert(!fx_count(E_DOMAIN_SLOT) && fx_priv.gmbus_reg == fx_priv.vdc_reg);
    } else {
        /* Oak Trail without the aux VDC and LPC GPIO: the primary VDC serves. */
        assert(fx_count(E_DOMAIN_SLOT) == 2 && fx_priv.aux_reg == fx_priv.vdc_reg);
        assert(fx_priv.gmbus_reg == fx_priv.aux_reg && !fx_priv.lpc_pdev);
    }
    /* The managed release is the unwind. */
    assert(fx_action == psb_device_release && fx_action_data == &fx_priv.dev);
    fx_action(fx_action_data);
    assert(fx_count(E_UNLOAD) == 1);
}

/* A removal that fails fails the load through the unwind; nothing after it. */
static void failed_removals(void)
{
    fx_reset(0x8108);
    fx_inject(E_REMOVE_FB, 1, -EBUSY);
    assert(fx_probe() == -EBUSY && !fx_priv.taken_over);
    assert(fx_count(E_REMOVE_FB) == 1 && !fx_count(E_REMOVE_PCI_FB));
    assert(fx_count(E_UNLOAD) == 1 && fx_log[fx_events - 1].event == E_UNLOAD);
    assert(!fx_count(E_SGX_BASES) && !fx_count(E_FBDEV_INIT) && !fx_count(E_DEV_REGISTER));

    fx_reset(0x8108);
    fx_inject(E_REMOVE_PCI_FB, 1, -ENOMEM);
    assert(fx_probe() == -ENOMEM && !fx_priv.taken_over);
    assert(fx_count(E_REMOVE_FB) == 1 && fx_count(E_REMOVE_PCI_FB) == 1);
    assert(fx_count(E_UNLOAD) == 1 && fx_log[fx_events - 1].event == E_UNLOAD);
    assert(!fx_count(E_SGX_BASES) && !fx_count(E_FBDEV_INIT) && !fx_count(E_DEV_REGISTER));
}

static int fx_backlight_sets(void)
{
    return fx_count(E_BL_SET);
}
static long fx_last_backlight_set(void)
{
    for (int i = fx_events - 1; i >= 0; i--)
        if (fx_log[i].event == E_BL_SET)
            return fx_log[i].arg;
    return -1;
}

/* What the user moves: the class device's level reaches the panel while the display is up, and is
 * read back. 1 is the darkest, a blanked panel's too, as the panel's own power turns it off. Each
 * access holds the display's power, and one that does not get it changes nothing. */
static void backlight_slider(struct drm_device *dev)
{
    const struct backlight_ops *ops = fx_backlight.ops;
    static const struct {
        int asked, level;
        bool blank;
    } step[] = {{35, 35, false}, {1, 1, false}, {0, 1, false}, {70, 1, true}, {100, 100, false}};

    fx_events = 0;
    for (int i = 0; i < (int)(sizeof(step) / sizeof(step[0])); i++) {
        fx_backlight.props.brightness = step[i].asked;
        fx_backlight.blank = step[i].blank;
        assert(!ops->update_status(&fx_backlight));
        assert(fx_backlight_sets() == i + 1 && fx_last_backlight_set() == step[i].level);
        assert(fx_log[fx_events - 3].event == E_DISPLAY_GET);
        assert(fx_log[fx_events - 1].event == E_DISPLAY_PUT);
        assert(ops->get_brightness(&fx_backlight) == step[i].level);
        assert(fx_count(E_DISPLAY_GET) == 2 * (i + 1) && fx_count(E_DISPLAY_PUT) == 2 * (i + 1));
    }
    for (int reads = 0; reads < 2; reads++) {
        fx_events = 0;
        fx_backlight.props.brightness = 20;
        fx_inject(E_DISPLAY_GET, 1, -EIO);
        assert((reads ? ops->get_brightness : ops->update_status)(&fx_backlight) == -EIO);
        assert(fx_events == 1 && fx_priv.backlight_level == 100);
    }
    /* the display off: the level waits for it */
    gma_backlight_disable(dev);
    assert(!ops->update_status(&fx_backlight) && fx_last_backlight_set() == 0);
    assert(ops->get_brightness(&fx_backlight) == 20);
    gma_backlight_enable(dev);
    assert(fx_last_backlight_set() == 20);
}

/* The panel's backlight: a failed ops->backlight_init leaves it uncontrolled
 * (the firmware's level) and the load succeeds with a warning; a failed class
 * device registration warns but keeps the hardware control. */
static void backlight_cases(void)
{
    struct drm_device *dev = &fx_priv.dev;

    fx_reset(0x8108);
    fx_inject(E_BL_HW_INIT, 1, -ENOENT);
    assert(fx_probe() == 0);
    assert(fx_count(E_BL_HW_INIT) == 1 && fx_count(E_WARN) == 1);
    assert(!strcmp(fx_warning, "no backlight device (-2)\n"));
    assert(fx_priv.backlight_uncontrolled && !fx_priv.backlight_device);
    assert(!fx_count(E_BL_REGISTER) && !fx_count(E_ACPI_REGISTER_BL) && !fx_count(E_ACPI_BL_INIT));
    assert(fx_count(E_ASLE) == 1 && fx_count(E_DEV_REGISTER) == 1 && !fx_count(E_UNLOAD));
    assert(fx_count(E_REMOVE_FB) == 1 && fx_count(E_REMOVE_PCI_FB) == 1);
    assert(fx_priv.backlight_enabled && fx_priv.backlight_level == 100);
    gma_backlight_disable(dev);
    assert(!fx_priv.backlight_enabled);
    gma_backlight_set(dev, 40);
    assert(fx_priv.backlight_level == 40);
    gma_backlight_enable(dev);
    assert(fx_priv.backlight_enabled);
    gma_backlight_set(dev, 60);
    assert(fx_priv.backlight_level == 60 && !fx_backlight_sets());

    /* A controlled panel: registered, ACPI's view added, every helper writes. */
    fx_reset(0x8108);
    assert(fx_probe() == 0);
    assert(!fx_count(E_WARN) && !fx_priv.backlight_uncontrolled);
    assert(fx_priv.backlight_device == &fx_backlight && fx_count(E_BL_REGISTER) == 1);
    assert(fx_count(E_ACPI_REGISTER_BL) == 1 && fx_count(E_ACPI_BL_INIT) == 1);
    gma_backlight_disable(dev);
    assert(fx_backlight_sets() == 1 && fx_last_backlight_set() == 0);
    gma_backlight_set(dev, 40);
    assert(fx_backlight_sets() == 1);
    gma_backlight_enable(dev);
    assert(fx_backlight_sets() == 2 && fx_last_backlight_set() == 40);
    gma_backlight_set(dev, 60);
    assert(fx_backlight_sets() == 3 && fx_last_backlight_set() == 60);
    backlight_slider(dev);
    fx_events = 0;
    gma_backlight_exit(dev);
    assert(fx_events == 2 && fx_log[0].event == E_BL_UNREGISTER);
    assert(fx_log[1].event == E_ACPI_BL_EXIT);

    /* No class device: a warning, the hardware control stays. */
    fx_reset(0x8108);
    fx_inject(E_BL_REGISTER, 1, -ENODEV);
    assert(fx_probe() == 0);
    assert(fx_count(E_WARN) == 1 && !strcmp(fx_warning, "no backlight device (-19)\n"));
    assert(!fx_priv.backlight_uncontrolled && !fx_priv.backlight_device);
    assert(!fx_count(E_ACPI_REGISTER_BL) && !fx_count(E_ACPI_BL_INIT));
    gma_backlight_set(dev, 30);
    assert(fx_backlight_sets() == 1 && fx_last_backlight_set() == 30);
    fx_events = 0;
    gma_backlight_exit(dev);
    assert(fx_events == 1 && fx_log[0].event == E_ACPI_BL_EXIT);

    /* No LVDS or MIPI connector: no backlight at all. */
    fx_reset(0x8108);
    fx_nconnectors = 1;
    assert(fx_probe() == 0);
    assert(!fx_count(E_BL_HW_INIT) && !fx_count(E_WARN) && !fx_priv.backlight_uncontrolled);
    assert(fx_count(E_ASLE) == 1);
}

/* A load that fails after the console was lit ends as a detach does: polling
 * stops, a hotplug on its way finishes, the CRTCs go off and the flip releases drain, before the
 * unwind. */
static void failures_after_the_console(void)
{
    static const enum event order[] = {E_FBDEV_INIT, E_POLL_INIT, E_POLL_FINI, E_HOTPLUG_FLUSH,
                                       E_SHUTDOWN,   E_DRAIN,     E_UNLOAD};

    for (int registered = 0; registered < 2; registered++) {
        fx_reset(0x8108);
        fx_inject(registered ? E_DEV_REGISTER : E_DEVM_ACTION, 1, registered ? -EIO : -ENOMEM);
        assert(fx_probe() == (registered ? -EIO : -ENOMEM));
        assert(fx_count(E_DEV_REGISTER) == registered);
        assert(fx_count(E_SHUTDOWN) == 1 && fx_count(E_DRAIN) == 1);
        /* The managed release unwinds a failed registration after the probe. */
        assert(fx_count(E_UNLOAD) == !registered);
        if (registered)
            fx_action(fx_action_data);
        for (size_t i = 1; i < sizeof(order) / sizeof(order[0]); i++)
            assert(fx_first(order[i - 1]) < fx_first(order[i]));
    }
}

#if LINUX_SERIES >= 606
/* Every part of the console and its client is gone and nothing names it. */
static void fx_assert_no_client(void)
{
    assert(!fx_client && !fx_client_live && !fx_helper_live && !fx_priv.dev.fb_helper);
    assert(!fx_fb.live && !fx_fbdev.registered);
}

/* The unload after a load whose console setup got as far as CONSOLE; a hotplug
 * brings it to LATER before that. */
static void unload_console(enum fx_console console, enum fx_console later)
{
    fx_reset(0x8108);
    fx_console = console;
    assert(fx_probe() == 0 && fx_client && fx_priv.dev.fb_helper == &fx_fb_helper);
    fx_console = later;
    fx_hotplug();
    assert(fx_disables == 1 && fx_fbdev.registered == (later == CONSOLE_FB));
    fx_action(fx_action_data);
    assert(fx_count(E_UNLOAD) == 1 && fx_count(E_FBDEV_FINI) == 1);
    fx_assert_no_client();
}

/* A console that cannot be made keeps the load and its client. The next hotplug
 * makes it, or fails AGAIN and is the last to try. */
static void failed_console(enum event event, enum fx_console console, bool again)
{
    fx_reset(0x8108);
    fx_console = console;
    fx_inject(event, 1, -ENODEV);
    assert(fx_probe() == 0 && fx_count(E_DEV_REGISTER) == 1);
    assert(fx_client && !fx_priv.dev.fb_helper && !fx_fb.live && !fx_fbdev.registered);
    fx_console = CONSOLE_FB;
    if (again)
        fx_inject(event, 2, -ENODEV);
    fx_hotplug();
    fx_hotplug();
    assert(fx_count(event) == 2 && fx_fbdev.registered == !again && fx_disables == 1);
    fx_action(fx_action_data);
    assert(fx_count(E_UNLOAD) == 1);
    fx_assert_no_client();
}

/* No client is no last close's finish: the load fails. */
static void failed_client(enum event event)
{
    fx_reset(0x8108);
    fx_inject(event, 1, -ENOMEM);
    assert(fx_probe() == -ENOMEM && fx_count(E_UNLOAD) == 1);
    assert(!fx_count(E_POLL_INIT) && !fx_count(E_BL_HW_INIT) && !fx_count(E_DEV_REGISTER));
    fx_assert_no_client();
}

static void console_cases(void)
{
    unload_console(CONSOLE_FB, CONSOLE_FB);
    /* No connected output, or fbdev emulation off; or the first output came later. */
    unload_console(CONSOLE_NONE, CONSOLE_NONE);
    unload_console(CONSOLE_NONE, CONSOLE_FB);

    failed_client(E_FBDEV_ALLOC);
    failed_client(E_FBDEV_CLIENT);
    for (int again = 0; again < 2; again++) {
        failed_console(E_FBDEV_HELPER, CONSOLE_NONE, again);
        failed_console(E_FBDEV_INIT, CONSOLE_NONE, again);
        failed_console(E_FBDEV_INIT, CONSOLE_FBDEV, again);
        /* The framebuffer was made, its device not registered. */
        failed_console(E_FBDEV_INIT, CONSOLE_FB, again);
    }

    /* A later failure ends the client its setup registered. */
    fx_reset(0x8108);
    fx_inject(E_DEV_REGISTER, 1, -EIO);
    assert(fx_probe() == -EIO && fx_client && !fx_count(E_UNLOAD));
    fx_action(fx_action_data);
    assert(fx_count(E_UNLOAD) == 1);
    fx_assert_no_client();

    /* An open framebuffer device keeps the console's parts until its close. */
    fx_reset(0x8108);
    assert(fx_probe() == 0);
    fx_fbdev_open = true;
    fx_action(fx_action_data);
    assert(!fx_client && fx_client_live && fx_helper_live && fx_fb.live);
    fx_fbdev_close();
    fx_assert_no_client();
}
#else
/* Every part of the console is gone and nothing names it. */
static void fx_assert_no_console(void)
{
    assert(!fx_priv.fb_helper && !fx_priv.dev.fb_helper && !fx_helper_live);
    assert(!fx_fb.live && !fx_fbdev.registered);
}

/* The unload after a load whose fbdev setup got as far as CONSOLE; a hotplug
 * may bring it to LATER before that. */
static void unload_console(enum fx_console console, enum fx_console later)
{
    fx_reset(0x8108);
    fx_console = console;
    assert(fx_probe() == 0 && !fx_count(E_WARN));
    assert(fx_helper_live && fx_priv.fb_helper == &fx_fb_helper);
    if (later != console)
        fx_make_console(later, later == CONSOLE_FB);
    fx_action(fx_action_data);
    assert(fx_count(E_UNLOAD) == 1 && fx_count(E_FBDEV_FINI) == 1);
    fx_assert_no_console();
    /* The managed release after a PCI shutdown finds nothing left. */
    fx_action(fx_action_data);
    assert(fx_count(E_FBDEV_FINI) == 1);
}

/* A failed fbdev setup releases what it made, and the load goes on without a
 * console; the unload then has none to end. */
static void failed_console(enum event event, enum fx_console console, int injected, int ret)
{
    char warning[sizeof(fx_warning)];
    int finis;

    fx_reset(0x8108);
    fx_console = console;
    fx_inject(event, 1, injected);
    assert(fx_probe() == 0);
    fx_assert_no_console();
    snprintf(warning, sizeof(warning), "no fbdev console (%d)\n", ret);
    assert(fx_count(E_WARN) == 1 && !strcmp(fx_warning, warning));
    assert(fx_count(E_POLL_INIT) == 1 && fx_count(E_DEV_REGISTER) == 1 && !fx_count(E_UNLOAD));
    finis = fx_count(E_FBDEV_FINI);
    fx_action(fx_action_data);
    assert(fx_count(E_UNLOAD) == 1 && fx_count(E_FBDEV_FINI) == finis);
}

static void console_cases(void)
{
    unload_console(CONSOLE_FB, CONSOLE_FB);
    /* No connected output since the load, or fbdev emulation off. */
    unload_console(CONSOLE_NONE, CONSOLE_NONE);
    /* The first output came later: its setup passed, or failed over a
     * framebuffer device that was never registered. */
    unload_console(CONSOLE_NONE, CONSOLE_FB);
    unload_console(CONSOLE_NONE, CONSOLE_FBDEV);

    failed_console(E_FBDEV_ALLOC, CONSOLE_NONE, 0, -ENOMEM);
    failed_console(E_FBDEV_HELPER, CONSOLE_NONE, -ENOMEM, -ENOMEM);
    failed_console(E_FBDEV_INIT, CONSOLE_NONE, -ENOMEM, -ENOMEM);
    failed_console(E_FBDEV_INIT, CONSOLE_FBDEV, -EINVAL, -EINVAL);
    /* The framebuffer was made, its device not registered. */
    failed_console(E_FBDEV_INIT, CONSOLE_FB, -ENODEV, -ENODEV);
}
#endif

int main(void)
{
    module_entry();
    refusals_before_the_device();
    identity_gate_refusals();
    failures_before_the_gate();
    displayport_only();
    takeover_after_the_checks(0x8108);
    takeover_after_the_checks(0x4100);
    /* HW-TNC-013: Tunnel Creek with a console; drm_kms_helper_poll_init checks that the poll starts. */
    fx_reset(0x4108);
    assert(fx_probe() == 0 && fx_count(E_FBDEV_INIT) == 1 && fx_count(E_POLL_INIT) == 1);
    failed_removals();
    failures_after_the_console();
    backlight_cases();
    console_cases();
    puts("probe takeover PASS");
    return 0;
}
