// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* RAM edges for the bodies of kernel/gma500. */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "poulsback_vm_layout.h"
#include "poulsback_twod.h"

typedef uint64_t resource_size_t;
typedef uint32_t u32;
typedef unsigned long long u64;
typedef uint16_t u16;
typedef uint8_t u8;
#define __iomem
#define __force
#define PAGE_SHIFT 12
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define PSB_PTE_VALID 1U
#define PSB_PTE_WO 2U
#define PSB_PTE_RO 4U
#define PSB_PTE_CACHED 8U
#define PSB_MMU_CACHED_MEMORY 1U
#define PSB_MMU_RO_MEMORY 2U
#define PSB_MMU_WO_MEMORY 4U
#define PSB_GTT_RESOURCE 3
#define PSB_GATT_RESOURCE 2
#define PSB_MMIO_RESOURCE 0
#define PSB_VDC_SIZE 0x80000U
#define PSB_GMCH_CTRL 0x52
#define _PSB_GMCH_ENABLED 4U
#define PSB_PGETBL_CTL 0x2020
#define _PSB_PGETBL_ENABLED 1U
#define PSB_BSM 0x5c
#define PSB_ASLS 0xfc
#define PCI_COMMAND 4
#define PCI_COMMAND_MEMORY 2U
#define PCI_COMMAND_MASTER 4U
#define PCI_COMMAND_INTX_DISABLE 0x400U
#define PCI_PM_CTRL 4
#define PCI_PM_CTRL_STATE_MASK 3U
#define PCI_D0 0
#define PCI_D3hot 3
typedef unsigned int pci_power_t;
#define PCI_BASE_ADDRESS_0 0x10
#define PCI_BASE_ADDRESS_SPACE 1U
#define PCI_BASE_ADDRESS_MEM_TYPE_MASK 6U
#define PCI_BASE_ADDRESS_MEM_MASK (~0xfU)
#define PM_SUSPEND_ON 0
#define PM_SUSPEND_TO_IDLE 1
#define PM_SUSPEND_MEM 3
#define KOBJ_CHANGE 2
#define U32_MAX UINT32_MAX
#define U16_MAX UINT16_MAX
#define SZ_1M (1U << 20)
#define SZ_4M (4U << 20)
#define SZ_8M (8U << 20)
#define SZ_128M (128U << 20)
#define SZ_256M (256U << 20)
#define IORESOURCE_MEM 0x200U
#define BUG_ON(v) assert(!(v))
#define POULSBACK_ERRSITE(v) (v)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#include "sleep-pci-defines.current.inc"
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#ifndef GTT_EXPECT_LOCK
#define GTT_EXPECT_LOCK 1
#endif

struct drm_display_mode {
    int hdisplay, vdisplay;
};
#include "display-geometry.current.inc"

struct pci_dev;
struct drm_crtc;
struct drm_encoder;
struct kobject {
    int unused;
};
struct device {
    struct pci_dev *pci;
    struct kobject kobj;
};
struct drm_minor {
    struct device *kdev;
};
struct drm_device {
    struct device *dev;
    struct drm_minor *primary;
    unsigned int event_lock;
    struct {
        struct drm_crtc *crtc_list;
        struct drm_encoder *encoder_list;
        bool poll_running;
    } mode_config;
};
struct drm_plane;
struct drm_framebuffer;
struct drm_plane_state {
    struct drm_framebuffer *fb;
    unsigned int src_x, src_y;
};
struct drm_crtc_state {
    bool enable, active;
    struct drm_display_mode mode, adjusted_mode;
    bool mode_changed;
};
struct drm_modeset_lock {
    bool locked;
};
struct drm_plane {
    struct drm_modeset_lock mutex;
    struct drm_framebuffer *fb;
    struct drm_plane_state *state;
};
struct drm_crtc {
    struct drm_device *dev;
    struct drm_plane *primary, *cursor;
    struct drm_modeset_lock mutex;
    struct drm_crtc_state *state;
    struct drm_crtc *next;
};
struct gma_crtc {
    struct drm_crtc base;
    int pipe, panel_dpms;
    bool active, vblank_constants, programmed, cursor_lost, mode_failed;
};
static struct gma_crtc *to_gma_crtc(struct drm_crtc *crtc)
{
    return container_of(crtc, struct gma_crtc, base);
}
#define drm_for_each_crtc(crtc, dev)                                                               \
    for ((crtc) = (dev)->mode_config.crtc_list; (crtc); (crtc) = (crtc)->next)
struct resource {
    resource_size_t start, end;
    const char *name;
    unsigned long flags;
    struct resource *child, *sibling;
};
struct pci_dev {
    struct device dev;
    struct drm_device *drm;
    u16 device;
    struct resource resource[6];
    resource_size_t length[6];
    unsigned int pm_cap;
    bool state_saved;
};
struct page {
    uint32_t pfn;
};
struct mutex {
    unsigned int held, initialized;
};
#include "gtt-struct.current.inc"
struct psb_ops {
    int (*power_up)(struct drm_device *dev);
    int (*restore_regs)(struct drm_device *dev);
    int (*save_regs)(struct drm_device *dev);
    int (*power_down)(struct drm_device *dev);
    void (*save_crtc)(struct drm_crtc *crtc);
    void (*restore_crtc)(struct drm_crtc *crtc);
    int (*sgx_power)(struct drm_device *dev, bool on);
    int mmio_size;
    u32 pgetbl_mask, max_vblank_count;
    bool (*sleep_supported)(struct drm_device *dev);
    int (*sleep_window)(struct drm_device *dev, bool resume, u32 *aperture, u32 *window,
                        bool *unknown);
    int (*sleep_ports)(struct drm_device *dev, bool resume, bool *unknown);
    int (*sleep_blank)(struct drm_device *dev);
    int (*sleep_gtt_wake)(struct drm_device *dev, u32 root, bool *unknown);
    bool sleep_no_gtt_bars, sleep_pipes_off;
    int (*hotplug)(struct drm_device *dev);
    void (*sleep_probe)(struct drm_device *dev);
};
struct poulsback_display_owner;
struct psb_intel_mode_device {
    u32 saveBLC_PWM_CTL;
    int backlight_duty_cycle;
    bool backlight_initialized;
    struct mutex backlight_lock;
};
struct bdb_lvds_backlight {
    int pol;
};
struct psb_state {
    u32 saveDSPARB, saveDSPFW1, saveDSPFW2, saveDSPFW3, saveDSPFW4, saveDSPFW5, saveDSPFW6;
    u32 saveCHICKENBIT;
};
struct drm_psb_private {
    struct poulsback_display_owner *poulsback_display_owners[2];
    struct drm_device dev;
    struct psb_gtt gtt;
    struct psb_intel_mode_device mode_dev;
    struct bdb_lvds_backlight *lvds_bl;
    struct {
        u32 saveBLC_PWM_CTL;
        struct psb_state psb;
    } regs;
    int backlight_duty_cycle;
    u32 irqmask_lock, poulsback_fifo_lock;
    struct page *scratch_page;
    u32 *gtt_map;
    struct mutex gtt_mutex;
    struct resource *gtt_mem;
    u16 gmch_ctrl;
    u32 pge_ctl;
    u32 stolen_base;
    unsigned long vram_stolen_size;
    void *vram_addr;
    struct mutex mmap_mutex;
    struct page *tnc_gtt_table;
    unsigned int tnc_gtt_order;
    resource_size_t vdc_phys_start;
    u32 apm_base, ospm_base;
    struct {
        void *header;
        u32 asls;
    } opregion;
    const struct psb_ops *ops;
    u32 *poulsback_sleep_gtt;
    u32 poulsback_sleep_entries;
    u16 poulsback_sleep_gmch;
    bool cdv_sleep;
    int poulsback_sleep_error;
    bool poulsback_sleeping, poulsback_restored, poulsback_poweroff_entered,
        poulsback_sleep_prepared, poulsback_display_cycling;
    bool poulsback_display_island_unknown;
    struct mutex poulsback_island_lock;
    bool use_msi, poulsback_intx_inhibited, poulsback_intx_original_disabled;
    void *poulsback_pm_i2c_owner;
    unsigned int poulsback_display_users, poulsback_display_bindings;
    struct drm_crtc *pipe_to_crtc_mapping[2];
    struct workqueue_struct *poulsback_display_wq;
    struct drm_atomic_state *poulsback_quiesced;
};

static struct drm_psb_private owner;
static struct pci_dev host_pci;
static struct page scratch = {0x12345U};
static u32 *allocation;
static size_t capacity, writes, reads, map_calls, unmaps;
static size_t last_index, final_read_index;
static unsigned int config_read_error, config_write_error, map_error;
static unsigned int config_reads, config_writes, mmio_reads, mmio_writes;
static int pm_suspend_target_state;
static u16 gmch;
static u32 pgetbl;
static struct page owned_page;
static bool owned_alloc_error, owned_uc, owned_uc_error;
static unsigned int owned_allocs, owned_frees, owned_wb, owned_order, owned_uc_pages;
static u32 owned_pgetbl_at_free;
static size_t owned_writes_at_root;
static bool post_read, table_locked, expect_clear_lock;
static unsigned int checks;
static unsigned int restore_calls, irq_calls, power_calls;
static int restore_error, irq_error;
static bool sleep_io, corrupt_sleep_read;
static bool snapshot_bad_read, snapshot_bad_persistent, asls_read_error;
static unsigned int snapshot_bad_reads;
static u32 retired_flip; /* the GTT word it unmaps */
/* System sleep's display park: a 1000 Hz clock unless tick models jiffy
 * rounding; per pipe the prepare calls a flip stays pending; releases queued on
 * the display queue; a retirement in it; users that leave on their own. */
static unsigned long jiffies;
static struct {
    unsigned int tick, sleeps, flushes, released, leave_after;
    unsigned int flip_pending[2], queued, retiring, retire_reads;
    unsigned int parked_logs, expiry_logs, window_index, release_retires;
    unsigned int logged[4]; /* the last park line's numbers after its first */
    u32 window_word, binding_index, binding_word;
    bool lid_user, lid_rearm, retire_delayed;
    bool unknown_at_leave; /* the leaving user is a cycle that ended unknown */
} park;
/* An overlay with a picture, which leaves after so many waits (0: never). */
static struct {
    bool retained;
    unsigned int leave_after, sleeps;
} overlay;
static bool poulsback_overlay_retained(struct drm_device *dev)
{
    (void)dev;
    return overlay.retained;
}
static struct {
    /* Oak Trail; `unsupported`: a board of it whose ports or memory do not admit sleep. */
    bool unsupported, oaktrail, unbound, lost, retained, allocation_error, root_write_ignored;
    bool root_enable_ignored, asls_write_ignored, pci_d3_ignored;
    bool flip_release_queued;
    bool real_panel;
    bool irq_masked, irq_requested, engine_restored, intx_fail_on_publish, peer_pending;
    int prepare_error, video_error, suspend_error, resume_error, save_error, down_error, up_error;
    /* The video unit's resume error, and the engine left off (wedged) with an error. */
    int video_resume_error;
    bool engine_wedged;
    /* The refusal uevents of the card (POULSBACK_SLEEP=<reason>) and the last one. */
    unsigned int uevents;
    char uevent[32];
    /* The test's own: a restore that kept stolen memory (a failed power-off). */
    bool stolen_kept;
    int irq_mask_error, irq_publish_error, sgx_off_error, ports_error, blank_error;
    int pci_save_error, pci_suspend_error, sgx_error, stolen_error;
    unsigned int module_refs, device_refs, allocations, frees, completes, losses;
    unsigned int prepares, suspends, resumes, saves, downs, pci_suspends;
    unsigned int pci_saves, asls_writes, bsm_writes, pci_pins;
    u16 gmch_write_xor;
    unsigned int irq_uninstalls, sgx_calls, sgx_off_calls, poll_disables, poll_enables;
    unsigned int irq_frees, irq_publishes, irq_cancel_publishes, vblank_offs, vblank_ons, off_mask,
        on_mask;
    unsigned int lid_pauses, lid_resumes, asle_pauses, asle_resumes;
    unsigned int crtc_saves, crtc_restores, display_reads, priority_sets, priority_after;
    unsigned int port_checks, port_resumes, blanks, msac_reads, irq_holds, irq_seals, irq_unseals;
    bool expect_sealed, vblank_disable_pending, apm_mismatch, ospm_mismatch;
    bool bar_read_error, runtime_gmch_read_error, sch_ro_gmch, bsm_write_ignored, intx_ignore_write,
        intx_fail_after_install, intx_fail_after_unseal, intx_lose_after_install, gmch_write_error;
    unsigned int intx_reads, intx_writes, intx_fail_read, intx_lose_read;
    u16 command_write_drops; /* bits of PCI_COMMAND that a write leaves clear */
    /* The seal whose drain services an unowned SGX event (source FAULT). */
    unsigned int fault_at_seal;
    u32 stolen, asls, bar_config[4], ospm_status;
    unsigned int port_reads;
    /* A hibernation image's return (gma_system_restore). */
    unsigned int cache_flushes, console_clears, cursor_loads, mailbox_restores, level_restores;
    struct drm_framebuffer *cursor_loaded;
    u16 command, saved_command, pmcsr;
    u8 msac;
} sleep_model;

#define CHECK(v)                                                                                   \
    do {                                                                                           \
        assert(v);                                                                                 \
        checks++;                                                                                  \
    } while (0)
static struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    return container_of(dev, struct drm_psb_private, dev);
}
static struct pci_dev *to_pci_dev(struct device *dev)
{
    return dev->pci;
}
static uint32_t page_to_pfn(const struct page *p)
{
    return p->pfn;
}
static resource_size_t pci_resource_start(struct pci_dev *p, unsigned int index)
{
    return p->resource[index].start;
}
static resource_size_t pci_resource_len(struct pci_dev *p, unsigned int index)
{
    return p->length[index];
}
static unsigned long pci_resource_flags(struct pci_dev *p, unsigned int index)
{
    CHECK(p == &host_pci);
    return p->resource[index].flags;
}
static resource_size_t pci_bus_address(struct pci_dev *p, unsigned int index)
{
    CHECK(p == &host_pci);
    return p->resource[index].start;
}
/* With tracking on, each allocation starts after the last one (the root's first gap
 * while nothing is freed, as at load); off, every allocation sees an empty root. */
static bool allocations_tracked;
static resource_size_t allocations_next;
static int allocate_resource(struct resource *root, struct resource *r, resource_size_t size,
                             resource_size_t begin, resource_size_t end, resource_size_t align,
                             void *a, void *b)
{
    (void)root;
    (void)a;
    (void)b;
    if (allocations_tracked && begin < allocations_next)
        begin = allocations_next;
    if (align)
        begin = (begin + align - 1) & ~(align - 1);
    if (!size || begin > end || size - 1 > end - begin)
        return -EBUSY;
    r->start = begin;
    r->end = begin + size - 1;
    if (allocations_tracked)
        allocations_next = r->end + 1;
    return 0;
}
static void mutex_init(struct mutex *m)
{
    CHECK(!m->initialized);
    m->initialized = 1;
}
static void mutex_destroy(struct mutex *m)
{
    CHECK(m->initialized && !m->held);
    m->initialized = 0;
}
static void mutex_lock(struct mutex *m)
{
    CHECK(m->initialized && !m->held);
    m->held = 1;
    table_locked = true;
}
static void mutex_unlock(struct mutex *m)
{
    CHECK(m->held);
    m->held = 0;
    table_locked = false;
}
static void message(const void *dev, const char *format, ...)
{
    va_list args;
    unsigned int n = 0, i;
    (void)dev;
    if (strstr(format, "GEM binding(s) parked"))
        park.parked_logs++, n = 2;
    if (strstr(format, "display still in use after"))
        park.expiry_logs++, n = 4;
    va_start(args, format);
    for (i = 0; i < n; i++)
        park.logged[i] = va_arg(args, unsigned int);
    va_end(args);
}
#define dev_dbg(...) message(__VA_ARGS__)
#define dev_err(...) message(__VA_ARGS__)
#define drm_dbg(...) message(__VA_ARGS__)
#define drm_warn(...) message(__VA_ARGS__)
static int pcibios_err_to_errno(int ret)
{
    return ret ? -EIO : 0;
}
static int pci_read_config_word(struct pci_dev *p, int where, u16 *out)
{
    if (sleep_model.expect_sealed && where != PCI_COMMAND)
        CHECK(owner.poulsback_sleeping && sleep_model.irq_seals == 1);
    CHECK(p == &host_pci);
    config_reads++;
    if (config_read_error || (sleep_model.runtime_gmch_read_error && where == PSB_GMCH_CTRL))
        return 1;
    if (where == PCI_COMMAND) {
        sleep_model.intx_reads++;
        if (sleep_model.intx_fail_read == sleep_model.intx_reads)
            return 1;
        if (sleep_model.intx_lose_read == sleep_model.intx_reads)
            sleep_model.command &= ~PCI_COMMAND_INTX_DISABLE;
        *out = sleep_model.command;
    } else if (p->pm_cap && where == (int)p->pm_cap + PCI_PM_CTRL)
        *out = sleep_model.pmcsr;
    else {
        CHECK(where == PSB_GMCH_CTRL);
        *out = gmch;
    }
    return 0;
}
static int pci_write_config_word(struct pci_dev *p, int where, u16 value)
{
    CHECK(p == &host_pci && (where == PSB_GMCH_CTRL || where == PCI_COMMAND));
    config_writes++;
    if (config_write_error)
        return (int)config_write_error;
    if (sleep_model.gmch_write_error && where == PSB_GMCH_CTRL)
        return 1;
    if (where == PCI_COMMAND) {
        sleep_model.intx_writes++;
        if (!sleep_model.intx_ignore_write)
            sleep_model.command = value & ~sleep_model.command_write_drops;
    } else {
        gmch = sleep_model.sch_ro_gmch ? (u16)(value & ~_PSB_GMCH_ENABLED) : value;
        gmch ^= sleep_model.gmch_write_xor;
    }
    return 0;
}
static u32 register_read(struct drm_psb_private *p, u32 where)
{
    CHECK(p == &owner && where == PSB_PGETBL_CTL);
    mmio_reads++;
    return pgetbl;
}
static void register_write(struct drm_psb_private *p, u32 value, u32 where)
{
    CHECK(p == &owner && where == PSB_PGETBL_CTL);
    mmio_writes++;
    owned_writes_at_root = writes;
    if (!sleep_model.root_write_ignored)
        pgetbl = value;
    if (sleep_model.root_enable_ignored)
        pgetbl &= ~_PSB_PGETBL_ENABLED;
}
#define PSB_RVDC32(where) register_read(dev_priv, (where))
#define PSB_WVDC32(value, where) register_write(dev_priv, (value), (where))
static void *ioremap(resource_size_t start, unsigned long bytes)
{
    size_t i;
    map_calls++;
    CHECK(start == (pgetbl & PAGE_MASK));
    CHECK(bytes && bytes / sizeof(u32) <= 262144);
    if (map_error)
        return NULL;
    capacity = bytes / sizeof(u32);
    allocation = malloc((capacity + 2) * sizeof(u32));
    CHECK(allocation);
    for (i = 0; i < capacity + 2; i++)
        allocation[i] = 0xdeadbeefU;
    return allocation + 1;
}
static void iounmap(void *ptr)
{
    CHECK(ptr == allocation + 1);
    unmaps++;
    free(allocation);
    allocation = NULL;
}
static void iowrite32(u32 value, u32 *where)
{
    CHECK(allocation && where >= allocation + 1 && where <= allocation + capacity);
    CHECK(!owned_allocs || owned_uc);
    CHECK(sleep_io || !post_read);
    CHECK(table_locked || !expect_clear_lock);
    *where = value;
    last_index = (size_t)(where - (allocation + 1));
    writes++;
}
static u32 ioread32(const u32 *where)
{
    CHECK(allocation && where >= allocation + 1 && where <= allocation + capacity);
    CHECK(sleep_io || (writes && (size_t)(where - (allocation + 1)) == last_index));
    CHECK(table_locked || !expect_clear_lock);
    final_read_index = last_index;
    reads++;
    post_read = true;
    if (snapshot_bad_read && where == owner.gtt_map + 7) {
        snapshot_bad_reads++;
        if (!snapshot_bad_persistent)
            snapshot_bad_read = false;
        return U32_MAX;
    }
    return *where ^ (sleep_io && corrupt_sleep_read ? 1U : 0U);
}

/* HW-TNC-005: the owned table's RAM: one order-sized block, zeroed, whose
 * cache mode and release order the tests record. */
#define GFP_KERNEL 0
#define __GFP_DMA32 0x4u
#define POULSBACK_VM_GFP (GFP_KERNEL | __GFP_DMA32) /* poulsback_vm_layout.h */
#define __GFP_ZERO 2U
#define dev_info(...) message(__VA_ARGS__)
static __attribute__((unused)) unsigned int get_order(resource_size_t bytes)
{
    unsigned int order = 0;
    while (((resource_size_t)PAGE_SIZE << order) < bytes)
        order++;
    return order;
}
static __attribute__((unused)) struct page *alloc_pages(unsigned int gfp, unsigned int order)
{
    size_t i;
    CHECK(gfp == (GFP_KERNEL | __GFP_DMA32 | __GFP_ZERO) && !allocation);
    owned_allocs++;
    if (owned_alloc_error)
        return NULL;
    owned_order = order;
    capacity = (PAGE_SIZE << order) / sizeof(u32);
    allocation = malloc((capacity + 2) * sizeof(u32));
    CHECK(allocation);
    allocation[0] = allocation[capacity + 1] = 0xdeadbeefU;
    for (i = 1; i <= capacity; i++)
        allocation[i] = 0;
    return &owned_page;
}
static __attribute__((unused)) resource_size_t page_to_phys(struct page *p)
{
    CHECK(p == &owned_page);
    return (resource_size_t)p->pfn << PAGE_SHIFT;
}
static __attribute__((unused)) void *page_address(struct page *p)
{
    CHECK(p == &owned_page && allocation);
    return allocation + 1;
}
static __attribute__((unused)) int set_pages_uc(struct page *p, unsigned int pages)
{
    CHECK(p == &owned_page && pages == 1U << owned_order && !writes);
    owned_uc_pages = pages;
    if (owned_uc_error)
        return -EINVAL;
    owned_uc = true;
    return 0;
}
static __attribute__((unused)) int set_pages_wb(struct page *p, unsigned int pages)
{
    CHECK(p == &owned_page && pages == 1U << owned_order);
    owned_wb++;
    owned_uc = false;
    return 0;
}
static __attribute__((unused)) void __free_pages(struct page *p, unsigned int order)
{
    CHECK(p == &owned_page && order == owned_order && allocation && !owned_uc);
    owned_frees++;
    owned_pgetbl_at_free = pgetbl;
    free(allocation);
    allocation = NULL;
}

/* Whether the page of the GTT root is system RAM. */
static bool root_in_ram;
static unsigned long root_asked;
static __attribute__((unused)) bool page_is_ram(unsigned long pfn)
{
    root_asked = pfn;
    return root_in_ram;
}

#include "chip-tnc.current.inc"
static bool tnc_gtt_firmware_root(struct drm_psb_private *dev_priv);
static int tnc_gtt_own(struct drm_psb_private *dev_priv);
static void tnc_gtt_disown(struct drm_psb_private *dev_priv);
#include "gtt.current.inc"
#include "tnc-gtt.current.inc"
#include "gem-stolen.current.inc"

/* The card device whose kobject carries the sleep refusal uevents. */
static struct device card_device;
static struct drm_minor card_minor = {.kdev = &card_device};
static void reset(unsigned int aperture_mb, unsigned int storage_pages)
{
    CHECK(!allocation);
    memset(&owner, 0, sizeof(owner));
    memset(&host_pci, 0, sizeof(host_pci));
    owner.dev.dev = &host_pci.dev;
    owner.dev.primary = &card_minor;
    owner.scratch_page = &scratch;
    host_pci.dev.pci = &host_pci;
    host_pci.drm = &owner.dev;
    host_pci.resource[PSB_GTT_RESOURCE].start = 0x30000000;
    host_pci.length[PSB_GTT_RESOURCE] = (resource_size_t)storage_pages << PAGE_SHIFT;
    host_pci.resource[PSB_GATT_RESOURCE].start = 0x40000000;
    host_pci.length[PSB_GATT_RESOURCE] = (resource_size_t)aperture_mb << 20;
    host_pci.resource[PSB_GATT_RESOURCE].end = 0x40000000 + host_pci.length[PSB_GATT_RESOURCE] - 1;
    gmch = 0x50;
    pgetbl = 0x1f000000U;
    capacity = writes = reads = map_calls = unmaps = 0;
    config_reads = config_writes = mmio_reads = mmio_writes = 0;
    config_read_error = config_write_error = map_error = 0;
    post_read = table_locked = false;
    expect_clear_lock = GTT_EXPECT_LOCK;
}
static void release_owner(void);
/* The real init/reset bodies use only these explicit CPU MMIO boundaries. */
static bool finish_budget_test;
static unsigned int finish_budget_calls[2], finish_budget_sleeps;
static unsigned int sgx_resets, epoch_binds;
#define spin_lock_init(p) (*(p) = 0)
/* One poll of a framebuffer retirement (a delayed work on the display queue):
 * the last ends it and drops the display user it holds; any other requeues it
 * 5 ms later, which a flush does not wait for. */
static void park_retire_poll(void)
{
    park.retire_reads++;
    park.retire_delayed = --park.retiring;
    if (park.retiring)
        return;
    CHECK(owner.poulsback_display_users);
    owner.poulsback_display_users--;
}
static void msleep(unsigned int milliseconds)
{
    if (finish_budget_test) {
        CHECK(milliseconds == 5);
        CHECK(++finish_budget_sleeps <= 100);
    } else if (owner.poulsback_sleep_prepared && !owner.poulsback_sleeping) {
        /* Prepare's wait for transient display users. */
        CHECK(milliseconds == 5 && !owner.dev.event_lock);
        jiffies += park.tick ? park.tick : 5;
        CHECK(++park.sleeps <= 201);
        if (park.retire_delayed)
            park_retire_poll();
        if (park.leave_after && park.sleeps == park.leave_after) {
            CHECK(owner.poulsback_display_users);
            owner.poulsback_display_users--;
            if (park.unknown_at_leave)
                owner.poulsback_display_island_unknown = true;
        }
    } else if (overlay.retained) {
        CHECK(milliseconds == 5);
        jiffies += 5;
        CHECK(++overlay.sleeps <= 201);
        if (overlay.sleeps == overlay.leave_after)
            overlay.retained = false;
    } else {
        CHECK(milliseconds == 1);
    }
}
static int poulsback_epoch_bind(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && sgx_resets == 1);
    epoch_binds++;
    return 0;
}
static void poulsback_sgx_reset(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    sgx_resets++;
}
#include "probe.current.inc"

#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((__typeof__(x))(a) - 1))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define SZ_256K 0x40000U
#define SZ_32M 0x2000000U
struct drm_client_dev {
    struct drm_device *dev;
    struct drm_file *file;
};
struct drm_fb_helper {
    struct drm_device *dev;
    struct fb_info *info;
    struct drm_framebuffer *fb;
    struct drm_client_dev client;
};
struct drm_fb_helper_surface_size {
    u32 surface_width, surface_height, surface_bpp, surface_depth;
};
/* gem.c's psb_gem_create over the real psb_gtt_allocate_resource (a pool, nothing freed). */
struct drm_gem_object {
    size_t size;
};
struct psb_gem_object {
    struct resource resource;
    u32 offset;
    struct drm_gem_object base;
    bool stolen;
};
struct drm_framebuffer {
    struct drm_gem_object *obj[4];
    bool typed;
    struct drm_device *dev;
};
#define to_psb_gem_object(o) container_of(o, struct psb_gem_object, base)
static bool console_allocate; /* the console's backing comes from the GTT */
static struct psb_gem_object gem_objects[5];
static size_t gem_objects_used;
static bool IS_ERR(const void *p)
{
    return (uintptr_t)p >= (uintptr_t)-4095;
}
static long PTR_ERR(const void *p)
{
    return (long)(intptr_t)p;
}
static struct psb_gem_object *psb_gem_create(struct drm_device *dev, u64 size, const char *name,
                                             bool stolen, u32 align)
{
    struct psb_gem_object *pobj;
    int ret;
#if LINUX_SERIES >= 606
    if (!console_allocate)
        return size > to_drm_psb_private(dev)->vram_stolen_size
                   ? (struct psb_gem_object *)(intptr_t)-EBUSY
                   : &gem_objects[0];
#endif
    CHECK(gem_objects_used < sizeof(gem_objects) / sizeof(gem_objects[0]));
    pobj = &gem_objects[gem_objects_used++];
    ret = psb_gtt_allocate_resource(to_drm_psb_private(dev), &pobj->resource, name, size, align,
                                    stolen, &pobj->offset);
    return ret ? (struct psb_gem_object *)(intptr_t)ret : pobj;
}
#include "console-stolen.current.inc"

/* A dumb buffer's size, past which no page may be written: the pages asked for hold every row. */
static u64 dumb_bytes; /* what the object was asked for; 0: never */
static struct psb_gem_object *dumb_object(struct drm_device *dev, u64 size, const char *name,
                                          bool stolen, u32 align)
{
    static struct psb_gem_object object;
    (void)dev, (void)name;
    CHECK(!stolen && align == PAGE_SIZE);
    dumb_bytes = size;
    return &object;
}
static int drm_gem_handle_create(struct drm_file *file, struct drm_gem_object *obj, u32 *handle)
{
    (void)file, (void)obj;
    *handle = 1;
    return 0;
}
static void drm_gem_object_put(struct drm_gem_object *obj)
{
    (void)obj;
}
#define psb_gem_create dumb_object
#include "gem-dumb.current.inc"
#undef psb_gem_create
static void dumb_sizes(void)
{
    static const struct {
        u32 width, height, bpp, pitch;
        u64 size; /* 0: refused */
    } rows[] = {
        {1024, 600, 32, 4096, 600 * 4096},
        {1366, 768, 32, 5504, 1032 * 4096},
        {1, 1, 1, 64, 4096},
        {1, 0x03ffffc0, 8, 64, 0xfffff000},
        /* Each passes DRM's own check, and their rounded sizes do not fit 32 bits. */
        {1, 0x03ffffc1, 8, 0, 0},
        {1, 0x04000001, 8, 0, 0},
        {1, 0xfffff000, 8, 0, 0},
        {0xffffffc1, 1, 8, 0, 0},
        {0, 1, 8, 0, 0},
    };
    for (size_t i = 0; i < ARRAY_SIZE(rows); i++) {
        struct drm_mode_create_dumb a = {
            .width = rows[i].width, .height = rows[i].height, .bpp = rows[i].bpp};
        dumb_bytes = 0;
        CHECK(psb_gem_dumb_create(NULL, NULL, &a) == (rows[i].size ? 0 : -EINVAL));
        CHECK(dumb_bytes == rows[i].size && a.size == rows[i].size && a.pitch == rows[i].pitch);
    }
}
static u32 console_bpp;
#if LINUX_SERIES < 606
static int psbfb_create(struct drm_fb_helper *helper, struct drm_fb_helper_surface_size *size)
{
    CHECK(helper && size);
    console_bpp = size->surface_bpp;
    return console_allocate ? console_backing(helper->dev, size->surface_width,
                                              size->surface_height, size->surface_bpp)
                            : 0;
}
#include "display-join.current.inc"
#else
/* The console's probe up to its buffer (fbdev.c). */
struct fb_info;
struct drm_framebuffer;
struct drm_file;
struct drm_client_buffer;
struct drm_format_info {
    u32 bpp;
};
#define SZ_64 64U
__attribute__((unused)) static u32 drm_mode_legacy_fb_format(u32 bpp, u32 depth)
{
    CHECK((bpp == 32 && depth == 24) || (bpp == 16 && depth == 16));
    return bpp;
}
static const struct drm_format_info *drm_format_info(u32 format)
{
    static struct drm_format_info info;
    info.bpp = format;
    return &info;
}
__attribute__((unused)) static u64 drm_format_info_min_pitch(const struct drm_format_info *info,
                                                             int plane, unsigned int width)
{
    CHECK(!plane);
    return DIV_ROUND_UP((u64)width * info->bpp, 8);
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "display-join.current.inc"
#pragma GCC diagnostic pop
static int psbfb_probe(struct drm_fb_helper *helper, struct drm_fb_helper_surface_size *size)
{
    int ret = console_probe(helper, size);
    console_bpp = size->surface_bpp;
    return ret;
}
#endif

/* /dev/fb0's mapping: its fault maps every page of the area from the console's first one, so an
 * area past the console's buffer would name the stolen memory and the GTT's table behind it. */
struct vm_area_struct {
    unsigned long vm_start, vm_end, vm_pgoff, vm_flags;
    int vm_page_prot;
    const void *vm_ops;
    void *vm_private_data;
};
struct fb_info {
    struct {
        u32 smem_len;
    } fix;
    void *par;
};
#define PAGE_ALIGN(x) ALIGN((unsigned long)(x), PAGE_SIZE)
#define VM_IO 1UL
#define VM_MIXEDMAP 2UL
#define VM_DONTEXPAND 4UL
#define VM_DONTDUMP 8UL
static void vm_flags_set(struct vm_area_struct *vma, unsigned long flags)
{
    vma->vm_flags |= flags;
}
static int pgprot_noncached(int prot)
{
    return prot | 0x10;
}
#define unlikely(x) (x)
#define VM_FAULT_SIGBUS 2
#define VM_FAULT_NOPAGE 0x100
#define VM_FAULT_ERROR (1 | VM_FAULT_SIGBUS)
#define vma_pages(vma) (((vma)->vm_end - (vma)->vm_start) / PAGE_SIZE)
typedef int vm_fault_t;
struct vm_fault {
    struct vm_area_struct *vma;
    unsigned long address, pgoff;
};
struct vm_operations_struct {
    vm_fault_t (*fault)(struct vm_fault *);
};
/* The pages the fault maps, each once and inside its area; one of them may be refused. */
static unsigned long mapped_pfn[4];
static int mapped_pages, page_calls, map_refusal;
static vm_fault_t vmf_insert_mixed(struct vm_area_struct *vma, unsigned long address,
                                   unsigned long pfn)
{
    const unsigned long page = (address - vma->vm_start) / PAGE_SIZE;

    CHECK(address >= vma->vm_start && address < vma->vm_end && vma->vm_page_prot == 0x17);
    if (page_calls++ == map_refusal)
        return VM_FAULT_SIGBUS;
    CHECK(!mapped_pfn[page]);
    mapped_pfn[page] = pfn;
    mapped_pages++;
    return VM_FAULT_NOPAGE;
}
#include "console-mmap.current.inc"
static void console_mapping(void)
{
    struct drm_fb_helper helper = {0};
    struct fb_info info = {{3 * PAGE_SIZE - 64}, &helper};
    static const struct {
        unsigned long pages, pgoff;
        int ret;
    } rows[] = {{1, 0, 0}, {3, 0, 0}, {4, 0, -EINVAL}, {0x40000, 0, -EINVAL}, {1, 1, -EINVAL}};

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        struct vm_area_struct vma = {.vm_start = 0x10000000UL, .vm_pgoff = rows[i].pgoff};

        vma.vm_end = vma.vm_start + rows[i].pages * PAGE_SIZE;
        CHECK(psb_fbdev_mmap(&info, &vma) == rows[i].ret && !vma.vm_ops == !!rows[i].ret);
    }

    /* A touch of any page maps them all, page by page the console's memory, uncached; a page that
     * cannot be mapped ends it with its error. */
    for (unsigned long touched = 0; touched < 3; touched++)
        for (map_refusal = 3; map_refusal >= 0; map_refusal--) {
            struct drm_psb_private chip = {.stolen_base = 0x3f800000};
            struct psb_gem_object front = {.offset = 0x12000};
            struct drm_framebuffer fb = {.obj = {&front.base}, .dev = &chip.dev};
            struct vm_area_struct vma = {.vm_start = 0x10000000UL,
                                         .vm_end = 0x10000000UL + 3 * PAGE_SIZE,
                                         .vm_page_prot = 7};
            struct vm_fault fault = {&vma, vma.vm_start + touched * PAGE_SIZE, touched};
            const struct vm_operations_struct *ops;

            helper.fb = &fb;
            CHECK(!psb_fbdev_mmap(&info, &vma));
            ops = vma.vm_ops;
            mapped_pages = page_calls = 0;
            memset(mapped_pfn, 0, sizeof(mapped_pfn));
            CHECK(ops->fault(&fault) == (map_refusal == 3 ? VM_FAULT_NOPAGE : VM_FAULT_SIGBUS));
            CHECK(mapped_pages == map_refusal);
            for (int page = 0; page < mapped_pages; page++)
                CHECK(mapped_pfn[page] == 0x3f812UL + (unsigned long)page);
        }
}

static void display_geometry(void)
{
    static const struct {
        int width, height;
        u32 stride;
    } panels[] = {{1024, 600, 4096}, {1360, 768, 5440}, {1366, 768, 5504},
                  {1366, 768, 5632}, {1600, 768, 6400}, {1600, 768, 6656}};
    for (size_t i = 0; i < sizeof(panels) / sizeof(panels[0]); i++) {
        struct drm_display_mode mode = {panels[i].width, panels[i].height};
        u32 width = (u32)mode.hdisplay, height = (u32)mode.vdisplay;
        u32 stride = panels[i].stride;
        CHECK(psb_base_geometry(&mode, stride, width, height, stride));
        CHECK(!psb_base_geometry(&mode, stride, width + 1, height, stride));
        CHECK(!psb_base_geometry(&mode, stride, width, height + 1, stride));
        /* The other accepted stride is the visible row aligned to 128 bytes. */
        const u32 row = (width * 4 + 127) & ~127u;
        CHECK(stride + 64 == row || !psb_base_geometry(&mode, stride, width, height, stride + 64));
        CHECK(psb_base_geometry(&mode, stride, width, height, row));
        CHECK(row == stride || !psb_base_geometry(&mode, row, width, height, stride));
        CHECK(!psb_base_geometry(&mode, stride, width, height, stride + 128));
        CHECK(!psb_base_geometry(&mode, stride + 1, width, height, stride + 1));
        CHECK(!psb_base_geometry(&mode, stride, width, height, 0));
        CHECK(!psb_base_geometry(&mode, 0, width, height, 0));
        CHECK(!psb_base_geometry(&mode, stride, width, height, stride - 64));
        CHECK(!psb_base_geometry(&mode, 64, width, height, 64));
        mode.hdisplay = 0;
        CHECK(!psb_base_geometry(&mode, stride, width, height, stride));
        mode.hdisplay = -1;
        CHECK(!psb_base_geometry(&mode, stride, width, height, stride));
    }
    struct drm_display_mode edge = {65536, 65536};
    CHECK(psb_base_geometry(&edge, 262144, 65536, 65536, 262144));
    edge.hdisplay++;
    CHECK(!psb_base_geometry(&edge, 262208, 65537, 65536, 262208));
    edge = (struct drm_display_mode){1024, 65537};
    CHECK(!psb_base_geometry(&edge, 4096, 1024, 65537, 4096));
}

/* fbcon's buffer, the DDX front and a Mesa scanout back buffer come from three
 * owners; the first typed selection and Present's flips need one pitch. */
static void display_pitch_join(void)
{
    static const struct {
        u32 width, height;
    } panels[] = {{1024, 600}, {1366, 768}, {1600, 768}};
    static const u32 padded_widths[] = {848, 1360, 1680};
    static struct drm_fb_helper helper = {.dev = &owner.dev, .client = {&owner.dev, NULL}};
    owner.dev.dev = &host_pci.dev;
    for (size_t i = 0; i < sizeof(panels) / sizeof(panels[0]); i++) {
        const u32 width = panels[i].width, height = panels[i].height;
        const u32 pitch = console_pitch(width, 32);
        const unsigned long bytes = ALIGN((unsigned long)pitch * height, PAGE_SIZE);
        struct drm_display_mode mode = {(int)width, (int)height};
        struct drm_fb_helper_surface_size size = {width, height, 32, 24};
        CHECK(pitch == ddx_front_pitch(width) && pitch == mesa_linear_stride(width));
        CHECK(psb_base_geometry(&mode, pitch, width, height, pitch));
        /* A console buffer that fits stolen memory stays 32 bpp, as the typed path needs. */
        owner.vram_stolen_size = bytes;
        CHECK(!psbfb_probe(&helper, &size) && console_bpp == 32);
        /* A page less falls to 16 bpp; the DDX front's pitch is then refused cleanly. */
        owner.vram_stolen_size = bytes - PAGE_SIZE;
        CHECK(!psbfb_probe(&helper, &size) && console_bpp == 16);
        CHECK(console_pitch(width, 16) != pitch);
        CHECK(!psb_base_geometry(&mode, console_pitch(width, 16), width, height, pitch));
    }
    owner.vram_stolen_size = 0;
    /* A console row 64- but not 128-byte aligned: the DDX front takes Mesa's
     * 128-byte row, which the first typed selection programs into DSPSTRIDE, so
     * 2D, Render and Present's flips keep working; any other stride is refused. */
    for (size_t i = 0; i < sizeof(padded_widths) / sizeof(padded_widths[0]); i++) {
        const u32 width = padded_widths[i], height = 768;
        struct drm_display_mode mode = {(int)width, (int)height};
        const u32 console = console_pitch(width, 32), front = ddx_front_pitch(width);
        CHECK(front == mesa_linear_stride(width) && front == console + 64 && !(front % 128));
        CHECK(psb_base_geometry(&mode, console, width, height, front));
        CHECK(psb_base_geometry(&mode, front, width, height, front));
        CHECK(!psb_base_geometry(&mode, console, width, height, front + 64));
        CHECK(!psb_base_geometry(&mode, console, width, height, console - 64));
    }
}

/* The display window through the real resource call, off each aperture base with
 * each stolen prefix: everything the pipe stores is relative to the aperture. */
static void display_windows(void)
{
    static const u32 apertures[] = {0xc0000000u, 0xd0000000u, 0xf0000000u};
    static const unsigned int aperture_mb[] = {128, 256};
    static const unsigned int stolen_mb[] = {1, 4, 8, 16, 64};
    static const u32 images[][2] = {{4096, 600}, {5504, 768}, {6400, 768}};
    for (size_t a = 0; a < sizeof(apertures) / sizeof(apertures[0]); a++) {
        for (size_t m = 0; m < sizeof(aperture_mb) / sizeof(aperture_mb[0]); m++) {
            const u64 bytes = (u64)aperture_mb[m] << 20;
            reset(aperture_mb[m], 64);
            host_pci.resource[PSB_GATT_RESOURCE].start = apertures[a];
            host_pci.resource[PSB_GATT_RESOURCE].end = apertures[a] + bytes - 1;
            CHECK(psb_gtt_init(&owner.dev) == 0);
            for (size_t s = 0; s < sizeof(stolen_mb) / sizeof(stolen_mb[0]); s++) {
                struct resource window = {0};
                u32 offset = 0;
                owner.gtt.stolen_size = stolen_mb[s] << 20;
                CHECK(!psb_gtt_allocate_resource(&owner, &window, "window",
                                                 POULSBACK_DISPLAY_WINDOW,
                                                 POULSBACK_DISPLAY_SLOT_ALIGN, false, &offset));
                CHECK(window.start == apertures[a] + (u64)offset);
                CHECK(!(offset % POULSBACK_DISPLAY_SLOT_ALIGN) && offset >= owner.gtt.stolen_size);
                CHECK(window.end <= host_pci.resource[PSB_GATT_RESOURCE].end);
                CHECK((offset + (u64)POULSBACK_DISPLAY_WINDOW) / PAGE_SIZE <= owner.gtt.gatt_pages);
                /* Front, pending and flipped images of a panel fit one window. */
                for (size_t i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
                    const u64 image =
                        ALIGN((u64)images[i][0] * images[i][1], (u64)POULSBACK_DISPLAY_SLOT_ALIGN);
                    CHECK(POULSBACK_DISPLAY_WINDOW / image >= 6);
                }
            }
            /* A stolen prefix that leaves no window refuses with nothing reserved. */
            {
                struct resource window = {0};
                u32 offset = 0;
                owner.gtt.stolen_size = (u32)(bytes - (POULSBACK_DISPLAY_WINDOW - PAGE_SIZE));
                CHECK(psb_gtt_allocate_resource(&owner, &window, "window", POULSBACK_DISPLAY_WINDOW,
                                                POULSBACK_DISPLAY_SLOT_ALIGN, false,
                                                &offset) == -EBUSY);
                CHECK(!window.start && !window.end && !offset);
            }
            release_owner();
        }
    }
}

/* The panel's PWM word through the real LVDS bodies, on a register model whose
 * sequencer settles at once. */
static u32 panel_pwm, panel_control, panel_status;
/* The panel waits' sleeps; only a frozen sequencer makes them. */
static unsigned int panel_sleeps;
static bool panel_frozen;
static void panel_sleep(unsigned long min)
{
    CHECK(panel_frozen && min == 1000);
    panel_sleeps++;
}
static bool panel_power = true;
struct drm_encoder {
    struct drm_device *dev;
    struct drm_crtc *crtc;
    struct drm_encoder *next;
};
struct drm_connector {
    struct drm_device *dev;
};
struct gma_encoder {
    struct drm_encoder base;
    int type;
    void *dev_priv;
};
struct gma_connector {
    struct drm_connector base;
    int (*restore)(struct drm_connector *connector);
    void (*save)(struct drm_connector *connector);
};
static struct gma_encoder lvds_encoder;
static struct gma_encoder *gma_attached_encoder(struct drm_connector *connector)
{
    CHECK(connector->dev == &owner.dev);
    return &lvds_encoder;
}
/* What the resume's restore_regs stores, in order: the display words, then the panel's. */
struct register_word {
    u32 where, value;
};
static struct register_word restored[32];
static unsigned int restored_count;
static void restored_add(u32 where, u32 value)
{
    CHECK(restored_count < ARRAY_SIZE(restored));
    restored[restored_count++] = (struct register_word){where, value};
}
/* The panel's other words, while a suspend saves them. */
static const struct register_word *panel_words_read;
static u32 panel_read(u32 where)
{
    for (const struct register_word *w = panel_words_read; w && w->where; w++)
        if (w->where == where)
            return w->value;
    CHECK(where == 0x61254 || where == 0x61204 || where == 0x61200);
    return where == 0x61254 ? panel_pwm : where == 0x61204 ? panel_control : panel_status;
}
static void panel_write(u32 where, u32 value)
{
    if (sleep_model.real_panel)
        restored_add(where, value);
    if (where == 0x61254) {
        panel_pwm = value;
    } else if (where == 0x61204) {
        panel_control = value;
        if (!panel_frozen)
            panel_status = value & 1 ? 1U << 31 : 0;
    } else {
        CHECK(sleep_model.real_panel);
    }
}
#define REG_READ(where) panel_read(where)
#define REG_WRITE(where, value) panel_write((where), (value))
#define DRM_MODE_DPMS_ON 0
#define INTEL_OUTPUT_SDVO 3
#define INTEL_OUTPUT_LVDS 4
#define to_gma_encoder(encoder) container_of(encoder, struct gma_encoder, base)
#define drm_for_each_encoder(encoder, dev)                                                         \
    for ((encoder) = (dev)->mode_config.encoder_list; (encoder); (encoder) = (encoder)->next)
#define usleep_range(min, max) panel_sleep(min)
static bool gma_power_begin(struct drm_device *dev, bool force)
{
    (void)dev;
    (void)force;
    return panel_power;
}
static void gma_power_end(struct drm_device *dev)
{
    (void)dev;
}
#include "display-lvds.current.inc"

static struct bdb_lvds_backlight panel_backlight;
/* The duty that leaves the panel dark for its polarity: full on an inverse one. */
static u32 panel_dark(void)
{
    return panel_backlight.pol == BLC_POLARITY_INVERSE ? (panel_pwm >> 16) & 0xfffe : 0;
}
static struct drm_encoder panel_encoder = {.dev = &owner.dev};
static struct gma_connector panel_connector = {{&owner.dev}, psb_intel_lvds_restore, NULL};
/* Boot's order: fbcon's modeset over the firmware's word, then the backlight setup at 100. */
static u32 panel_boot(int polarity, u32 firmware)
{
    memset(&owner.mode_dev, 0, sizeof(owner.mode_dev));
    mutex_init(&owner.mode_dev.backlight_lock);
    owner.lvds_bl = &panel_backlight;
    panel_backlight.pol = polarity;
    panel_pwm = firmware;
    panel_control = 1;
    panel_status = 1U << 31;
    psb_intel_lvds_prepare(&panel_encoder);
    CHECK(!(panel_control & 1) && !panel_status && (panel_pwm & 0xffff) == panel_dark());
    psb_intel_lvds_commit(&panel_encoder);
    CHECK((panel_control & 1) && panel_status);
    {
        u32 duty = firmware & 0xffff;
        if (!duty && polarity == BLC_POLARITY_NORMAL)
            duty = firmware >> 16;
        CHECK(panel_pwm == ((firmware & 0xffff0000) | duty));
    }
    panel_pwm = (firmware & 0xffff0000) | (firmware >> 16);
    CHECK(!psb_lvds_pwm_set_brightness(&owner.dev, BRIGHTNESS_MAX_LEVEL));
    return panel_pwm;
}
static void panel_duty(void)
{
    static const u32 modulation = 0x7a12, duties[] = {0, 0x0100, 0x7a12};
    static const int polarities[] = {BLC_POLARITY_NORMAL, BLC_POLARITY_INVERSE};
    for (size_t p = 0; p < 2; p++) {
        const u32 full = polarities[p] == BLC_POLARITY_INVERSE ? 0 : modulation;
        for (size_t d = 0; d < sizeof(duties) / sizeof(duties[0]); d++) {
            u32 word = panel_boot(polarities[p], modulation << 16 | duties[d]);
            CHECK(word == (modulation << 16 | full));
            /* DPMS brings back the word in force, however often it turns off. */
            for (unsigned int i = 0; i < 2; i++) {
                psb_intel_lvds_encoder_dpms(&panel_encoder, 3);
                CHECK(!(panel_control & 1) && (panel_pwm & 0xffff) == panel_dark());
                psb_intel_lvds_encoder_dpms(&panel_encoder, 3);
                psb_intel_lvds_encoder_dpms(&panel_encoder, DRM_MODE_DPMS_ON);
                CHECK(panel_status && panel_pwm == word);
            }
            /* A modeset, with the panel on or already off, is no different. */
            psb_intel_lvds_prepare(&panel_encoder);
            psb_intel_lvds_commit(&panel_encoder);
            CHECK(panel_pwm == word);
            psb_intel_lvds_encoder_dpms(&panel_encoder, 3);
            psb_intel_lvds_prepare(&panel_encoder);
            psb_intel_lvds_commit(&panel_encoder);
            CHECK(panel_pwm == word);
            /* Brightness set while the panel is on is the word in force. */
            CHECK(!psb_lvds_pwm_set_brightness(&owner.dev, 40));
            word = panel_pwm;
            psb_intel_lvds_encoder_dpms(&panel_encoder, 3);
            psb_intel_lvds_encoder_dpms(&panel_encoder, DRM_MODE_DPMS_ON);
            CHECK(panel_pwm == word && (word & 0xffff));
            /* Brightness set while the panel is off (DPMS or the lid) keeps
             * the PWM dark and is the word at power on. */
            CHECK(!psb_lvds_pwm_set_brightness(&owner.dev, BRIGHTNESS_MAX_LEVEL));
            psb_intel_lvds_encoder_dpms(&panel_encoder, 3);
            CHECK(!psb_lvds_pwm_set_brightness(&owner.dev, 40));
            CHECK(!(panel_control & 1) && (panel_pwm & 0xffff) == panel_dark());
            psb_intel_lvds_encoder_dpms(&panel_encoder, DRM_MODE_DPMS_ON);
            CHECK(panel_pwm == word);
        }
        /* A known zero duty must survive OFF followed by a full modeset. */
        panel_boot(polarities[p], modulation << 16);
        CHECK(!psb_lvds_pwm_set_brightness(
            &owner.dev, polarities[p] == BLC_POLARITY_INVERSE ? BRIGHTNESS_MAX_LEVEL : 0));
        CHECK(panel_pwm == modulation << 16);
        psb_intel_lvds_encoder_dpms(&panel_encoder, 3);
        psb_intel_lvds_prepare(&panel_encoder);
        psb_intel_lvds_commit(&panel_encoder);
        CHECK(panel_pwm == modulation << 16);
        /* An unset duty: full brightness on a normal panel; zero already is on an inverse one. */
        panel_boot(polarities[p], modulation << 16);
        CHECK(panel_pwm == (modulation << 16 | full));
    }
    /* Failure to power the first commit must not consume initialization. */
    memset(&owner.mode_dev, 0, sizeof(owner.mode_dev));
    mutex_init(&owner.mode_dev.backlight_lock);
    owner.lvds_bl = &panel_backlight;
    panel_backlight.pol = BLC_POLARITY_NORMAL;
    panel_pwm = modulation << 16;
    panel_power = false;
    psb_intel_lvds_commit(&panel_encoder);
    CHECK(!owner.mode_dev.backlight_initialized);
    panel_power = true;
    panel_frozen = true;
    panel_status = 0;
    psb_intel_lvds_commit(&panel_encoder);
    CHECK(!owner.mode_dev.backlight_initialized);
    panel_frozen = false;
    psb_intel_lvds_commit(&panel_encoder);
    CHECK(owner.mode_dev.backlight_initialized && (panel_pwm & 0xffff) == modulation);
    owner.lvds_bl = NULL;
}
/* The lid reads the panel's DPMS from the CRTC routed to the LVDS encoder
 * alone: not from another output's CRTC, and off when nothing routes it. */
static void panel_dpms_route(void)
{
    static struct gma_encoder sdvo = {.type = INTEL_OUTPUT_SDVO},
                              lvds = {.type = INTEL_OUTPUT_LVDS};
    static struct gma_crtc pipe_a, pipe_b;
    CHECK(!psb_intel_lvds_dpms_on(&owner.dev));
    owner.dev.mode_config.encoder_list = &sdvo.base;
    sdvo.base.next = &lvds.base;
    sdvo.base.crtc = &pipe_a.base;
    pipe_a.panel_dpms = DRM_MODE_DPMS_ON;
    CHECK(!psb_intel_lvds_dpms_on(&owner.dev));
    lvds.base.crtc = &pipe_b.base;
    pipe_b.panel_dpms = 3;
    CHECK(!psb_intel_lvds_dpms_on(&owner.dev));
    pipe_b.panel_dpms = DRM_MODE_DPMS_ON;
    CHECK(psb_intel_lvds_dpms_on(&owner.dev));
    owner.dev.mode_config.encoder_list = NULL;
}
/* A sequencer that never settles: each wait gives up after 5000 sleeps, and the
 * next request still reaches PP_CONTROL. */
static void panel_never_settles(void)
{
    owner.lvds_bl = &panel_backlight;
    panel_backlight.pol = BLC_POLARITY_NORMAL;
    panel_frozen = true;
    panel_control = 1;
    panel_status = 1U << 31;
    panel_sleeps = 0;
    psb_intel_lvds_set_power(&owner.dev, false);
    CHECK(!(panel_control & 1) && panel_status && panel_sleeps == 5000);
    panel_status = 0;
    panel_sleeps = 0;
    psb_intel_lvds_set_power(&owner.dev, true);
    CHECK((panel_control & 1) && !panel_status && panel_sleeps == 5000);
    panel_frozen = false;
    owner.lvds_bl = NULL;
}

static void requester_domains(void)
{
    static const u32 apertures[] = {0x40000000u, 0x80000000u, 0xc0000000u, 0xd0000000u,
                                    0xf0000000u};
    for (unsigned int a = 0; a < sizeof(apertures) / sizeof(apertures[0]); a++) {
        reset(128, 32);
        host_pci.resource[PSB_GATT_RESOURCE].start = apertures[a];
        host_pci.resource[PSB_GATT_RESOURCE].end =
            apertures[a] + host_pci.length[PSB_GATT_RESOURCE] - 1;
        CHECK(psb_gtt_init(&owner.dev) == 0);
        struct psb_gtt physical = owner.gtt;
        size_t display_writes = writes;
        u32 first_pte = owner.gtt_map[0];
        sgx_resets = epoch_binds = 0;
        CHECK(psb_do_init(&owner.dev) == 0);
        CHECK(epoch_binds == 1 && sgx_resets == 1);
        CHECK(!memcmp(&physical, &owner.gtt, sizeof(physical)));
        CHECK(owner.gtt.gatt_start == apertures[a] &&
              host_pci.resource[PSB_GATT_RESOURCE].start == apertures[a]);
        CHECK(writes == display_writes && owner.gtt_map[0] == first_pte);
        poulsback_u64 start, end;
        CHECK(!poulsback_vm_class_range(POULSBACK_VM_2D, &start, &end));
        for (unsigned int edge = 0; edge < 2; edge++) {
            struct poulsback_bo_span bo = {edge ? end - 4096 : start, 4096};
            struct poulsback_2d_surface surface = {
                .bo = 0, .stride = 128, .width = 32, .height = 1, .format = POULSBACK_2D_XRGB8888};
            struct poulsback_2d_op op = {
                .kind = POULSBACK_2D_FILL, .rop = 3, .pixel = 0x12345678, .rect = {0, 0, 1, 1}};
            struct poulsback_twod_plan plan;
            u32 words[32];
            CHECK(poulsback_twod_plan(&bo, 1, &surface, 1, &op, 1, words, 32, &plan) ==
                  POULSBACK_TWOD_OK);
            CHECK(plan.count == 16 && plan.expected == 4);
            CHECK((poulsback_u64)POULSBACK_VM_TWOD_REQ_BASE + words[2] == bo.va);
            CHECK(words[10] == 0); /* The real appended scratch fill addresses the private base. */
            bo.va = edge ? end : start - 4096;
            CHECK(poulsback_twod_plan(&bo, 1, &surface, 1, &op, 1, words, 32, &plan) ==
                  POULSBACK_TWOD_INVALID);
        }
        release_owner();
    }
}

static void release_owner(void)
{
    psb_gtt_fini(&owner.dev);
    CHECK(unmaps == 1 && !allocation && !owner.gtt_mutex.initialized);
}
static void full_table(unsigned int aperture_mb, unsigned int storage_pages)
{
    size_t i, active;
    u32 expected;
    reset(aperture_mb, storage_pages);
    CHECK(psb_gtt_init(&owner.dev) == 0);
    CHECK(capacity == (size_t)storage_pages * PAGE_SIZE / sizeof(u32));
    active = (size_t)aperture_mb << (20 - PAGE_SHIFT);
    CHECK(writes == active && reads == 1 && final_read_index == active - 1);
    CHECK(!table_locked && !owner.gtt_mutex.held);
    expected = psb_gtt_mask_pte(scratch.pfn, PSB_MMU_CACHED_MEMORY);
    for (i = 0; i < active; i++)
        CHECK(owner.gtt_map[i] == expected);
    for (i = active; i < capacity; i++)
        CHECK(owner.gtt_map[i] == 0xdeadbeefU);
    CHECK(allocation[0] == 0xdeadbeefU && allocation[capacity + 1] == 0xdeadbeefU);
    printf("{\"aperture_bytes\":%llu,\"storage_pages\":%u,\"mapped_bytes\":%zu,"
           "\"table_words\":%zu,\"scratch_writes\":%zu,\"posted_reads\":%zu}\n",
           (unsigned long long)host_pci.length[PSB_GATT_RESOURCE], storage_pages,
           capacity * sizeof(u32), capacity, writes, reads);
    release_owner();
}
static void invalid_ranges(void)
{
    reset(256, 32); /* Table capacity is smaller than the selected aperture. */
    CHECK(psb_gtt_init(&owner.dev) == -EINVAL);
    CHECK(!map_calls && !writes && !reads && !owner.gtt_mutex.initialized);
    reset(128, 32);
    host_pci.length[PSB_GTT_RESOURCE] = ((resource_size_t)UINT_MAX + 1) << PAGE_SHIFT;
    CHECK(psb_gtt_init(&owner.dev) == -EINVAL);
    CHECK(!map_calls && !writes && !owner.gtt_mutex.initialized);
    reset(128, 32);
    host_pci.length[PSB_GATT_RESOURCE] = ((resource_size_t)UINT_MAX + 1) << PAGE_SHIFT;
    CHECK(psb_gtt_init(&owner.dev) == -EINVAL);
    CHECK(!map_calls && !writes && !owner.gtt_mutex.initialized);
#if ULONG_MAX == UINT_MAX
    reset(128, 32);
    host_pci.length[PSB_GTT_RESOURCE] = ((resource_size_t)(ULONG_MAX >> PAGE_SHIFT) + 1)
                                        << PAGE_SHIFT;
    CHECK(psb_gtt_init(&owner.dev) == -EINVAL);
    CHECK(!map_calls && !writes && !owner.gtt_mutex.initialized);
#endif
}
static void stolen_prefix_and_tail(void)
{
    size_t i, stolen_pages = 2048;
    u32 scratch_pte;
    reset(256, 64);
    CHECK(psb_gtt_init(&owner.dev) == 0);
    owner.stolen_base = 0x1e000000U;
    owner.vram_stolen_size = stolen_pages << PAGE_SHIFT;
    writes = reads = 0;
    post_read = false;
    expect_clear_lock = false; /* Actual GEM population is separately serialized. */
    psb_gem_mm_populate_stolen(&owner);
    CHECK(writes == stolen_pages && reads == 1 && final_read_index == stolen_pages - 1);
    for (i = 0; i < stolen_pages; i++)
        CHECK(owner.gtt_map[i] == psb_gtt_mask_pte((u32)(owner.stolen_base >> PAGE_SHIFT) + (u32)i,
                                                   PSB_MMU_CACHED_MEMORY));
    scratch_pte = psb_gtt_mask_pte(scratch.pfn, PSB_MMU_CACHED_MEMORY);
    for (i = stolen_pages; i < capacity; i++)
        CHECK(owner.gtt_map[i] == scratch_pte);
    release_owner();
}
static void fallback_ranges(void)
{
    size_t i;
    reset(0, 0);
    host_pci.resource[PSB_GTT_RESOURCE].start = 0;
    host_pci.resource[PSB_GATT_RESOURCE].start = 0;
    CHECK(psb_gtt_init(&owner.dev) == 0);
    CHECK(owner.gtt.gtt_pages == 64 && owner.gtt.gatt_pages == 32768);
    CHECK(capacity == 65536 && writes == 32768 && reads == 1 && final_read_index == 32767);
    for (i = 0; i < owner.gtt.gatt_pages; i++)
        CHECK(owner.gtt_map[i] == psb_gtt_mask_pte(scratch.pfn, PSB_MMU_CACHED_MEMORY));
    for (; i < capacity; i++)
        CHECK(owner.gtt_map[i] == 0xdeadbeefU);
    release_owner();
}
static void error_paths(void)
{
    reset(128, 32);
    map_error = 1;
    CHECK(psb_gtt_init(&owner.dev) == -ENOMEM);
    CHECK(map_calls == 1 && !writes && !reads && !owner.gtt_mutex.initialized);
    CHECK(config_writes == 2); /* enable followed by the existing disable path */
    reset(128, 32);
    config_read_error = 1;
    CHECK(psb_gtt_init(&owner.dev) == -EIO);
    CHECK(!map_calls && !writes && !config_writes && !owner.gtt_mutex.initialized);
    reset(128, 32);
    config_write_error = 1;
    CHECK(psb_gtt_init(&owner.dev) == -EIO);
    CHECK(!map_calls && !writes && config_writes == 1 && !owner.gtt_mutex.initialized);
}
static void reset_log(void)
{
    writes = reads = 0;
    post_read = false;
    restore_calls = irq_calls = power_calls = 0;
    restore_error = irq_error = 0;
}
static int power_up(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    power_calls++;
    return sleep_model.up_error;
}
static int psb_save_display_registers(struct drm_device *dev);
static int psb_restore_display_registers(struct drm_device *dev);
/* Only a pipe that runs: its registers are not to be read on one that is off (HW-DISP-001). */
static void save_crtc(struct drm_crtc *crtc)
{
    CHECK(crtc && sleep_model.real_panel && crtc->state->active);
    sleep_model.crtc_saves++;
}
static void restore_crtc(struct drm_crtc *crtc)
{
    CHECK(crtc && sleep_model.real_panel && crtc->state->active);
    sleep_model.crtc_restores++;
}
static int restore_regs(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    CHECK(post_read && sleep_io);
    /* A parked owner's window words are back before DSPBASE is written. */
    CHECK(!park.window_word || owner.gtt_map[park.window_index] == park.window_word);
    CHECK(!park.binding_word || owner.gtt_map[park.binding_index] == park.binding_word);
    restore_calls++;
    if (sleep_model.real_panel)
        return psb_restore_display_registers(dev);
    return restore_error;
}
static int save_regs(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && owner.poulsback_sleep_gtt);
    CHECK(owner.poulsback_sleeping && sleep_model.irq_seals == 1 && !sleep_model.irq_unseals);
    CHECK(owner.poulsback_pm_i2c_owner);
    CHECK(!sleep_model.flip_release_queued);
    sleep_model.saves++;
    if (sleep_model.real_panel)
        return psb_save_display_registers(dev);
    return sleep_model.save_error;
}
static int psb_power_down(struct drm_device *dev);
static int power_down(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && owner.poulsback_sleeping && sleep_model.sgx_off_calls == 1);
    if (owner.use_msi)
        CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
    if (!sleep_model.oaktrail)
        CHECK(!psb_power_down(dev));
    sleep_model.downs++;
    return sleep_model.down_error;
}
/* CPUs online of two present: one offline (SMT off) keeps Oak Trail's
 * graphics island on at hibernation's entry, handed to the engine's CPU
 * hotplug hold; suspend to RAM cuts it and holds the CPUs out of deep idle
 * until complete. */
struct pm_qos_request {
    bool active;
};
static unsigned int qos_adds, qos_removes;
static bool cpu_latency_qos_request_active(struct pm_qos_request *req)
{
    return req->active;
}
static void cpu_latency_qos_add_request(struct pm_qos_request *req, int value)
{
    CHECK(!req->active && value == 10);
    req->active = true;
    qos_adds++;
}
static void cpu_latency_qos_remove_request(struct pm_qos_request *req)
{
    CHECK(req->active);
    req->active = false;
    qos_removes++;
}
static unsigned int cpus_online = 2, island_handovers;
static bool island_kept;
static unsigned int num_online_cpus(void)
{
    return cpus_online;
}
static unsigned int num_present_cpus(void)
{
    return 2;
}
static void poulsback_engine_sleep_island(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && island_kept);
    island_handovers++;
}
static int sgx_power(struct drm_device *dev, bool on)
{
    CHECK(dev == &owner.dev && on == island_kept && owner.poulsback_sleeping);
    CHECK(sleep_model.irq_uninstalls == 1 && sleep_model.asle_pauses == 1);
    CHECK(!sleep_model.downs && !sleep_model.pci_suspends);
    sleep_model.sgx_off_calls++;
    return sleep_model.sgx_off_error;
}
static struct drm_device *pci_get_drvdata(struct pci_dev *p)
{
    CHECK(p == &host_pci);
    return p->drm;
}
static int gma_irq_install(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && restore_calls == 1 && !restore_error);
    irq_calls++;
    return irq_error;
}
static bool psb_gem_retained(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    return sleep_model.retained;
}
struct poulsback_epoch_snapshot {
    bool bound, loss;
};
#define THIS_MODULE (&sleep_model)
#define POULSBACK_EPOCH_PM 4
#define drm_err(...) message(__VA_ARGS__)
#define drm_info(...) message(__VA_ARGS__)
static void poulsback_epoch_snapshot(struct poulsback_epoch_snapshot *s)
{
    s->bound = !sleep_model.unbound;
    s->loss = sleep_model.lost;
}
static void poulsback_epoch_lost(struct drm_device *dev, int reason)
{
    CHECK(dev == &owner.dev && reason == POULSBACK_EPOCH_PM);
    sleep_model.lost = true;
    sleep_model.losses++;
}
static void __module_get(void *module)
{
    CHECK(module == THIS_MODULE);
    sleep_model.module_refs++;
}
static void module_put(void *module)
{
    CHECK(module == THIS_MODULE && sleep_model.module_refs);
    sleep_model.module_refs--;
}
static void drm_dev_get(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    sleep_model.device_refs++;
}
static void drm_dev_put(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && sleep_model.device_refs);
    sleep_model.device_refs--;
}
static void *kvmalloc_array(size_t count, size_t size, int flags)
{
    CHECK(flags == GFP_KERNEL && count == owner.gtt.gatt_pages && size == sizeof(u32));
    if (sleep_model.allocation_error)
        return NULL;
    void *p = malloc(count * size);
    CHECK(p);
    sleep_model.allocations++;
    return p;
}
static void kvfree(void *p)
{
    CHECK(p == owner.poulsback_sleep_gtt && p);
    sleep_model.frees++;
    free(p);
}
static int pci_read_config_byte(struct pci_dev *p, int where, u8 *value)
{
    CHECK(p == &host_pci && where == SCH_MSAC);
    config_reads++;
    sleep_model.msac_reads++;
    *value = sleep_model.msac;
    return 0;
}
static int pci_read_config_dword(struct pci_dev *p, int where, u32 *value)
{
    CHECK(p == &host_pci);
    config_reads++;
    if (where == PSB_BSM) {
        *value = sleep_model.stolen;
        return sleep_model.stolen_error;
    }
    if (where == PSB_ASLS) {
        if (asls_read_error)
            return -EIO;
        *value = sleep_model.asls;
    } else {
        CHECK(where >= PCI_BASE_ADDRESS_0 && where <= PCI_BASE_ADDRESS_0 + 12);
        if (sleep_model.bar_read_error)
            return -EIO;
        *value = sleep_model.bar_config[(where - PCI_BASE_ADDRESS_0) / 4];
    }
    return 0;
}
static int pci_write_config_dword(struct pci_dev *p, int where, u32 value)
{
    CHECK(p == &host_pci && (where == PSB_ASLS || where == PSB_BSM) && owner.poulsback_sleeping);
    if (where == PSB_BSM) {
        sleep_model.bsm_writes++;
        if (!sleep_model.bsm_write_ignored)
            sleep_model.stolen = value;
        return 0;
    }
    sleep_model.asls_writes++;
    if (config_write_error)
        return (int)config_write_error;
    if (!sleep_model.asls_write_ignored)
        sleep_model.asls = value;
    return 0;
}
/* Probe's stolen mapping (psb_gem_mm_init): each call recorded; the span is not
 * dereferenced, only its PTEs are written into the GTT table. */
static unsigned int wc_maps;
static resource_size_t wc_start;
static unsigned long wc_bytes;
static char wc_stolen;
static void *ioremap_wc(resource_size_t start, unsigned long bytes)
{
    wc_maps++;
    wc_start = start;
    wc_bytes = bytes;
    return &wc_stolen;
}
#include "gem-init.current.inc"
/* Probe derives stolen memory from BSM and the GTT root; a failed read or a
 * base that is zero, off a page, at or above the root, or that spans more pages than the
 * aperture psb_gtt_init validated fails before the stolen mapping or any PTE write. A span
 * of exactly the aperture fills it; a valid one writes only its own pages. */
static int stolen_probe(u32 base, int read_error, size_t *written)
{
    int ret;
    sleep_model.stolen = base;
    sleep_model.stolen_error = read_error;
    wc_maps = 0;
    writes = reads = 0;
    post_read = false;
    expect_clear_lock = false; /* Actual GEM population is separately serialized. */
    ret = psb_gem_mm_init(&owner.dev);
    *written = writes;
    sleep_model.stolen_error = 0;
    if (ret) {
        CHECK(!wc_maps && !writes && !owner.mmap_mutex.initialized);
    } else {
        CHECK(wc_maps == 1 && wc_start == base && owner.vram_addr == &wc_stolen);
        CHECK(wc_bytes == owner.gtt.gtt_phys_start - base - PAGE_SIZE);
        CHECK(owner.gtt.stolen_size == wc_bytes && owner.vram_stolen_size == wc_bytes);
        CHECK(owner.stolen_base == base && writes == wc_bytes >> PAGE_SHIFT && reads == 1);
        mutex_destroy(&owner.mmap_mutex);
        owner.vram_addr = NULL;
    }
    return ret;
}
static void stolen_probe_bounds(void)
{
    const u32 root = 0x1f000000U;
    const u32 aperture = 256U << 20;
    size_t written;
    reset(256, 64);
    CHECK(psb_gtt_init(&owner.dev) == 0);
    CHECK(owner.gtt.gtt_phys_start == root && owner.gtt.gatt_pages == aperture >> PAGE_SHIFT);
    CHECK(stolen_probe(root - SZ_8M, 1, &written) == -EIO);
    CHECK(stolen_probe(0, 0, &written) == -EINVAL);
    CHECK(stolen_probe(root - SZ_8M + 0x800, 0, &written) == -EINVAL);
    CHECK(stolen_probe(root + SZ_1M, 0, &written) == -EINVAL);
    CHECK(stolen_probe(root, 0, &written) == -EINVAL);
    CHECK(stolen_probe(root - PAGE_SIZE, 0, &written) == -EINVAL);
    CHECK(stolen_probe(root - aperture - 2 * PAGE_SIZE, 0, &written) == -EINVAL);
    CHECK(stolen_probe(root - (u32)SZ_8M, 0, &written) == 0 &&
          written == (SZ_8M >> PAGE_SHIFT) - 1);
    CHECK(owner.gtt_map[written] == psb_gtt_mask_pte(scratch.pfn, PSB_MMU_CACHED_MEMORY));
    CHECK(stolen_probe(root - 2 * PAGE_SIZE, 0, &written) == 0 && written == 1);
    CHECK(stolen_probe(root - aperture - PAGE_SIZE, 0, &written) == 0 &&
          written == aperture >> PAGE_SHIFT && written == capacity);
    release_owner();
}
/* drm_probe_helper.c: poll_enable queues the connector poll unless poll_running is set, which a
 * probe sets. Linux 6.1's poll_disable does not clear it. */
static void drm_kms_helper_poll_disable(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    sleep_model.poll_disables++;
    if (LINUX_SERIES >= 606)
        dev->mode_config.poll_running = false;
}
static void drm_kms_helper_poll_enable(struct drm_device *dev)
{
    /* Left set on 6.1, so that no poll runs after a sleep. */
    CHECK(dev == &owner.dev && dev->mode_config.poll_running == (LINUX_SERIES < 606));
    sleep_model.poll_enables++;
    dev->mode_config.poll_running = true;
}
static int poulsback_engine_sleep_prepare(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && owner.poulsback_sleep_prepared && !dev->event_lock);
    /* The park ran last: no release queued, no retirement left to read a pipe. */
    CHECK(park.flushes && !park.queued && !park.retiring && !park.retire_delayed);
    CHECK(!park.flip_pending[0] && !park.flip_pending[1] && !sleep_model.flip_release_queued);
    sleep_model.prepares++;
    return sleep_model.prepare_error;
}
static void poulsback_engine_sleep_complete(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && owner.poulsback_sleep_prepared && !dev->event_lock);
    sleep_model.completes++;
}
static int poulsback_engine_sleep_suspend(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && sleep_model.saves);
    sleep_model.suspends++;
    return sleep_model.suspend_error;
}
static int poulsback_engine_sleep_resume(struct drm_device *dev, int error)
{
    CHECK(dev == &owner.dev);
    sleep_model.resumes++;
    if (error) {
        sleep_model.engine_wedged = true;
        return error;
    }
    CHECK(sleep_model.irq_requested && sleep_model.irq_masked && owner.poulsback_sleeping);
    sleep_model.engine_restored = !sleep_model.resume_error;
    return sleep_model.resume_error;
}
static int kobject_uevent_env(struct kobject *kobj, int action, char *envp[])
{
    CHECK(kobj == &card_device.kobj && action == KOBJ_CHANGE && envp[0] && !envp[1]);
    CHECK(strlen(envp[0]) < sizeof(sleep_model.uevent));
    strcpy(sleep_model.uevent, envp[0]);
    sleep_model.uevents++;
    return 0;
}
static int poulsback_video_sleep_prepare(struct drm_device *dev)
{
    (void)dev;
    return sleep_model.video_error;
}
static void poulsback_video_sleep_complete(struct drm_device *dev)
{
    (void)dev;
}
/* The HDMI function's sleep hold: Poulsbo and the fixture have none. */
static void poulsback_hdmi_sleep(struct drm_device *dev, bool sleep)
{
    (void)dev;
    (void)sleep;
}
static void poulsback_hdmi_reprobe(struct drm_device *dev)
{
    (void)dev;
}
static int poulsback_video_sleep_suspend(struct drm_device *dev)
{
    (void)dev;
    return 0;
}
static int poulsback_video_sleep_resume(struct drm_device *dev, int error)
{
    (void)dev;
    return error ?: sleep_model.video_resume_error;
}
static void __attribute__((unused)) gma_irq_seal(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    if (!owner.use_msi)
        CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
    owner.poulsback_sleeping = true;
    if (++sleep_model.irq_seals == sleep_model.fault_at_seal)
        sleep_model.lost = true;
}
static bool __attribute__((unused)) gma_irq_unseal(struct drm_device *dev, bool mmio_safe)
{
    CHECK(dev == &owner.dev && owner.poulsback_sleeping);
    if (sleep_model.vblank_disable_pending && !mmio_safe)
        return false;
    sleep_model.vblank_disable_pending = false;
    owner.poulsback_sleeping = false;
    if (sleep_model.intx_fail_after_unseal)
        sleep_model.intx_fail_read = sleep_model.intx_reads + 2;
    sleep_model.irq_unseals++;
    return true;
}
static void __attribute__((unused)) gma_irq_hold(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    owner.poulsback_sleeping = true;
    sleep_model.irq_holds++;
}
static void gma_irq_uninstall(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && owner.poulsback_sleeping);
    if (sleep_model.peer_pending)
        CHECK(sleep_model.irq_masked && (sleep_model.command & PCI_COMMAND_INTX_DISABLE));
    sleep_model.irq_uninstalls++;
    if (owner.use_msi) /* Linux pci_disable_msi re-enables the pin. */
        sleep_model.command &= ~PCI_COMMAND_INTX_DISABLE;
    if (sleep_model.peer_pending)
        CHECK(sleep_model.irq_masked); /* peer can run; our source cannot assert */
}
static int gma_irq_mask(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && owner.poulsback_sleeping && !sleep_model.irq_requested);
    if (sleep_model.peer_pending)
        CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
    sleep_model.irq_masked = !sleep_model.irq_mask_error;
    return sleep_model.irq_mask_error;
}
static int gma_irq_install_masked(struct drm_device *dev)
{
    CHECK(sleep_model.irq_masked && sleep_model.sgx_calls && owner.poulsback_sleeping);
    int ret = gma_irq_install(dev);
    if (ret && owner.use_msi)
        sleep_model.command &= ~PCI_COMMAND_INTX_DISABLE; /* request_irq cleanup */
    sleep_model.irq_requested = !ret;
    if (!ret && sleep_model.intx_fail_after_install)
        sleep_model.intx_fail_read = sleep_model.intx_reads + 2;
    if (!ret && sleep_model.intx_lose_after_install)
        sleep_model.intx_lose_read = sleep_model.intx_reads + 1;
    return ret;
}
static void gma_irq_free(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && owner.poulsback_sleeping);
    if (sleep_model.irq_requested) {
        CHECK(sleep_model.irq_masked && !sleep_model.irq_publishes);
        sleep_model.irq_requested = false;
        if (owner.use_msi)
            sleep_model.command &= ~PCI_COMMAND_INTX_DISABLE;
        sleep_model.irq_frees++;
    }
}
static int gma_irq_publish(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && sleep_model.irq_masked && owner.poulsback_sleeping);
    if (sleep_model.irq_publish_error) {
        if (sleep_model.intx_fail_on_publish)
            sleep_model.intx_fail_read = sleep_model.intx_reads + 1;
        return sleep_model.irq_publish_error;
    }
    if (sleep_model.irq_requested) {
        CHECK(sleep_model.engine_restored);
        sleep_model.irq_publishes++;
    } else {
        CHECK(!sleep_model.irq_uninstalls);
        sleep_model.irq_cancel_publishes++;
    }
    sleep_model.irq_masked = false;
    owner.poulsback_sleeping = false;
    return 0;
}
static void drm_crtc_vblank_off(struct drm_crtc *crtc)
{
    CHECK(crtc->dev == &owner.dev && !owner.poulsback_sleeping && !sleep_model.irq_uninstalls);
    CHECK(sleep_model.suspends && sleep_model.lid_pauses);
    CHECK(crtc->state->active);
    sleep_model.off_mask |= 1U << to_gma_crtc(crtc)->pipe;
    /* Linux clears the cached hardware mode clock when vblank goes off. */
    to_gma_crtc(crtc)->vblank_constants = false;
    sleep_model.vblank_offs++;
}
static void drm_calc_timestamping_constants(struct drm_crtc *crtc,
                                            const struct drm_display_mode *mode)
{
    CHECK(crtc->dev == &owner.dev && crtc->state->active);
    CHECK(mode == &crtc->state->adjusted_mode && mode->hdisplay && mode->vdisplay);
    to_gma_crtc(crtc)->vblank_constants = true;
}
static void drm_crtc_vblank_on(struct drm_crtc *crtc)
{
    CHECK(crtc->dev == &owner.dev && crtc->state->active);
    CHECK(!owner.poulsback_sleeping && sleep_model.irq_publishes);
    CHECK(to_gma_crtc(crtc)->vblank_constants);
    sleep_model.on_mask |= 1U << to_gma_crtc(crtc)->pipe;
    sleep_model.vblank_ons++;
}
int gma_display_get(struct drm_device *dev);
static void psb_lid_pause(struct drm_psb_private *p)
{
    CHECK(p == &owner && owner.poulsback_sleep_prepared && sleep_model.poll_disables);
    CHECK(!park.flushes);
    /* A lid worker queued again before the cancel finds the gate closed. */
    if (park.lid_rearm)
        CHECK(gma_display_get(&owner.dev) == -EBUSY);
    /* The sync cancel waits for a lid worker that took its user before the gate. */
    if (park.lid_user) {
        CHECK(owner.poulsback_display_users);
        owner.poulsback_display_users--;
        park.lid_user = false;
    }
    sleep_model.lid_pauses++;
}
static void psb_lid_resume(struct drm_psb_private *p)
{
    CHECK(p == &owner && !owner.poulsback_sleep_prepared && !owner.poulsback_sleeping);
    sleep_model.lid_resumes++;
}
static void psb_intel_opregion_asle_pause(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && owner.poulsback_sleeping && sleep_model.irq_uninstalls);
    sleep_model.asle_pauses++;
}
static void psb_intel_opregion_asle_resume(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && !owner.poulsback_sleep_prepared && !owner.poulsback_sleeping);
    sleep_model.asle_resumes++;
}
static int pci_save_state(struct pci_dev *p)
{
    CHECK(p == &host_pci && sleep_model.saves && !sleep_model.irq_uninstalls);
    CHECK(!p->state_saved && !sleep_model.downs && sleep_model.pmcsr == PCI_D0);
    if (!owner.use_msi)
        CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
    sleep_model.saved_command = sleep_model.command;
    p->state_saved = true; /* Even a failed capability save marks the header saved. */
    sleep_model.pci_saves++;
    return sleep_model.pci_save_error;
}
static int pci_load_saved_state(struct pci_dev *p, const void *saved)
{
    CHECK(p == &host_pci && !saved && !sleep_model.irq_uninstalls);
    p->state_saved = false;
    return 0;
}
static int pci_set_power_state(struct pci_dev *p, pci_power_t state)
{
    CHECK(p == &host_pci && sleep_model.downs && !sleep_model.down_error);
    CHECK(sleep_model.lid_pauses == 1 && sleep_model.asle_pauses == 1);
    CHECK(p->state_saved && state == PCI_D3hot);
    sleep_model.pci_suspends++;
    if (!sleep_model.pci_d3_ignored)
        sleep_model.pmcsr = (u16)state;
    return sleep_model.pci_suspend_error;
}
static void pcim_pin_device(struct pci_dev *p)
{
    CHECK(p == &host_pci && owner.poulsback_sleeping && owner.poulsback_sleep_error);
    sleep_model.pci_pins++;
}
/* Linux restores the standard config before invoking gma_system_resume. */
static void pci_core_resume(void)
{
    CHECK(host_pci.state_saved && sleep_model.pmcsr == PCI_D3hot);
    host_pci.state_saved = false;
    sleep_model.command = sleep_model.saved_command;
    sleep_model.pmcsr = PCI_D0;
}
static int psb_sgx_restore(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && restore_calls && !restore_error && sleep_model.irq_masked);
    sleep_model.sgx_calls++;
    return sleep_model.sgx_error;
}
static unsigned long event_lock(unsigned int *lock)
{
    CHECK(!*lock);
    *lock = 1;
    return 0;
}
static void event_unlock(unsigned int *lock, unsigned long flags)
{
    CHECK(*lock && !flags);
    *lock = 0;
}
#define spin_lock_irqsave(lock, flags) ((flags) = event_lock(lock))
#define spin_unlock_irqrestore(lock, flags) event_unlock(lock, flags)
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v, x) ((v) = (x))
#define smp_load_acquire(p) (*(p))
static int task_marker;
#define current ((void *)&task_marker)
#define WARN_ON(x) unexpected_warning(x)
static bool unexpected_warning(bool warned)
{
    CHECK(!warned);
    return warned;
}
/* The real park, from display-finish.current.inc below. */
struct poulsback_display_park;
int poulsback_display_psb_sleep_park(struct drm_device *dev, struct poulsback_display_park *counts);
#define msecs_to_jiffies(ms) ((unsigned long)(ms))
#define jiffies_to_msecs(j) ((unsigned int)(j))
#define time_after(a, b) ((long)((b) - (a)) < 0)
/* poulsback_chip_power.c's sleep steps; test_oaktrail_system_sleep.c runs their bodies. */
static bool oaktrail_sleep_admitted(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    return sleep_model.oaktrail && !sleep_model.unsupported;
}
static bool psb_sgx_has_island(struct drm_device *dev)
{
    CHECK(dev == &owner.dev);
    return sleep_model.oaktrail;
}
static int oaktrail_sleep_ports(struct drm_device *dev, bool resume, bool *unknown)
{
    CHECK(dev == &owner.dev && sleep_model.oaktrail);
    sleep_model.port_checks++;
    sleep_model.port_resumes += resume;
    if (sleep_model.ports_error == -EIO)
        *unknown = true;
    return sleep_model.ports_error;
}
/* Each chip's own blank, before the display registers return. Their bodies run
 * in test_oaktrail_system_sleep.c and test_psb_sleep_blank.c. */
static int sleep_blank_model(struct drm_device *dev, bool oaktrail)
{
    CHECK(dev == &owner.dev && sleep_model.oaktrail == oaktrail && !restore_calls);
    /* HW-DISP-001: the save reads a pipe's registers, so never after its stop. */
    CHECK(sleep_model.saves);
    /* A wake, after the power-down, has the power back first: Cedarview's self-refresh goes off
     * with it. */
    CHECK(power_calls || !sleep_model.downs);
    sleep_model.blanks++;
    return sleep_model.blank_error;
}
static int psb_sleep_blank(struct drm_device *dev)
{
    return sleep_blank_model(dev, false);
}
static int oaktrail_sleep_blank(struct drm_device *dev)
{
    return sleep_blank_model(dev, true);
}
void gma_display_put(struct drm_device *dev);
/* The atomic helpers the loader of an image turns its display off and on with. */
#define PM_HIBERNATION_PREPARE 1
#define PM_POST_HIBERNATION 2
#define PM_RESTORE_PREPARE 5
#define PM_POST_RESTORE 6
#define NOTIFY_DONE 0
struct notifier_block {
    int (*notifier_call)(struct notifier_block *nb, unsigned long event, void *data);
};
struct drm_modeset_acquire_ctx {
    int unused;
};
static bool modeset_all_locked;
#define DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, flags, locked)                                        \
    do {                                                                                           \
        (void)(dev);                                                                               \
        (void)&(ctx);                                                                              \
        (void)(flags);                                                                             \
        CHECK(!modeset_all_locked);                                                                \
        modeset_all_locked = true;                                                                 \
        (locked) = 0;
#define DRM_MODESET_LOCK_ALL_END(dev, ctx, locked)                                                 \
    modeset_all_locked = false;                                                                    \
    }                                                                                              \
    while (0)
static struct {
    unsigned int offs, ons, puts;
    int off_error, on_error;
    bool users_stay; /* the mode set leaves a display user in place */
} quiesce;
static char duplicated_state;
static struct drm_crtc_state kept_crtc;
#define for_each_new_crtc_in_state(state, crtc, new_state, i)                                      \
    for ((void)(state), (void)(crtc = NULL), (new_state) = &kept_crtc, (i) = 0; (i) < 1; (i)++)
static struct drm_atomic_state *drm_atomic_helper_suspend(struct drm_device *dev)
{
    /* A commit takes a display user: the gate must be open. */
    CHECK(dev == &owner.dev && !owner.poulsback_sleep_prepared && !sleep_model.poll_disables);
    quiesce.offs++;
    if (quiesce.off_error)
        return (struct drm_atomic_state *)(intptr_t)quiesce.off_error;
    if (!quiesce.users_stay)
        owner.poulsback_display_users = 0;
    return (struct drm_atomic_state *)&duplicated_state;
}
static int drm_atomic_helper_commit_duplicated_state(struct drm_atomic_state *state,
                                                     struct drm_modeset_acquire_ctx *ctx)
{
    (void)ctx;
    CHECK(state == (struct drm_atomic_state *)&duplicated_state);
    CHECK(!owner.poulsback_sleep_prepared && !owner.poulsback_sleeping && modeset_all_locked);
    CHECK(kept_crtc.mode_changed == kept_crtc.enable);
    quiesce.ons++;
    return quiesce.on_error;
}
static void drm_atomic_state_put(struct drm_atomic_state *state)
{
    CHECK(state == (struct drm_atomic_state *)&duplicated_state);
    quiesce.puts++;
}
/* The caches go first: no register, config word or GTT entry was touched. */
static unsigned int flush_after;
static int wbinvd_on_all_cpus(void)
{
    CHECK(config_reads + config_writes + mmio_reads + mmio_writes == flush_after);
    sleep_model.cache_flushes++;
    return 0;
}
/* Stolen memory is filled again once the pipes are dark and the GTT is back, and
 * before the display registers light them. */
static void psb_fbdev_clear(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && sleep_model.blanks && !restore_calls);
    CHECK(!memcmp(owner.gtt_map, owner.poulsback_sleep_gtt,
                  (size_t)owner.gtt.gatt_pages * sizeof(u32)));
    sleep_model.console_clears++;
}
static void gma_cursor_load(struct drm_crtc *crtc, struct drm_framebuffer *fb)
{
    CHECK(crtc->dev == &owner.dev && fb && sleep_model.console_clears && !restore_calls);
    sleep_model.cursor_loaded = fb;
    sleep_model.cursor_loads++;
}
static void psb_intel_opregion_restore(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && sleep_model.irq_publishes);
    sleep_model.mailbox_restores++;
}
/* The EC's level takes a display user, so the gate is open again. */
static void gma_acpi_backlight_restore(struct drm_device *dev)
{
    CHECK(!gma_display_get(dev));
    gma_display_put(dev);
    sleep_model.level_restores++;
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "power-resume.current.inc"
#include "sleep-chips.current.inc"
#pragma GCC diagnostic pop
/* A process may not call this: the interrupt handler's locks do not keep the interrupt out. */
static int hotplug_interrupt(struct drm_device *dev)
{
    (void)dev;
    CHECK(!"hotplug called by a sleep");
    return 0;
}
/* The chips' own sleep data and PCI steps over this file's power models. */
#define MODEL_OPS                                                                                  \
    .hotplug = hotplug_interrupt, .power_up = power_up, .restore_regs = restore_regs,              \
    .save_regs = save_regs, .power_down = power_down, .save_crtc = save_crtc,                      \
    .restore_crtc = restore_crtc, .sgx_power = sgx_power
static const struct psb_ops ops = {MODEL_OPS, PSB_SLEEP_DATA};
static const struct psb_ops oaktrail_ops = {MODEL_OPS, OAKTRAIL_SLEEP_DATA};
/* Reads the outputs again: with the pipes back and the poll on, which the probe needs. */
static unsigned int probes;
/* The driver's own refuses every board; what follows a sleep that it admits is tested here. */
static bool cdv_sleep_supported(struct drm_device *dev)
{
    return dev == &owner.dev && owner.cdv_sleep;
}

static void cdv_sleep_probe(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && !owner.poulsback_sleep_prepared && !owner.poulsback_quiesced);
    CHECK(sleep_model.poll_enables == sleep_model.poll_disables);
    probes++;
}
static const struct psb_ops cdv_ops = {MODEL_OPS, .sleep_probe = cdv_sleep_probe, CDV_SLEEP_DATA};
#include "console-switch.current.inc"
/* fbdev's console leaves the screen to the PM console switch on each machine that can sleep:
 * its power ports alone do not make an Oak Trail board one. */
static void console_vt_switch(void)
{
    static const struct psb_ops none = {MODEL_OPS};
    memset(&sleep_model, 0, sizeof(sleep_model));
    owner.ops = &none;
    CHECK(console_skips_vt_switch(&owner.dev));
    owner.ops = &ops;
    CHECK(!console_skips_vt_switch(&owner.dev));
    owner.ops = &oaktrail_ops;
    sleep_model.oaktrail = true;
    CHECK(!console_skips_vt_switch(&owner.dev));
    sleep_model.unsupported = true;
    CHECK(console_skips_vt_switch(&owner.dev));
    memset(&sleep_model, 0, sizeof(sleep_model));
    owner.ops = NULL;
}
#undef WARN_ON

/* Compile the applied PCI and PM initializers over typed host boundaries. */
struct dev_pm_ops {
    int (*prepare)(struct device *);
    void (*complete)(struct device *);
    int (*suspend)(struct device *), (*resume)(struct device *);
    int (*freeze)(struct device *), (*thaw)(struct device *);
    int (*poweroff)(struct device *), (*restore)(struct device *);
    int (*runtime_suspend)(struct device *), (*runtime_resume)(struct device *);
};
struct pci_driver {
    const char *name;
    const void *id_table;
    int (*probe)(void);
    void (*remove)(void);
    void (*shutdown)(void);
    struct {
        const struct dev_pm_ops *pm;
        bool suppress_bind_attrs;
    } driver;
};
#define DRIVER_NAME "psb"
static const int pciidlist[] = {0};
static int psb_pci_probe(void)
{
    return 0;
}
static void psb_pci_remove(void)
{
}
static void psb_pci_shutdown(void)
{
}
#include "sleep-registration.current.inc"

/* Actual bounded caller, two persistent BUSY owners, no real sleep/release. */
/* A framebuffer: typed (poulsback's) or gma500's legacy one over a GEM object. */
static bool poulsback_framebuffer_is_object(const struct drm_framebuffer *fb)
{
    return fb->typed;
}
struct drm_plane;
struct poulsback_display_window {
    struct mutex lock;
    struct drm_device *dev;
};
struct poulsback_display_owner {
    struct drm_framebuffer *legacy;
    struct drm_display_mode mode;
    struct poulsback_display_window window;
    struct drm_crtc *crtc;
    struct drm_framebuffer *shown;
    u32 pipe, stops;
    bool held;
};
static int finish_result = -EBUSY;
static int psb_owner_finish(struct poulsback_display_owner *o, bool undo)
{
    unsigned int pipe = o == owner.poulsback_display_owners[1];
    CHECK(!undo);
    CHECK(finish_budget_test);
    finish_budget_calls[pipe]++;
    return finish_result;
}
static struct drm_framebuffer *psb_plane_fb(const struct drm_plane *plane)
{
    CHECK(modeset_all_locked);
    return plane->fb;
}
/* A flip settles at its target count (park.flip_pending calls later): its
 * release, which holds a display user, goes to the display queue. */
static bool psb_flip_pending(struct drm_crtc *crtc, u32 pipe)
{
    CHECK(pipe < 2 && crtc == owner.pipe_to_crtc_mapping[pipe] && !owner.dev.event_lock);
    if (!park.flip_pending[pipe])
        return false;
    if (--park.flip_pending[pipe])
        return true;
    park.queued++;
    return false;
}
/* The display queue: flip releases, and a retirement that reads the pipe. */
static void flush_workqueue(struct workqueue_struct *wq)
{
    CHECK(wq == owner.poulsback_display_wq && !modeset_all_locked && !owner.dev.event_lock);
    park.flushes++;
    for (; park.queued; park.queued--, park.released++) {
        CHECK(owner.poulsback_display_users);
        owner.poulsback_display_users--;
        /* The release put the last reference of a framebuffer X removed:
         * framebuffer_destroy queues its retirement with a display user. */
        if (park.release_retires) {
            owner.poulsback_display_users++;
            park.retiring = park.release_retires;
            park.retire_delayed = true;
            park.release_retires = 0;
        }
    }
    if (park.retiring && !park.retire_delayed)
        park_retire_poll();
    if (sleep_model.flip_release_queued) {
        owner.gtt_map[retired_flip] = psb_gtt_mask_pte(scratch.pfn, PSB_MMU_CACHED_MEMORY);
        sleep_model.flip_release_queued = false;
        CHECK(owner.poulsback_display_users);
        owner.poulsback_display_users--;
    }
}
#define spin_lock_irq(lock) ((void)event_lock(lock))
#define spin_unlock_irq(lock) event_unlock(lock, 0)
/* Retirement dates (psb_owner_frames_after): framebuffers are their images. */
struct poulsback_display_image {
    struct poulsback_display_window *window;
    u32 frame, stops;
    bool replaced, mapped;
};
struct psb_pipe_position {
    u32 frame, pixel, scanline;
    bool enabled;
};
static u32 pipe_frame;
static int poulsback_display_enter(struct poulsback_display_window *w, int *idx)
{
    CHECK(w->lock.held);
    *idx = 7;
    return 0;
}
static int poulsback_display_exit(struct poulsback_display_window *w, int idx, int ret)
{
    CHECK(w->lock.held && idx == 7);
    return ret;
}
static int psb_pipe_position(struct drm_device *dev, u32 pipe, struct psb_pipe_position *at)
{
    CHECK(dev == &owner.dev && pipe < 2);
    at->frame = pipe_frame & 0xffffff;
    at->enabled = true;
    return 0;
}
#define poulsback_framebuffer_image(fb) ((struct poulsback_display_image *)(fb))
static int poulsback_display_unmap(struct poulsback_display_image *m)
{
    CHECK(m->mapped && m->window->lock.held);
    m->mapped = false;
    return 0;
}

static bool display_modeset_locked, connector_iter_open;
struct drm_connector_list_iter {
    struct drm_device *dev;
};
static void drm_modeset_lock_all(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && !display_modeset_locked);
    display_modeset_locked = true;
}
static void drm_modeset_unlock_all(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && display_modeset_locked && !connector_iter_open);
    display_modeset_locked = false;
}
static void drm_connector_list_iter_begin(struct drm_device *dev,
                                          struct drm_connector_list_iter *it)
{
    CHECK(dev == &owner.dev && display_modeset_locked && !connector_iter_open);
    it->dev = dev;
    connector_iter_open = true;
}
static void drm_connector_list_iter_end(struct drm_connector_list_iter *it)
{
    CHECK(it->dev == &owner.dev && display_modeset_locked && connector_iter_open);
    connector_iter_open = false;
}
/* The arbitration and watermark words as the suspend finds them, in the order of their restore. */
static const struct register_word display_words[] = {
    {DSPARB, 0x00001d9c}, {DSPFW1, 0x3f8f0101}, {DSPFW2, 0x0b0f0202}, {DSPFW3, 0x00000303},
    {DSPFW4, 0x08030404}, {DSPFW5, 0x04040505}, {DSPFW6, 0x00000606}, {DSPCHICKENBIT, 0x00000707}};
static u32 display_read(struct drm_psb_private *p, u32 where)
{
    CHECK(p == &owner && sleep_model.real_panel && !display_modeset_locked);
    sleep_model.display_reads++;
    for (size_t i = 0; i < ARRAY_SIZE(display_words); i++)
        if (display_words[i].where == where)
            return display_words[i].value;
    CHECK(!"a display register that the suspend does not save");
    return 0;
}
static void display_write(struct drm_psb_private *p, u32 value, u32 where)
{
    CHECK(p == &owner && sleep_model.real_panel && !display_modeset_locked);
    restored_add(where, value);
}
#define to_gma_connector(c) container_of(c, struct gma_connector, base)
#define list_for_each_entry(crtc, list, member)                                                    \
    for ((crtc) = *(list); (crtc); (crtc) = (crtc)->next)
#define drm_for_each_connector_iter(connector, it)                                                 \
    for ((connector) = &panel_connector.base; (connector); (connector) = NULL)
/* Poulsbo's display priority on resume (HW-OVL-007), after the saved words. */
static void poulsback_display_psb_priority(struct drm_device *dev)
{
    CHECK(dev == &owner.dev && sleep_model.real_panel);
    sleep_model.priority_sets++;
    sleep_model.priority_after = restored_count;
}
#undef PSB_RVDC32
#undef PSB_WVDC32
#define PSB_RVDC32(where) display_read(dev_priv, (where))
#define PSB_WVDC32(value, where) display_write(dev_priv, (value), (where))
#include "display-restore.current.inc"
#undef PSB_RVDC32
#undef PSB_WVDC32
#define PSB_RVDC32(where) register_read(dev_priv, (where))
#define PSB_WVDC32(value, where) register_write(dev_priv, (value), (where))

/* One CRTC's new state: the request psb_commit_legacy reads. */
struct drm_atomic_state {
    struct drm_crtc_state *crtc;
    struct drm_plane_state *plane;
};
static struct drm_crtc_state *drm_atomic_get_new_crtc_state(struct drm_atomic_state *s,
                                                            struct drm_crtc *crtc)
{
    (void)crtc;
    return s->crtc;
}
static struct drm_plane_state *drm_atomic_get_new_plane_state(struct drm_atomic_state *s,
                                                              struct drm_plane *plane)
{
    (void)plane;
    return s->plane;
}
static bool drm_mode_equal(const struct drm_display_mode *a, const struct drm_display_mode *b)
{
    return a->hdisplay == b->hdisplay && a->vdisplay == b->vdisplay;
}
static unsigned int modeset_lock_checks, legacy_warnings;
static bool drm_modeset_is_locked(const struct drm_modeset_lock *lock)
{
    modeset_lock_checks++;
    return lock->locked;
}
#define WARN_ON(x)                                                                                 \
    ({                                                                                             \
        bool warned_ = !!(x);                                                                      \
        if (warned_)                                                                               \
            legacy_warnings++;                                                                     \
        warned_;                                                                                   \
    })
#include "display-finish.current.inc"
/* Only a request that changes the idle owner's record finishes it, and a refused
 * finish refuses the commit. */
static void display_legacy_change(void)
{
    static struct drm_framebuffer *const legacy = (struct drm_framebuffer *)&owner;
    static struct drm_framebuffer *const other = (struct drm_framebuffer *)&owner.dev;
    struct drm_display_mode same = {1024, 600}, smaller = {800, 600};
    struct poulsback_display_owner second = {.legacy = legacy, .mode = {1024, 600}};
    struct drm_plane primary = {.mutex = {true}};
    struct gma_crtc gma = {.base = {.dev = &owner.dev, .primary = &primary, .mutex = {true}},
                           .pipe = 1};
    const struct {
        struct drm_framebuffer *fb;
        struct drm_display_mode *mode;
        unsigned int x, y;
        bool finishes;
    } cases[] = {
        {legacy, &same, 0, 0, false},  {legacy, &smaller, 0, 0, true}, {other, &same, 0, 0, true},
        {legacy, &same, 8, 0, true},   {legacy, &same, 0, 8, true},    {NULL, NULL, 0, 0, true},
        {other, &smaller, 0, 0, true},
    };
    const int results[] = {0, -EBUSY, -EIO};
    finish_budget_test = true;
    owner.poulsback_display_owners[1] = &second;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        for (size_t r = 0; r < sizeof(results) / sizeof(results[0]); r++) {
            struct drm_crtc_state cs = {.enable = cases[i].mode != NULL,
                                        .mode = cases[i].mode ? *cases[i].mode : same};
            struct drm_plane_state ps = {cases[i].fb, cases[i].x << 16, cases[i].y << 16};
            struct drm_atomic_state state = {&cs, &ps};
            unsigned int calls = finish_budget_calls[1], locks = modeset_lock_checks,
                         warns = legacy_warnings;
            int expected = cases[i].finishes ? results[r] : 0;
            finish_result = results[r];
            CHECK(psb_commit_legacy(&state, &gma.base) == expected);
            CHECK(finish_budget_calls[1] == calls + cases[i].finishes);
            CHECK(modeset_lock_checks == locks + 2u * cases[i].finishes);
            CHECK(legacy_warnings == warns);
        }
    /* An unlocked CRTC or primary plane warns cleanly without requiring unrelated CRTC locks. */
    finish_result = 0;
    struct drm_crtc_state changed = {.enable = true, .mode = smaller};
    struct drm_plane_state same_plane = {legacy, 0, 0};
    struct drm_atomic_state unlocked_state = {&changed, &same_plane};
    unsigned int base_warns = legacy_warnings;
    gma.base.mutex.locked = false;
    CHECK(!psb_commit_legacy(&unlocked_state, &gma.base));
    CHECK(legacy_warnings == base_warns + 1u);
    gma.base.mutex.locked = true;
    primary.mutex.locked = false;
    CHECK(!psb_commit_legacy(&unlocked_state, &gma.base));
    CHECK(legacy_warnings == base_warns + 2u);
    primary.mutex.locked = true;
    legacy_warnings = base_warns;
    /* No owner on the pipe, and a CRTC with no pipe, leave every request to the stock path. */
    owner.poulsback_display_owners[1] = NULL;
    struct drm_crtc_state off = {.mode = smaller};
    struct drm_plane_state none_plane = {other, 0, 0};
    struct drm_atomic_state none = {&off, &none_plane};
    unsigned int calls = finish_budget_calls[1];
    CHECK(!psb_commit_legacy(&none, &gma.base));
    owner.poulsback_display_owners[1] = &second;
    gma.pipe = -1;
    CHECK(!psb_commit_legacy(&none, &gma.base));
    gma.pipe = 2;
    CHECK(!psb_commit_legacy(&none, &gma.base));
    CHECK(finish_budget_calls[1] == calls);
    gma.pipe = 1;
    owner.poulsback_display_owners[1] = NULL;
    memset(finish_budget_calls, 0, sizeof(finish_budget_calls));
    finish_result = -EBUSY;
    finish_budget_test = false;
}
static void display_finish_budget(void)
{
    struct poulsback_display_owner first = {0}, second = {0};
    owner.poulsback_display_owners[0] = &first;
    owner.poulsback_display_owners[1] = &second;
    finish_budget_test = true;
    poulsback_display_psb_finish(&owner.dev);
    CHECK(finish_budget_calls[0] == 50 && finish_budget_calls[1] == 50);
    CHECK(finish_budget_sleeps == 98);
    CHECK(owner.poulsback_display_owners[0] == &first);
    CHECK(owner.poulsback_display_owners[1] == &second);
    finish_budget_test = false;
    owner.poulsback_display_owners[0] = NULL;
    owner.poulsback_display_owners[1] = NULL;
}
/* Apertures and panels the devices do not qualify: at load each CRTC's cursor takes
 * its stolen pages (psb_modeset_init), on Poulsbo and Oak Trail alike, before psbfb_probe sizes
 * the console against all of stolen memory and psbfb_create allocates it there. 32 bpp needs
 * the console beside the cursors; a console that fits stolen memory but not beside them gets
 * no buffer at all on Linux 6.1 and 16 bpp on every other series; below that 16 bpp, whose typed
 * shows display_pitch_join refuses; below 16 bpp beside the cursors, no console. */
static void console_stolen(void)
{
    static const u32 panels[][2] = {
        {1024, 600}, {1280, 800}, {1366, 768}, {1600, 768}, {1920, 1080}};
    static struct drm_fb_helper helper = {.dev = &owner.dev, .client = {&owner.dev, NULL}};
    static const unsigned int chip_crtcs[] = {PSB_CRTC_CURSORS, OAKTRAIL_CRTC_CURSORS};
    const size_t count = sizeof(panels) / sizeof(panels[0]);
    const bool retry = LINUX_SERIES != 601;
    reset(256, 64);
    host_pci.resource[PSB_GATT_RESOURCE].start = 0xD0000000UL;
    host_pci.resource[PSB_GATT_RESOURCE].end = 0xD0000000UL + (256UL << 20) - 1;
    CHECK(psb_gtt_init(&owner.dev) == 0);
    allocations_tracked = console_allocate = true;
    for (size_t n = 0; n < 2 * count; n++) {
        const unsigned int crtcs = chip_crtcs[n / count];
        const unsigned long cursors = crtcs * 4UL * PAGE_SIZE;
        const u32 width = panels[n % count][0], height = panels[n % count][1];
        const unsigned long b32 =
            ALIGN((unsigned long)console_pitch(width, 32) * height, PAGE_SIZE);
        const unsigned long b16 =
            ALIGN((unsigned long)console_pitch(width, 16) * height, PAGE_SIZE);
        const struct {
            unsigned long stolen;
            bool console;
            u32 bpp;
        } rows[] = {
            {b32 + cursors, true, 32},     {b32 + cursors - PAGE_SIZE, retry, retry ? 16 : 32},
            {b32, retry, retry ? 16 : 32}, {b32 - PAGE_SIZE, true, 16},
            {b16 + cursors, true, 16},     {b16 + cursors - PAGE_SIZE, false, 16}};
        CHECK(b16 + cursors < b32 - PAGE_SIZE);
        for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
            struct drm_fb_helper_surface_size size = {width, height, 32, 24};
            gem_objects_used = 0;
            allocations_next = 0;
            owner.vram_stolen_size = rows[r].stolen;
            owner.gtt.stolen_size = (u32)rows[r].stolen;
            for (unsigned int c = 0; c < crtcs; c++)
                CHECK(!IS_ERR(cursor_stolen(&owner.dev)));
            CHECK((psbfb_probe(&helper, &size) == 0) == rows[r].console &&
                  console_bpp == rows[r].bpp);
        }
    }
    allocations_tracked = console_allocate = false;
    release_owner();
}

/* An APERTURE_MB of 0: a chip without BARs for its aperture and page table. */
static void sleep_prepared_for(unsigned int aperture_mb)
{
    memset(&sleep_model, 0, sizeof(sleep_model));
    sleep_io = corrupt_sleep_read = false;
    snapshot_bad_read = snapshot_bad_persistent = asls_read_error = false;
    snapshot_bad_reads = 0;
    memset(&park, 0, sizeof(park));
    memset(&overlay, 0, sizeof(overlay));
    jiffies = 0;
    unsigned int pages = aperture_mb ? aperture_mb / 4 : 64;
    reset(aperture_mb, aperture_mb ? pages : 0);
    if (!aperture_mb)
        host_pci.resource[PSB_GTT_RESOURCE].start = host_pci.resource[PSB_GATT_RESOURCE].start = 0;
    owner.dev.mode_config.poll_running = true;
    sleep_model.stolen = 0x3f800000U;
    pgetbl = sleep_model.stolen + SZ_8M - (pages << PAGE_SHIFT);
    gmch = 0x30;
    CHECK(psb_gtt_init(&owner.dev) == 0);
    owner.ops = &ops;
    reset_log();
    pm_suspend_target_state = PM_SUSPEND_MEM;
    sleep_io = true;
    owner.stolen_base = sleep_model.stolen;
    owner.gtt.stolen_size = owner.vram_stolen_size =
        owner.gtt.gtt_phys_start - owner.stolen_base - PAGE_SIZE;
    host_pci.pm_cap = 0xd0;
    owner.vdc_phys_start = host_pci.resource[PSB_MMIO_RESOURCE].start = 0xfd600000U;
    host_pci.length[PSB_MMIO_RESOURCE] = PSB_VDC_SIZE;
    for (unsigned int bar = 0; bar < ARRAY_SIZE(sleep_model.bar_config); bar++) {
        host_pci.resource[bar].flags = IORESOURCE_MEM;
        sleep_model.bar_config[bar] = (u32)host_pci.resource[bar].start;
    }
    sleep_model.command = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
    sleep_model.msac = aperture_mb == 128 ? 3 : 2;
    owner.opregion.header = &host_pci;
    owner.opregion.asls = sleep_model.asls = 0x3f5c0bdcU;
    config_reads = config_writes = mmio_reads = mmio_writes = 0;
    /* Distinct bindings must survive, not become scratch-page mappings. */
    for (u32 i = 0; i < owner.gtt.gatt_pages; i++)
        owner.gtt_map[i] = (i << PAGE_SHIFT) | 1U;
}
static void sleep_prepared(void)
{
    sleep_prepared_for(128);
}

/* The SCH with MSI: PCI keeps the function pin disabled. */
static void sleep_prepared_msi(void)
{
    sleep_prepared();
    owner.use_msi = true;
    sleep_model.command |= PCI_COMMAND_INTX_DISABLE;
}

static void sleep_prepare_cancel(void)
{
    for (unsigned int failure = 0; failure < 10; failure++) {
        sleep_prepared();
        switch (failure) {
        case 0:
            owner.ops = &oaktrail_ops;
            sleep_model.unsupported = true;
            break;
        case 1:
            sleep_model.unbound = true;
            break;
        case 2:
            sleep_model.lost = true;
            break;
        case 3:
            sleep_model.retained = true;
            break;
        case 4:
            CHECK(!gma_display_get(&owner.dev));
            break;
        case 5:
            sleep_model.prepare_error = -ETIMEDOUT;
            break;
        case 6:
            pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
            break;
        case 7:
            pm_suspend_target_state = 2; /* standby */
            break;
        case 8:
            /* Healthy jobs still run at the drain's limit: this attempt only. */
            sleep_model.prepare_error = -EAGAIN;
            break;
        case 9:
            /* The board is named before the state: deep sleep would not work here either. */
            owner.ops = &oaktrail_ops;
            sleep_model.unsupported = true;
            pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
            break;
        }
        bool target = failure == 0 || failure == 6 || failure == 7 || failure == 9;
        bool engine = failure == 5 || failure == 8;
        int expected = target                         ? -EOPNOTSUPP
                       : failure == 4 || failure == 8 ? -EBUSY
                       : failure == 5                 ? -ETIMEDOUT
                                                      : -EIO;
        static const char *const reason[] = {"board",  "held",   "held",  "held", NULL,
                                             "engine", "s2idle", "state", NULL,   "board"};
        CHECK(gma_system_prepare(&host_pci.dev) == expected);
        /* Each lasting refusal names its reason once; a busy display is no reason. */
        CHECK(sleep_model.uevents == (reason[failure] != NULL));
        CHECK(!reason[failure] ||
              !strcmp(sleep_model.uevent + strlen("POULSBACK_SLEEP="), reason[failure]));
        CHECK(!owner.poulsback_sleep_prepared && !sleep_model.allocations);
        CHECK(sleep_model.prepares == engine);
        /* Only a refusal after the gate closed stopped and restarted the polls. */
        CHECK(sleep_model.poll_disables == (failure == 4 || engine));
        CHECK(sleep_model.poll_enables == sleep_model.poll_disables);
        CHECK(sleep_model.lid_pauses == sleep_model.poll_disables);
        CHECK(sleep_model.lid_resumes == sleep_model.poll_disables);
        /* A user that outlives the bounded wait: one second, one line. */
        CHECK(park.expiry_logs == (failure == 4) && park.sleeps == (failure == 4 ? 201 : 0));
        if (failure == 4)
            gma_display_put(&owner.dev);
        gma_system_complete(&host_pci.dev);
        CHECK(!sleep_model.module_refs && !sleep_model.device_refs);
        CHECK(sleep_model.poll_enables == sleep_model.poll_disables && !sleep_model.irq_uninstalls);
        release_owner();
    }
    /* A display island left in an unknown state by its overlay
     * cycle refuses system sleep (its save, HDMI sleep and resume would touch
     * it), with nothing parked, gated or taken; the gate stays as the cycle
     * left it. */
    sleep_prepared();
    owner.poulsback_display_island_unknown = true;
    owner.poulsback_display_cycling = true;
    CHECK(gma_system_prepare(&host_pci.dev) == -EBUSY);
    CHECK(sleep_model.uevents == 1 && !strcmp(sleep_model.uevent, "POULSBACK_SLEEP=display"));
    CHECK(!owner.poulsback_sleep_prepared && !sleep_model.prepares && !sleep_model.poll_disables);
    CHECK(!sleep_model.module_refs && !sleep_model.device_refs && !sleep_model.allocations);
    CHECK(owner.poulsback_display_cycling && gma_display_get(&owner.dev) == -EBUSY);
    owner.poulsback_display_island_unknown = false;
    owner.poulsback_display_cycling = false;
    release_owner();
    /* A cycle in flight across that first test (its user here; park
     * waits behind its modeset locks) that ends unknown: the test after the
     * park refuses, and the gate and polls reopen. */
    sleep_prepared();
    CHECK(!gma_display_get(&owner.dev));
    park.leave_after = 3;
    park.unknown_at_leave = true;
    CHECK(gma_system_prepare(&host_pci.dev) == -EBUSY);
    CHECK(sleep_model.uevents == 1 && !strcmp(sleep_model.uevent, "POULSBACK_SLEEP=display"));
    CHECK(park.sleeps == 3 && !owner.poulsback_display_users);
    CHECK(!owner.poulsback_sleep_prepared && !sleep_model.prepares);
    CHECK(sleep_model.poll_disables == 1 && sleep_model.poll_enables == 1);
    CHECK(sleep_model.lid_pauses == 1 && sleep_model.lid_resumes == 1);
    CHECK(!sleep_model.module_refs && !sleep_model.device_refs && !sleep_model.allocations);
    owner.poulsback_display_island_unknown = false;
    release_owner();
    /* A display owner held after an error refuses in the park, with its reason; the gate and
     * polls reopen. */
    sleep_prepared();
    struct poulsback_display_owner held_owner = {.held = true};
    held_owner.window.lock.initialized = 1;
    owner.poulsback_display_owners[0] = &held_owner;
    CHECK(gma_system_prepare(&host_pci.dev) == -EIO);
    CHECK(sleep_model.uevents == 1 && !strcmp(sleep_model.uevent, "POULSBACK_SLEEP=held"));
    CHECK(!owner.poulsback_sleep_prepared && !sleep_model.prepares);
    CHECK(sleep_model.poll_disables == 1 && sleep_model.poll_enables == 1);
    owner.poulsback_display_owners[0] = NULL;
    release_owner();
    /* A decoder in HOLD refuses after the engine parked: the engine resumes. */
    sleep_prepared();
    sleep_model.video_error = -EBUSY;
    CHECK(gma_system_prepare(&host_pci.dev) == -EBUSY);
    CHECK(sleep_model.uevents == 1 && !strcmp(sleep_model.uevent, "POULSBACK_SLEEP=video"));
    CHECK(sleep_model.prepares == 1 && sleep_model.completes == 1);
    CHECK(!owner.poulsback_sleep_prepared && !sleep_model.module_refs && !sleep_model.device_refs);
    release_owner();
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    /* A second prepare while one is in flight refuses without a reason. */
    CHECK(gma_system_prepare(&host_pci.dev) == -EBUSY);
    CHECK(!sleep_model.uevents);
    CHECK(gma_display_get(&owner.dev) == -EBUSY);
    CHECK(sleep_model.module_refs == 1 && sleep_model.device_refs == 1);
    CHECK(sleep_model.prepares == 1);
    gma_system_complete(&host_pci.dev);
    gma_system_complete(&host_pci.dev);
    CHECK(!owner.poulsback_sleep_prepared && !sleep_model.module_refs && !sleep_model.device_refs);
    CHECK(sleep_model.lid_resumes == 1 && sleep_model.asle_resumes == 1);
    CHECK(sleep_model.poll_disables == 1 && sleep_model.poll_enables == 1);
    CHECK(!sleep_model.allocations && sleep_model.completes == 1 && !park.parked_logs);
    CHECK(!gma_display_get(&owner.dev));
    gma_display_put(&owner.dev);
    release_owner();
}

static void sleep_cancel_before_power(void)
{
    for (unsigned int failure = 0; failure < 7; failure++) {
        sleep_prepared();
        if (failure != 5)
            CHECK(!gma_system_prepare(&host_pci.dev));
        switch (failure) {
        case 0:
            owner.gtt.gatt_pages = 0;
            break;
        case 1:
            owner.gtt.gatt_pages = UINT_MAX;
            break;
        case 2:
            sleep_model.allocation_error = true;
            break;
        case 3:
            sleep_model.save_error = -ENOMEM; /* -EIO holds */
            break;
        case 4:
            sleep_model.suspend_error = -ETIMEDOUT;
            break;
        case 6:
            sleep_model.pci_save_error = -ENOMEM;
            break;
        }
        int expected = failure < 2    ? -ENODEV
                       : failure == 4 ? -ETIMEDOUT
                       : failure == 5 ? -EBUSY
                                      : -ENOMEM;
        CHECK(gma_system_suspend(&host_pci.dev) == expected);
        CHECK(!host_pci.state_saved && !sleep_model.pci_suspends);
        CHECK(sleep_model.pci_saves == (failure == 4 || failure == 6));
        CHECK(!owner.poulsback_sleeping && !owner.poulsback_sleep_gtt);
        CHECK(!owner.poulsback_sleep_entries && sleep_model.allocations == sleep_model.frees);
        /* Prepare stopped the polls; only complete restarts them. */
        CHECK(sleep_model.poll_disables == (failure != 5) && !sleep_model.poll_enables);
        CHECK(!sleep_model.sgx_off_calls && !sleep_model.downs && !sleep_model.irq_uninstalls);
        CHECK(!sleep_model.losses);
        if (failure != 5)
            CHECK(gma_display_get(&owner.dev) == -EBUSY);
        else
            CHECK(!sleep_model.poll_disables && !sleep_model.allocations);
        gma_system_complete(&host_pci.dev);
        CHECK(!sleep_model.module_refs && !sleep_model.device_refs);
        CHECK(sleep_model.poll_enables == sleep_model.poll_disables);
        CHECK(!gma_display_get(&owner.dev));
        gma_display_put(&owner.dev);
        release_owner();
    }
}

/* Impossible table reads and foreign mailbox ownership remain sealed. */
static void sleep_snapshot_and_asls_ownership(void)
{
    for (unsigned int msi = 0; msi < 2; msi++) {
        for (unsigned int persistent = 0; persistent < 2; persistent++) {
            if (msi)
                sleep_prepared_msi();
            else
                sleep_prepared();
            owner.gtt_map[6] = 0x12345001U;
            owner.gtt_map[8] = 0xfffff00fU;
            CHECK(!gma_system_prepare(&host_pci.dev));
            unsigned int before_reads = reads, before_writes = writes;
            snapshot_bad_read = true;
            snapshot_bad_persistent = persistent;
            CHECK(gma_system_suspend(&host_pci.dev) == -EIO);
            CHECK(snapshot_bad_reads == 1 && reads - before_reads == 8);
            CHECK(writes == before_writes && owner.poulsback_sleep_gtt);
            CHECK(owner.poulsback_sleep_entries == 7);
            CHECK(owner.poulsback_sleep_gtt[6] == 0x12345001U);
            CHECK(owner.poulsback_sleeping && sleep_model.losses == 1);
            CHECK(!sleep_model.saves && !sleep_model.pci_saves && !sleep_model.downs);
            CHECK(!sleep_model.irq_uninstalls && !sleep_model.sgx_off_calls);
            gma_system_complete(&host_pci.dev);
            CHECK(owner.poulsback_sleep_prepared && sleep_model.module_refs == 1);
            free(owner.poulsback_sleep_gtt); /* host-only cleanup after HOLD checks */
            owner.poulsback_sleep_gtt = NULL;
            release_owner();
        }
    }
    for (unsigned int which = 0; which < 5; which++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        if (which == 0)
            sleep_model.asls += PAGE_SIZE;
        else if (which == 1)
            sleep_model.asls++;
        else if (which == 2)
            sleep_model.asls = 0;
        else if (which == 3)
            sleep_model.asls = U32_MAX;
        else
            asls_read_error = true;
        CHECK(gma_system_suspend(&host_pci.dev) < 0);
        CHECK(owner.poulsback_sleeping && sleep_model.losses == 1);
        CHECK(!sleep_model.asls_writes && !sleep_model.irq_unseals);
        gma_system_complete(&host_pci.dev);
        CHECK(!sleep_model.lid_resumes && !sleep_model.asle_resumes);
        release_owner();
    }
}

/* A validation that refuses the cached BAR before any live read leaves the mapping unproven. With
 * MSI the function pin was off before, so the suspend may still cancel, unless a vblank timer fired
 * meanwhile: its disable needs the mapping, the unseal refuses and the seal stays. A pin that was
 * on cannot be opened again over its unmasked source, timer or not. */
static void sleep_unvalidated_timer(void)
{
    for (unsigned int msi = 0; msi < 2; msi++) {
        if (msi)
            sleep_prepared_msi();
        else
            sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        host_pci.length[PSB_MMIO_RESOURCE] = 0;
        sleep_model.vblank_disable_pending = msi;
        CHECK(gma_system_suspend(&host_pci.dev) == -ENODEV);
        CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error == -ENODEV);
        CHECK(sleep_model.irq_holds == 1 && !sleep_model.irq_unseals && sleep_model.losses == 1);
        CHECK(sleep_model.vblank_disable_pending == msi && !mmio_reads && !mmio_writes);
        gma_system_complete(&host_pci.dev);
        CHECK(owner.poulsback_sleep_prepared && sleep_model.module_refs == 1);
        release_owner();
    }

    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.asls = owner.opregion.asls + 1; /* BARs are validated first */
    CHECK(gma_system_suspend(&host_pci.dev) == -ENODEV);
    CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error);
    CHECK(!sleep_model.irq_unseals && sleep_model.irq_holds == 1);
    gma_system_complete(&host_pci.dev);
    CHECK(!sleep_model.lid_resumes && !sleep_model.asle_resumes);
    release_owner();
}

/* Readable wrong roots and a disabled SCH GTT are unknown hardware
 * states, and must never reopen admission or the IRQ. */
static void sleep_snapshot_unknown_holds(void)
{
    for (unsigned int failure = 0; failure < 2; failure++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        if (failure == 0)
            pgetbl += PAGE_SIZE;
        else
            pgetbl &= ~_PSB_PGETBL_ENABLED;
        CHECK(gma_system_suspend(&host_pci.dev) == -ENODEV);
        CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error);
        CHECK(sleep_model.irq_seals == 1 && !sleep_model.irq_unseals && sleep_model.irq_holds == 1);
        CHECK(!sleep_model.poll_enables && !sleep_model.irq_uninstalls &&
              !sleep_model.sgx_off_calls);
        CHECK(sleep_model.pci_pins == 1 && sleep_model.losses == 1 && !mmio_writes && !writes);
        CHECK(!owner.poulsback_sleep_gtt && !sleep_model.allocations && !sleep_model.frees);
        CHECK(!owner.poulsback_pm_i2c_owner && sleep_model.resumes == 1);
        unsigned int before_complete_reads = mmio_reads;
        gma_system_complete(&host_pci.dev);
        CHECK(mmio_reads == before_complete_reads && !mmio_writes && !writes);
        CHECK(owner.poulsback_sleep_prepared && owner.poulsback_sleeping);
        CHECK(sleep_model.module_refs == 1 && sleep_model.device_refs == 1);
        CHECK(gma_display_get(&owner.dev) == -EBUSY);
        free(owner.poulsback_sleep_gtt); /* host model cleanup after retention checks */
        owner.poulsback_sleep_gtt = NULL;
        release_owner();
    }
}

/* Unknown live access is sticky; static policy and allocation refusals above cancel. */
static void sleep_inaccessible_holds(void)
{
    for (unsigned int failure = 0; failure < 10; failure++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        sleep_model.expect_sealed = true;
        switch (failure) {
        case 0:
            config_read_error = 1;
            break;
        case 1:
            sleep_model.pmcsr = U16_MAX;
            break;
        case 2:
            sleep_model.pmcsr = PCI_D3hot;
            break;
        case 3:
            sleep_model.command &= ~PCI_COMMAND_MEMORY;
            break;
        case 4:
            pgetbl = U32_MAX;
            break;
        case 5:
            sleep_model.bar_config[PSB_MMIO_RESOURCE] += PSB_VDC_SIZE;
            break;
        case 6:
            sleep_model.bar_read_error = true;
            break;
        case 7:
            sleep_model.stolen_error = 1;
            break;
        case 8:
            sleep_model.stolen = U32_MAX;
            break;
        case 9:
            sleep_model.stolen += SZ_1M;
            break;
        }
        CHECK(gma_system_suspend(&host_pci.dev) < 0);
        CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error);
        CHECK(sleep_model.pci_pins == 1 && sleep_model.losses == 1);
        CHECK(!sleep_model.poll_enables && !sleep_model.sgx_off_calls && !sleep_model.downs);
        CHECK(sleep_model.irq_seals == (failure != 0) && !sleep_model.irq_unseals &&
              sleep_model.irq_holds == 1);
        CHECK(!owner.poulsback_sleep_gtt && !sleep_model.allocations);
        CHECK(!mmio_writes && !writes);
        CHECK(mmio_reads == (failure == 4));
        CHECK(gma_display_get(&owner.dev) == -EBUSY);
        gma_system_complete(&host_pci.dev);
        CHECK(owner.poulsback_sleep_prepared && owner.poulsback_sleeping);
        CHECK(sleep_model.module_refs == 1 && sleep_model.device_refs == 1);
        CHECK(gma_display_get(&owner.dev) == -EBUSY && !sleep_model.poll_enables);
        release_owner();
    }
}

static void sleep_held(void)
{
    u32 *saved = owner.poulsback_sleep_gtt;
    CHECK(saved && owner.poulsback_sleeping && owner.poulsback_sleep_prepared);
    CHECK(sleep_model.losses && sleep_model.lost && !sleep_model.frees);
    CHECK(sleep_model.module_refs == 1 && sleep_model.device_refs == 1);
    gma_system_complete(&host_pci.dev);
    gma_system_complete(&host_pci.dev);
    CHECK(owner.poulsback_sleep_gtt == saved && owner.poulsback_sleep_prepared);
    CHECK(gma_system_prepare(&host_pci.dev) == -EIO);
    CHECK(gma_display_get(&owner.dev) == -EBUSY && !owner.poulsback_display_users);
    CHECK(sleep_model.module_refs == 1 && sleep_model.device_refs == 1);
    CHECK(!sleep_model.frees && !sleep_model.poll_enables);
    unsigned int pci_calls = config_reads, power = power_calls, irqs = irq_calls;
    size_t table_writes = writes;
    CHECK(gma_system_resume(&host_pci.dev) == owner.poulsback_sleep_error);
    CHECK(config_reads == pci_calls && power_calls == power && irq_calls == irqs);
    CHECK(writes == table_writes && owner.poulsback_sleep_gtt == saved);
    CHECK(sleep_model.losses == 1 && sleep_model.pci_pins == 1 && sleep_model.resumes == 1);
    CHECK(!sleep_model.irq_requested && !sleep_model.irq_publishes && !sleep_model.vblank_ons);
    CHECK(!sleep_model.lid_resumes && !sleep_model.asle_resumes);
    /* End this RAM fixture, not the driver's retained-resource path. */
    free(saved);
    owner.poulsback_sleep_gtt = NULL;
    release_owner();
}

static void sleep_power_failures(void)
{
    /* The drain of either seal services an unowned SGX event that
     * records a source FAULT (the first's before the engine's and the video's
     * suspend, the second's after them): retained before the IRQ mask and any
     * platform power transition. */
    for (unsigned int seal = 1; seal <= 2; seal++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        sleep_model.fault_at_seal = seal;
        CHECK(gma_system_suspend(&host_pci.dev) == -EIO);
        CHECK(sleep_model.irq_seals == 2 && !sleep_model.irq_masked && !sleep_model.irq_uninstalls);
        CHECK(!sleep_model.sgx_off_calls && !sleep_model.downs && !sleep_model.pci_suspends);
        sleep_held();
    }

    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.sgx_off_error = -ETIMEDOUT;
    CHECK(gma_system_suspend(&host_pci.dev) == -ETIMEDOUT);
    CHECK(sleep_model.sgx_off_calls == 1 && !sleep_model.downs && !sleep_model.pci_suspends);
    sleep_held();

    for (unsigned int failure = 0; failure < 3; failure++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        if (failure == 2)
            sleep_model.pci_d3_ignored = true;
        else if (failure == 1)
            sleep_model.pci_suspend_error = -EIO;
        else
            sleep_model.down_error = -ETIMEDOUT;
        CHECK(gma_system_suspend(&host_pci.dev) == (failure ? -EIO : -ETIMEDOUT));
        CHECK(sleep_model.pci_suspends == (failure != 0) && sleep_model.resumes == 1);
        sleep_held();
    }
}

static void sleep_unrestored_complete(void)
{
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    gma_system_complete(&host_pci.dev);
    CHECK(owner.poulsback_sleep_error == -EIO);
    sleep_held();
}

static void sleep_restore_failures(void)
{
    enum {
        FAILED_D0,
        FAILED_POWER_UP,
        FAILED_CONFIG_READ,
        MOVED_APERTURE_RESOURCE,
        FAILED_ROOT_WRITE,
        MOVED_STOLEN,
        CORRUPT_PTE,
        FAILED_DISPLAY_RESTORE,
        FAILED_SGX_POWER,
        FAILED_IRQ_INSTALL,
        FAILED_ENGINE_RESUME,
        UNBOUND_SOURCE,
        FAILED_STOLEN_READ,
        MISSING_MEMORY_DECODE,
        MISSING_BUS_MASTER,
        MOVED_BAR,
        CHANGED_MSAC,
        CHANGED_GMS,
        MOVED_ASLS,
        FAILED_ASLS_WRITE,
        IGNORED_ASLS_WRITE,
        FAILED_IRQ_MASK,
        SLEEP_RESTORE_FAILURES
    };
    for (unsigned int failure = 0; failure < SLEEP_RESTORE_FAILURES; failure++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        CHECK(!gma_system_suspend(&host_pci.dev));
        pci_core_resume();
        int expected = -EIO;
        switch (failure) {
        case FAILED_D0:
            sleep_model.pmcsr = PCI_D3hot;
            break;
        case FAILED_POWER_UP:
            sleep_model.up_error = -EIO;
            break;
        case FAILED_CONFIG_READ:
            config_read_error = 1;
            break;
        case MOVED_APERTURE_RESOURCE:
            host_pci.length[PSB_GATT_RESOURCE] <<= 2;
            expected = -ENODEV;
            break;
        case FAILED_ROOT_WRITE:
            pgetbl += 0x100000U;
            expected = -ENODEV;
            break;
        case MOVED_STOLEN:
            sleep_model.stolen += SZ_1M;
            expected = -ENODEV;
            break;
        case CORRUPT_PTE:
            corrupt_sleep_read = true;
            break;
        case FAILED_DISPLAY_RESTORE:
            restore_error = -EIO;
            break;
        case FAILED_SGX_POWER:
            sleep_model.sgx_error = -EIO;
            break;
        case FAILED_IRQ_INSTALL:
            irq_error = -EIO;
            break;
        case FAILED_ENGINE_RESUME:
            sleep_model.resume_error = -EIO;
            break;
        case UNBOUND_SOURCE:
            sleep_model.unbound = true;
            break;
        case FAILED_STOLEN_READ:
            sleep_model.stolen_error = 1;
            break;
        case MISSING_MEMORY_DECODE:
            sleep_model.command &= ~PCI_COMMAND_MEMORY;
            break;
        case MISSING_BUS_MASTER:
            sleep_model.command &= ~PCI_COMMAND_MASTER;
            break;
        case MOVED_BAR:
            sleep_model.bar_config[PSB_MMIO_RESOURCE] += PSB_VDC_SIZE;
            expected = -ENODEV;
            break;
        case CHANGED_MSAC:
            sleep_model.msac = 2;
            expected = -ENODEV;
            break;
        case CHANGED_GMS:
            gmch = 0x20;
            expected = -ENODEV;
            break;
        case MOVED_ASLS:
            sleep_model.asls += PAGE_SIZE;
            expected = -ENODEV;
            break;
        case FAILED_ASLS_WRITE:
            sleep_model.asls = 0;
            config_write_error = 1;
            break;
        case IGNORED_ASLS_WRITE:
            sleep_model.asls = 0;
            sleep_model.asls_write_ignored = true;
            expected = -ENODEV;
            break;
        case FAILED_IRQ_MASK:
            sleep_model.irq_mask_error = -EIO;
            break;
        }
        unsigned int control_reads = mmio_reads, control_writes = mmio_writes;
        size_t table_writes = writes;
        int result = gma_system_resume(&host_pci.dev);
        if (result != expected)
            fprintf(stderr, "sleep restore failure %u: got %d, expected %d\n", failure, result,
                    expected);
        CHECK(result == expected);
        CHECK(sleep_model.resumes == 1);
        CHECK(restore_calls ==
              (failure >= FAILED_DISPLAY_RESTORE && failure <= FAILED_ENGINE_RESUME));
        CHECK(sleep_model.sgx_calls ==
              (failure >= FAILED_SGX_POWER && failure <= FAILED_ENGINE_RESUME));
        CHECK(irq_calls == (failure == FAILED_IRQ_INSTALL || failure == FAILED_ENGINE_RESUME));
        CHECK(sleep_model.irq_frees == (failure == FAILED_ENGINE_RESUME));
        if (failure < CORRUPT_PTE || failure > FAILED_ENGINE_RESUME)
            CHECK(writes == table_writes);
        if (failure < CORRUPT_PTE || failure > FAILED_ENGINE_RESUME)
            CHECK(mmio_reads == control_reads + (failure == FAILED_ROOT_WRITE) &&
                  mmio_writes == control_writes);
        sleep_held();
    }
}

/* Checked per-function INTx isolation; hardware/peer are modelled. */
static void sleep_intx_cases(void)
{
    for (unsigned int failure = 0; failure < 2; failure++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        if (failure == 0)
            sleep_model.intx_fail_read = 1;
        if (failure == 1)
            config_write_error = 1;
        CHECK(gma_system_suspend(&host_pci.dev) == -EIO);
        CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error);
        CHECK(sleep_model.irq_holds == 1 && !sleep_model.irq_seals);
        CHECK(!mmio_reads && !mmio_writes && !writes && !sleep_model.poll_enables);
        CHECK(sleep_model.device_refs == 1 && sleep_model.module_refs == 1);
        gma_system_complete(&host_pci.dev);
        release_owner();
    }
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.intx_ignore_write = true;
    CHECK(gma_system_suspend(&host_pci.dev) == -EOPNOTSUPP);
    CHECK(!owner.poulsback_sleeping && !owner.poulsback_sleep_error);
    CHECK(!sleep_model.irq_holds && !sleep_model.irq_seals && !sleep_model.poll_enables);
    CHECK(!mmio_reads && !mmio_writes);
    gma_system_complete(&host_pci.dev);
    CHECK(sleep_model.poll_enables == 1);
    release_owner();
    /* SCH BAR0 is enough to recover a static layout refusal safely. */
    for (unsigned int invalid = 0; invalid < 1; invalid++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        if (!invalid)
            sleep_model.msac = 0;
        else
            sleep_model.stolen += SZ_1M;
        CHECK(gma_system_suspend(&host_pci.dev) == -ENODEV);
        CHECK(!owner.poulsback_sleeping && !owner.poulsback_sleep_error);
        CHECK(sleep_model.irq_cancel_publishes == 1 && !sleep_model.poll_enables);
        CHECK(!(sleep_model.command & PCI_COMMAND_INTX_DISABLE));
        gma_system_complete(&host_pci.dev);
        CHECK(sleep_model.poll_enables == 1);
        release_owner();
    }
    for (unsigned int original = 0; original < 2; original++) {
        sleep_prepared();
        if (original)
            sleep_model.command |= PCI_COMMAND_INTX_DISABLE;
        CHECK(!gma_system_prepare(&host_pci.dev));
        sleep_model.allocation_error = true;
        CHECK(gma_system_suspend(&host_pci.dev) == -ENOMEM);
        CHECK(!!(sleep_model.command & PCI_COMMAND_INTX_DISABLE) == !!original);
        CHECK(!owner.poulsback_sleeping && !owner.poulsback_intx_inhibited);
        gma_system_complete(&host_pci.dev);
        release_owner();
    }
    /* Cannot safely re-enable a route when config access fails on cancel. */
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.allocation_error = sleep_model.intx_fail_after_unseal = true;
    CHECK(gma_system_suspend(&host_pci.dev) == -EIO);
    CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error && sleep_model.irq_holds);
    CHECK(!sleep_model.poll_enables && owner.poulsback_intx_inhibited);
    CHECK(!(sleep_model.command & PCI_COMMAND_INTX_DISABLE) && sleep_model.irq_masked);
    gma_system_complete(&host_pci.dev);
    release_owner();
    /* Firmware must not reopen INTx before the handler exists. */
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    pci_core_resume();
    sleep_model.command &= ~PCI_COMMAND_INTX_DISABLE;
    unsigned int before_reads = mmio_reads, before_writes = mmio_writes;
    CHECK(gma_system_resume(&host_pci.dev) == -EIO);
    CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error);
    CHECK(mmio_reads == before_reads && mmio_writes == before_writes);
    gma_system_complete(&host_pci.dev);
    release_owner();
    /* An error reopening before publication keeps the route masked and retains owners. */
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    pci_core_resume();
    sleep_model.intx_fail_after_install = true;
    CHECK(gma_system_resume(&host_pci.dev) == -EIO);
    CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error);
    CHECK(!sleep_model.irq_publishes && sleep_model.irq_masked && sleep_model.irq_holds == 1);
    CHECK(!sleep_model.poll_enables && owner.poulsback_intx_inhibited);
    CHECK(!(sleep_model.command & PCI_COMMAND_INTX_DISABLE) && sleep_model.irq_masked);
    gma_system_complete(&host_pci.dev);
    release_owner();
    /* A video reload that fails after the engine was programmed: the engine is
     * left off with the error before the handler goes, so no job of
     * its schedulers' unpark reaches the SGX. */
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    pci_core_resume();
    sleep_model.video_resume_error = -EIO;
    CHECK(gma_system_resume(&host_pci.dev) == -EIO);
    CHECK(sleep_model.engine_restored && sleep_model.irq_frees == 1);
    CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error == -EIO);
    CHECK(sleep_model.resumes == 2 && sleep_model.engine_wedged);
    gma_system_complete(&host_pci.dev);
    release_owner();
    /* A pre-disabled pin remains disabled after a full save/resume. */
    sleep_prepared();
    sleep_model.command |= PCI_COMMAND_INTX_DISABLE;
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    pci_core_resume();
    CHECK(!gma_system_resume(&host_pci.dev));
    CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
    gma_system_complete(&host_pci.dev);
    release_owner();
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    CHECK(sleep_model.saved_command & PCI_COMMAND_INTX_DISABLE);
    /* The PCI core restores the saved disabled command, even after a reset. */
    sleep_model.command &= ~PCI_COMMAND_INTX_DISABLE;
    pci_core_resume();
    CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
    CHECK(!gma_system_resume(&host_pci.dev));
    CHECK(!(sleep_model.command & PCI_COMMAND_INTX_DISABLE));
    CHECK(sleep_model.irq_publishes == 1 && !owner.poulsback_sleeping);
    gma_system_complete(&host_pci.dev);
    release_owner();
}

static void sleep_publish_failures(void)
{
    for (unsigned int resume = 0; resume < 2; resume++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        if (resume) {
            CHECK(!gma_system_suspend(&host_pci.dev));
            pci_core_resume();
        } else {
            sleep_model.allocation_error = true;
        }
        sleep_model.irq_publish_error = -EIO;
        CHECK((resume ? gma_system_resume(&host_pci.dev) : gma_system_suspend(&host_pci.dev)) ==
              -EIO);
        CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error == -EIO);
        CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
        CHECK(owner.poulsback_intx_inhibited && sleep_model.irq_holds == 1);
        CHECK(!sleep_model.irq_publishes && !sleep_model.irq_cancel_publishes);
        CHECK(!sleep_model.vblank_ons && !sleep_model.poll_enables && sleep_model.losses == 1);
        gma_system_complete(&host_pci.dev);
        free(owner.poulsback_sleep_gtt);
        owner.poulsback_sleep_gtt = NULL;
        release_owner();
    }
}

static void sleep_legacy_intx(void)
{
    for (unsigned int unsupported = 0; unsupported < 2; unsupported++) {
        sleep_prepared();
        CHECK(!gma_system_prepare(&host_pci.dev));
        sleep_model.intx_ignore_write = unsupported;
        if (unsupported) {
            CHECK(gma_system_suspend(&host_pci.dev) == -EOPNOTSUPP);
            CHECK(!owner.poulsback_sleeping && !sleep_model.losses);
            CHECK(!sleep_model.irq_seals && !sleep_model.poll_enables);
        } else {
            CHECK(!gma_system_suspend(&host_pci.dev));
            CHECK(sleep_model.saved_command & PCI_COMMAND_INTX_DISABLE);
            pci_core_resume();
            CHECK(!gma_system_resume(&host_pci.dev));
            CHECK(!(sleep_model.command & PCI_COMMAND_INTX_DISABLE));
            CHECK(sleep_model.irq_publishes == 1 && !owner.poulsback_sleeping);
        }
        gma_system_complete(&host_pci.dev);
        CHECK(sleep_model.poll_enables == 1);
        release_owner();
    }
}

/* PCI saves a disabled pin, and MSI teardown may reopen it on each failure. */
static void sleep_msi_isolation(void)
{
    for (unsigned int failure = 0; failure < 2; failure++) {
        sleep_prepared_msi();
        sleep_model.peer_pending = true;
        CHECK(!gma_system_prepare(&host_pci.dev));
        CHECK(!gma_system_suspend(&host_pci.dev));
        CHECK(sleep_model.saved_command & PCI_COMMAND_INTX_DISABLE);
        CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
        /* Firmware can leave a source pending while a NIC shares the line;
         * PCI restore retains the disabled function pin before first MMIO. */
        sleep_model.command &= ~PCI_COMMAND_INTX_DISABLE;
        pci_core_resume();
        CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
        if (failure)
            sleep_model.resume_error = -EIO;
        else
            irq_error = -EIO;
        CHECK(gma_system_resume(&host_pci.dev) == -EIO);
        CHECK(owner.poulsback_sleeping && sleep_model.losses == 1);
        CHECK(sleep_model.command & PCI_COMMAND_INTX_DISABLE);
        CHECK(!sleep_model.irq_publishes && !sleep_model.vblank_ons && !sleep_model.poll_enables);
        gma_system_complete(&host_pci.dev);
        free(owner.poulsback_sleep_gtt);
        owner.poulsback_sleep_gtt = NULL;
        release_owner();
    }
    /* A changed but unverified pin after MSI withdrawal is sticky HOLD. */
    sleep_prepared_msi();
    sleep_model.intx_ignore_write = true;
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(gma_system_suspend(&host_pci.dev) == -EIO);
    CHECK(owner.poulsback_sleeping && sleep_model.losses == 1);
    CHECK(!(sleep_model.command & PCI_COMMAND_INTX_DISABLE));
    CHECK(sleep_model.irq_masked && !sleep_model.downs && !sleep_model.poll_enables);
    gma_system_complete(&host_pci.dev);
    free(owner.poulsback_sleep_gtt);
    owner.poulsback_sleep_gtt = NULL;
    release_owner();

    /* Cleanup preserves the primary resume error when re-isolation fails. */
    sleep_prepared_msi();
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    pci_core_resume();
    sleep_model.intx_ignore_write = true;
    irq_error = -ETIMEDOUT;
    CHECK(gma_system_resume(&host_pci.dev) == -ETIMEDOUT);
    CHECK(owner.poulsback_sleep_error == -ETIMEDOUT);
    CHECK(owner.poulsback_sleeping && sleep_model.losses == 1);
    CHECK(!(sleep_model.command & PCI_COMMAND_INTX_DISABLE));
    CHECK(sleep_model.irq_masked && !sleep_model.poll_enables);
    gma_system_complete(&host_pci.dev);
    free(owner.poulsback_sleep_gtt);
    owner.poulsback_sleep_gtt = NULL;
    release_owner();

    /* A quirk that leaves the MSI pin enabled and refuses a disable is a
     * reversible system-sleep refusal, without changing the awake route. */
    sleep_prepared_msi();
    sleep_model.command &= ~PCI_COMMAND_INTX_DISABLE;
    sleep_model.intx_ignore_write = true;
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(gma_system_suspend(&host_pci.dev) == -EOPNOTSUPP);
    CHECK(!sleep_model.irq_seals && !sleep_model.losses && !owner.poulsback_sleeping);
    gma_system_complete(&host_pci.dev);
    release_owner();
}

static void sleep_publish_isolation_error(void)
{
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.allocation_error = true;
    sleep_model.irq_publish_error = -EIO;
    sleep_model.intx_fail_on_publish = true;
    CHECK(gma_system_suspend(&host_pci.dev) == -EIO);
    CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error == -EIO);
    CHECK(!(sleep_model.command & PCI_COMMAND_INTX_DISABLE)); /* isolation unverified */
    CHECK(!sleep_model.poll_enables && sleep_model.losses == 1);
    gma_system_complete(&host_pci.dev);
    release_owner();
}

static void sleep_success(unsigned int aperture_mb)
{
    const struct dev_pm_ops *pm = psb_pci_driver.driver.pm;
    (void)psb_pm_ops;
    CHECK(psb_pci_driver.remove == psb_pci_remove && psb_pci_driver.shutdown == psb_pci_shutdown);
    CHECK(pm && pm->prepare == gma_system_prepare && pm->complete == gma_system_complete &&
          pm->suspend == gma_system_suspend && pm->resume == gma_system_resume &&
          pm->freeze == gma_system_freeze && pm->thaw == gma_system_resume &&
          pm->poweroff == gma_system_poweroff && pm->restore == gma_system_restore &&
          !pm->runtime_suspend && !pm->runtime_resume);
    sleep_prepared_for(aperture_mb);
    owner.gtt_map[8] = 0xfffff00fU; /* Highest representable page and legal flags. */
    CHECK(!pm->resume(&host_pci.dev));
    CHECK(!pm->prepare(&host_pci.dev));
    CHECK(!pm->suspend(&host_pci.dev));
    CHECK(owner.poulsback_sleep_entries == owner.gtt.gatt_pages);
    CHECK(!memcmp(owner.gtt_map, owner.poulsback_sleep_gtt,
                  (size_t)owner.gtt.gatt_pages * sizeof(u32)));
    u16 boot_gmch_ctrl = owner.gmch_ctrl;
    u32 boot_pge_ctl = owner.pge_ctl;
    pci_core_resume();
    memset(owner.gtt_map, 0, (size_t)owner.gtt.gatt_pages * sizeof(u32));
    pgetbl = 0; /* Reset root can be restored. */
    sleep_model.asls = 0;
    CHECK(!pm->resume(&host_pci.dev));
    CHECK(owner.gmch_ctrl == boot_gmch_ctrl && owner.pge_ctl == boot_pge_ctl);
    CHECK(sleep_model.asls == owner.opregion.asls && sleep_model.asls_writes == 1);
    CHECK(config_writes == 2 && !(sleep_model.command & PCI_COMMAND_INTX_DISABLE) &&
          mmio_writes == 1);
    for (u32 i = 0; i < owner.gtt.gatt_pages; i++)
        CHECK(owner.gtt_map[i] == (i == 8 ? 0xfffff00fU : ((i << PAGE_SHIFT) | 1U)));
    CHECK(restore_calls == 1 && irq_calls == 1 && sleep_model.resumes == 1);
    CHECK(!owner.poulsback_sleeping && !owner.poulsback_sleep_gtt &&
          !owner.poulsback_sleep_entries);
    CHECK(sleep_model.allocations == sleep_model.frees && !sleep_model.poll_enables);
    CHECK(gma_display_get(&owner.dev) == -EBUSY);
    pm->complete(&host_pci.dev);
    CHECK(sleep_model.poll_disables == 1 && sleep_model.poll_enables == 1);
    CHECK(!sleep_model.module_refs && !sleep_model.device_refs && !sleep_model.losses);
    CHECK(!gma_display_get(&owner.dev));
    gma_display_put(&owner.dev);
    release_owner();
}

/* The Q550/C (HW-GMA600-001): 1 MiB MMIO, 256 MiB aperture, 256 KiB table. */
static void sleep_prepared_q550(void)
{
    sleep_prepared_for(256);
    sleep_model.oaktrail = true;
    owner.ops = &oaktrail_ops;
    host_pci.length[PSB_MMIO_RESOURCE] = 0x100000U;
}

/* A config write that did not do what sleep asked for holds the device: a
 * PCI_COMMAND that reads back changed, a pin's own disable that is gone when
 * INTx is to be given back, and a graphics control write that failed. */
static void sleep_lost_config_writes(void)
{
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.command |= 0x100; /* SERR# enable */
    sleep_model.command_write_drops = 0x100;
    CHECK(gma_system_suspend(&host_pci.dev) == -EIO);
    CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error == -EIO);
    CHECK(sleep_model.irq_holds == 1 && !owner.poulsback_intx_inhibited);
    gma_system_complete(&host_pci.dev);
    release_owner();

    sleep_prepared();
    sleep_model.command |= PCI_COMMAND_INTX_DISABLE;
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    pci_core_resume();
    sleep_model.intx_lose_after_install = true;
    CHECK(gma_system_resume(&host_pci.dev) == -EIO);
    CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error == -EIO);
    CHECK(!sleep_model.irq_publishes && sleep_model.irq_masked && owner.poulsback_intx_inhibited);
    gma_system_complete(&host_pci.dev);
    release_owner();

    sleep_prepared_q550();
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    pci_core_resume();
    sleep_model.gmch_write_error = true;
    CHECK(gma_system_resume(&host_pci.dev) == -EIO);
    CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error == -EIO);
    CHECK(!restore_calls && !irq_calls);
    gma_system_complete(&host_pci.dev);
    release_owner();
}

/* S3 while /dev/snapshot is open for writing: the flag is up, the kernel comes
 * back, and a display user refuses as ever. */
static void quiesce_not_for_suspend(void)
{
    sleep_prepared();
    memset(&quiesce, 0, sizeof(quiesce));
    gma_pm_notifier.notifier_call(&gma_pm_notifier, PM_RESTORE_PREPARE, NULL);
    CHECK(!gma_display_get(&owner.dev));
    CHECK(gma_system_prepare(&host_pci.dev) == -EBUSY && !quiesce.offs);
    gma_pm_notifier.notifier_call(&gma_pm_notifier, PM_POST_RESTORE, NULL);
    gma_display_put(&owner.dev);
    release_owner();

    /* Nor does it change what Oak Trail's save says of a lit pipe B. */
    sleep_prepared_q550();
    gma_pm_notifier.notifier_call(&gma_pm_notifier, PM_RESTORE_PREPARE, NULL);
    sleep_model.save_error = -EOPNOTSUPP;
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(gma_system_suspend(&host_pci.dev) == -EOPNOTSUPP);
    /* The refusal names its reason, as every other one. */
    CHECK(sleep_model.uevents == 1 && !strcmp(sleep_model.uevent, "POULSBACK_SLEEP=hdmi"));
    gma_system_complete(&host_pci.dev);
    gma_pm_notifier.notifier_call(&gma_pm_notifier, PM_POST_RESTORE, NULL);
    release_owner();
}

/* The kernel that loads an image (PM_RESTORE_PREPARE): a splash or console on the
 * display does not refuse the jump, and comes back if the jump fails. */
static void quiesce_cycles(void)
{
    enum {
        NOT_LOADING, /* no notifier call: the user refuses */
        LOADING,
        OFF_FAILS,
        USERS_STAY,
        ENGINE_HELD,
        ISLAND_UNKNOWN,
        ON_FAILS,
        STOP_FAILS,
        QUIESCE_CASES
    };
    for (unsigned int n = 0; n < 2 * QUIESCE_CASES; n++) {
        const unsigned int c = n / 2;
        const bool oaktrail = n & 1;
        const bool refused = c == NOT_LOADING || c == ENGINE_HELD || c == ISLAND_UNKNOWN;
        const bool off = c != NOT_LOADING && c != OFF_FAILS;

        if (oaktrail)
            sleep_prepared_q550();
        else
            sleep_prepared();
        memset(&quiesce, 0, sizeof(quiesce));
        kept_crtc = (struct drm_crtc_state){.enable = true};
        pm_suspend_target_state = PM_SUSPEND_ON;
        CHECK(gma_pm_notifier.notifier_call(&gma_pm_notifier, PM_HIBERNATION_PREPARE, NULL) ==
                  NOTIFY_DONE &&
              !gma_restoring);
        if (c != NOT_LOADING)
            gma_pm_notifier.notifier_call(&gma_pm_notifier, PM_RESTORE_PREPARE, NULL);
        CHECK(gma_restoring == (c != NOT_LOADING));
        CHECK(!gma_display_get(&owner.dev));
        quiesce.off_error = c == OFF_FAILS ? -ENOMEM : 0;
        quiesce.on_error = c == ON_FAILS ? -EIO : 0;
        quiesce.users_stay = c == USERS_STAY;
        sleep_model.prepare_error = c == ENGINE_HELD ? -ETIMEDOUT : 0;
        owner.poulsback_display_island_unknown = c == ISLAND_UNKNOWN;
        CHECK(gma_system_prepare(&host_pci.dev) == (c == ENGINE_HELD ? -ETIMEDOUT
                                                    : refused        ? -EBUSY
                                                                     : 0));
        CHECK(quiesce.offs == (c != NOT_LOADING) &&
              !!owner.poulsback_quiesced == (off && !refused));
        /* The bounded wait still runs for a user that stays. */
        CHECK(park.expiry_logs == (c == NOT_LOADING || c == OFF_FAILS || c == USERS_STAY));
        if (!refused) {
            /* The loading kernel's freeze stops what is still lit after the
             * save, where Poulsbo's failure does not refuse. */
            sleep_model.blank_error = c == STOP_FAILS ? -EIO : 0;
            CHECK(!quiesce.ons && !gma_system_freeze(&host_pci.dev));
            CHECK(sleep_model.blanks == !oaktrail);
            CHECK(sleep_model.downs == 1);
            sleep_model.blank_error = 0;
            CHECK(!gma_system_resume(&host_pci.dev) && !quiesce.ons);
            host_pci.state_saved = false;
        }
        gma_system_complete(&host_pci.dev);
        CHECK(quiesce.ons == off && quiesce.puts == off && !owner.poulsback_quiesced);
        CHECK(!owner.poulsback_sleep_prepared && !owner.poulsback_sleep_error);
        CHECK(!sleep_model.module_refs && !sleep_model.device_refs);
        gma_pm_notifier.notifier_call(&gma_pm_notifier, PM_POST_RESTORE, NULL);
        CHECK(!gma_restoring);
        owner.poulsback_display_island_unknown = false;
        if (!off || quiesce.users_stay)
            gma_display_put(&owner.dev);
        release_owner();
    }
}

/* A cold boot between the freeze and the restore: the firmware's, or another
 * kernel's, table, OpRegion pointer and command word; the PCI core restores the
 * configuration saved at the freeze, whose function never left D0. */
static void cold_boot(void)
{
    CHECK(host_pci.state_saved && sleep_model.pmcsr == PCI_D0 && !sleep_model.pci_suspends);
    memset(owner.gtt_map, 0xa5, (size_t)owner.gtt.gatt_pages * sizeof(u32));
    sleep_model.command = sleep_model.saved_command;
    host_pci.state_saved = false;
    sleep_model.asls = 0;
}

static void hibernate_finish(bool image)
{
    /* A failed power-off's restore kept stolen memory: no console clear. */
    bool cleared = image && !sleep_model.stolen_kept;
    CHECK(sleep_model.cache_flushes == image && sleep_model.console_clears == cleared &&
          sleep_model.mailbox_restores == image);
    sleep_model.stolen_kept = false;
    CHECK(owner.poulsback_restored == image && !sleep_model.level_restores);
    CHECK(restore_calls == 1 && irq_calls == 1 && sleep_model.resumes == 1);
    CHECK(sleep_model.blanks == 1 && !sleep_model.pci_suspends);
    CHECK(!owner.poulsback_sleeping && !owner.poulsback_sleep_error && !sleep_model.losses);
    CHECK(!(sleep_model.command & PCI_COMMAND_INTX_DISABLE));
    for (u32 i = 0; i < owner.gtt.gatt_pages; i++)
        CHECK(owner.gtt_map[i] == ((i << PAGE_SHIFT) | 1U));
    gma_system_complete(&host_pci.dev);
    CHECK(sleep_model.level_restores == image && !owner.poulsback_restored);
    CHECK(!sleep_model.module_refs && !sleep_model.device_refs);
    release_owner();
}

/* Every hibernation callback's prepare runs with no suspend target. */
static void hibernate_prepared(bool oaktrail)
{
    if (oaktrail)
        sleep_prepared_q550();
    else
        sleep_prepared();
    pm_suspend_target_state = PM_SUSPEND_ON;
    CHECK(!gma_system_prepare(&host_pci.dev) && !sleep_model.uevents);
}

/* Hibernation's transitions over the same bodies as S3: the function stays in
 * D0 and only a return from an image flushes, refills and announces. */
static void hibernate_cycles(void)
{
    struct drm_framebuffer *const image = (struct drm_framebuffer *)&scratch;

    for (unsigned int oaktrail = 0; oaktrail < 2; oaktrail++) {
        struct drm_plane_state shown = {0};
        struct drm_plane cursor = {.state = &shown};
        struct drm_crtc_state off = {0};
        struct gma_crtc crtc = {
            .base = {.dev = &owner.dev, .cursor = &cursor, .state = &off},
            .programmed = true,
        };

        /* The freeze is undone in the kernel that made the image, also when
         * the cycle was given up before the PCI core's noirq phase. */
        hibernate_prepared(oaktrail);
        CHECK(!gma_system_freeze(&host_pci.dev));
        CHECK(sleep_model.pmcsr == PCI_D0 && host_pci.state_saved && sleep_model.downs == 1);
        CHECK(!gma_system_resume(&host_pci.dev));
        host_pci.state_saved = false;
        hibernate_finish(false);

        /* The image's return after a cold boot, with no cursor, then one. */
        for (unsigned int cursors = 0; cursors < 2; cursors++) {
            hibernate_prepared(oaktrail);
            shown.fb = cursors ? image : NULL;
            crtc.programmed = true;
            owner.dev.mode_config.crtc_list = &crtc.base;
            CHECK(!gma_system_freeze(&host_pci.dev));
            cold_boot();
            flush_after = config_reads + config_writes + mmio_reads + mmio_writes;
            CHECK(!gma_system_restore(&host_pci.dev));
            CHECK(sleep_model.cursor_loads == cursors && sleep_model.cursor_loaded == shown.fb);
            CHECK(!crtc.programmed && sleep_model.asls == owner.opregion.asls);
            owner.dev.mode_config.crtc_list = NULL;
            hibernate_finish(true);
        }

        /* A CPU already offline (SMT off): Oak Trail's freeze keeps the graphics
         * island on and hands it to the hold, Poulsbo has none to keep. */
        cpus_online = 1;
        island_kept = oaktrail;
        island_handovers = qos_adds = 0;
        hibernate_prepared(oaktrail);
        CHECK(!gma_system_freeze(&host_pci.dev));
        CHECK(sleep_model.sgx_off_calls == 1 && sleep_model.downs == 1 &&
              island_handovers == oaktrail && !qos_adds);
        CHECK(!gma_system_resume(&host_pci.dev));
        host_pci.state_saved = false;
        hibernate_finish(false);
        cpus_online = 2;
        island_kept = false;

        /* The power-off that failed: .restore in the kernel that went to sleep,
         * stolen memory never lost, so the console keeps its text. */
        hibernate_prepared(oaktrail);
        CHECK(!psb_pci_driver.driver.pm->poweroff(&host_pci.dev));
        host_pci.state_saved = false;
        flush_after = config_reads + config_writes + mmio_reads + mmio_writes;
        CHECK(!gma_system_restore(&host_pci.dev));
        CHECK(!sleep_model.console_clears && !owner.poulsback_poweroff_entered);
        sleep_model.stolen_kept = true;
        hibernate_finish(true);
    }

    /* A pipe that cannot be stopped holds before anything is refilled. */
    hibernate_prepared(false);
    CHECK(!gma_system_freeze(&host_pci.dev));
    cold_boot();
    sleep_model.blank_error = -EIO;
    flush_after = config_reads + config_writes + mmio_reads + mmio_writes;
    CHECK(gma_system_restore(&host_pci.dev) == -EIO);
    CHECK(sleep_model.cache_flushes == 1 && !sleep_model.console_clears && !restore_calls);
    CHECK(!sleep_model.mailbox_restores && !owner.poulsback_restored && sleep_model.losses == 1);
    gma_system_complete(&host_pci.dev);
    CHECK(!sleep_model.level_restores);
    release_owner();
}

/* An admitted Q550 cycle: no SCH MSAC read, ports checked before S3 and after,
 * firmware scanout blanked before the table root is rewritten, whose enable
 * bit reads 0 (HW-GMA600-008). Graphics control is written with its enable;
 * on the Q550 that bit reads back 0 (ro), which must still resume. */
static void sleep_q550_success(void)
{
    /* The third cycle has a CPU offline before it (SMT off): the graphics
     * island is cut as always, and the CPUs stay out of deep idle from the
     * cut until complete. */
    for (unsigned int cycle = 0; cycle < 3; cycle++) {
        unsigned int ro = cycle == 1;

        cpus_online = cycle == 2 ? 1 : 2;
        island_kept = false;
        island_handovers = qos_adds = qos_removes = 0;
        sleep_prepared_q550();
        CHECK(!gma_system_prepare(&host_pci.dev));
        /* The Q550 reads graphics control as 0x0030 before and after S3. */
        if (ro)
            gmch &= (u16)~_PSB_GMCH_ENABLED;
        CHECK(!gma_system_suspend(&host_pci.dev));
        CHECK(sleep_model.port_checks == 1 && !sleep_model.port_resumes && !sleep_model.msac_reads);
        CHECK(!sleep_model.blanks && sleep_model.downs == 1);
        CHECK(sleep_model.sgx_off_calls == 1 && !island_handovers && qos_adds == (cycle == 2) &&
              !qos_removes);
        CHECK(owner.poulsback_sleep_entries == owner.gtt.gatt_pages);
        u16 saved = owner.poulsback_sleep_gmch;
        CHECK(saved == gmch && !(saved & _PSB_GMCH_ENABLED) == (ro == 1));
        pci_core_resume();
        memset(owner.gtt_map, 0, (size_t)owner.gtt.gatt_pages * sizeof(u32));
        pgetbl = 0;
        sleep_model.root_enable_ignored = true;
        sleep_model.sch_ro_gmch = ro;
        CHECK(!gma_system_resume(&host_pci.dev));
        CHECK(sleep_model.port_checks == 2 && sleep_model.port_resumes == 1);
        CHECK(sleep_model.blanks == 1 && !sleep_model.msac_reads && !sleep_model.bsm_writes);
        CHECK((pgetbl & PAGE_MASK) == owner.gtt.gtt_phys_start);
        CHECK(gmch == saved && !(gmch & _PSB_GMCH_ENABLED) == (ro == 1));
        CHECK(!owner.poulsback_sleep_gmch);
        for (u32 i = 0; i < owner.gtt.gatt_pages; i++)
            CHECK(owner.gtt_map[i] == ((i << PAGE_SHIFT) | 1U));
        CHECK(restore_calls == 1 && irq_calls == 1 && !sleep_model.losses);
        gma_system_complete(&host_pci.dev);
        CHECK(!sleep_model.module_refs && !sleep_model.device_refs);
        CHECK(qos_removes == qos_adds && !poulsback_sleep_qos.active);
        release_owner();
    }
    cpus_online = 2;
    island_kept = false;
}

/* A video island on before S3 refuses and cancels without a power step; an
 * unreadable port, an unreadable display register or a failed resume step is
 * unknown and holds. */
static void sleep_q550_failures(void)
{
    for (unsigned int failure = 0; failure < 5; failure++) {
        sleep_prepared_q550();
        CHECK(!gma_system_prepare(&host_pci.dev));
        if (failure == 0 || failure == 1)
            sleep_model.ports_error = failure ? -EIO : -EBUSY;
        if (failure == 2)
            sleep_model.save_error = -EIO;
        if (failure < 3) {
            CHECK(gma_system_suspend(&host_pci.dev) == (failure ? -EIO : -EBUSY));
            CHECK(!sleep_model.sgx_off_calls && !sleep_model.downs && !sleep_model.pci_suspends);
            if (!failure) {
                CHECK(!sleep_model.losses && !owner.poulsback_sleeping &&
                      !owner.poulsback_sleep_gtt);
                gma_system_complete(&host_pci.dev);
                CHECK(!sleep_model.module_refs && !sleep_model.device_refs);
                release_owner();
            } else {
                CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error == -EIO);
                CHECK(sleep_model.losses == 1 && sleep_model.pci_pins == 1);
                gma_system_complete(&host_pci.dev);
                CHECK(sleep_model.module_refs == 1 && sleep_model.device_refs == 1);
                if (owner.poulsback_sleep_gtt) {
                    kvfree(owner.poulsback_sleep_gtt);
                    owner.poulsback_sleep_gtt = NULL;
                }
                release_owner();
            }
            continue;
        }
        /* The last one with a CPU offline: the HOLD keeps the CPUs out of
         * deep idle past complete. */
        cpus_online = failure == 4 ? 1 : 2;
        qos_adds = qos_removes = 0;
        CHECK(!gma_system_suspend(&host_pci.dev));
        pci_core_resume();
        if (failure == 3)
            sleep_model.ports_error = -EIO;
        else
            sleep_model.blank_error = -ETIMEDOUT;
        CHECK(gma_system_resume(&host_pci.dev) == (failure == 3 ? -EIO : -ETIMEDOUT));
        CHECK(!restore_calls && sleep_model.blanks == (failure == 4) && sleep_model.losses == 1);
        sleep_held();
        CHECK(qos_adds == (failure == 4) && !qos_removes &&
              poulsback_sleep_qos.active == (failure == 4));
        poulsback_sleep_qos.active = false;
        cpus_online = 2;
    }
}

/* Cedarview: no BAR for the aperture or its page table, which has room for more entries than the
 * aperture has pages, and an enable bit that reads 0. */
static void sleep_prepared_cdv(void)
{
    sleep_prepared_for(0);
    CHECK(owner.gtt.gtt_pages == 64 && owner.gtt.gatt_pages == 32768 && capacity == 65536);
    owner.ops = &cdv_ops;
    owner.cdv_sleep = true;
    host_pci.length[PSB_MMIO_RESOURCE] = SZ_1M;
    pgetbl &= PAGE_MASK;
    sleep_model.root_enable_ignored = true;
    memset(&quiesce, 0, sizeof(quiesce));
    kept_crtc = (struct drm_crtc_state){.enable = true};
    probes = 0;
}

/* A picture on the overlay refuses the sleep with the pipes lit and nothing taken. One that just
 * went off does not, nor one on a chip that keeps its pipes, nor one before a hibernation image. */
static void sleep_overlay(void)
{
    sleep_prepared_cdv();
    overlay.retained = true;
    CHECK(gma_system_prepare(&host_pci.dev) == -EBUSY && overlay.sleeps == 201);
    CHECK(!quiesce.offs && !quiesce.ons && !owner.poulsback_quiesced && !probes);
    CHECK(!owner.poulsback_sleep_prepared && !sleep_model.prepares && !sleep_model.uevents);
    CHECK(!sleep_model.poll_disables && !sleep_model.lid_pauses && !park.sleeps);
    CHECK(!sleep_model.module_refs && !sleep_model.device_refs && !sleep_model.allocations);
    gma_system_complete(&host_pci.dev);
    CHECK(!quiesce.ons && !sleep_model.poll_enables && !gma_display_get(&owner.dev));
    gma_display_put(&owner.dev);
    /* The next attempt, the picture gone. */
    overlay.leave_after = 3;
    overlay.sleeps = 0;
    CHECK(!gma_system_prepare(&host_pci.dev) && overlay.sleeps == 3 && quiesce.offs == 1);
    gma_system_complete(&host_pci.dev);
    CHECK(quiesce.ons == 1);
    release_owner();

    sleep_prepared();
    memset(&quiesce, 0, sizeof(quiesce));
    overlay.retained = true;
    CHECK(!gma_system_prepare(&host_pci.dev) && !overlay.sleeps && !quiesce.offs);
    gma_system_complete(&host_pci.dev);
    release_owner();

    sleep_prepared_cdv();
    overlay.retained = true;
    pm_suspend_target_state = PM_SUSPEND_ON;
    gma_pm_notifier.notifier_call(&gma_pm_notifier, PM_RESTORE_PREPARE, NULL);
    CHECK(!gma_system_prepare(&host_pci.dev) && !overlay.sleeps && quiesce.offs == 1);
    gma_system_complete(&host_pci.dev);
    gma_pm_notifier.notifier_call(&gma_pm_notifier, PM_POST_RESTORE, NULL);
    release_owner();
}

/* Every sleep turns the pipes off before the gate closes, and complete lights them again: after
 * the wake, after a refusal, but not on a held device. */
static void sleep_cedarview(void)
{
    /* The base that the firmware left at 0 is written back; one left alone is not. */
    for (unsigned int lost = 0; lost < 2; lost++) {
        sleep_prepared_cdv();
        CHECK(!gma_display_get(&owner.dev)); /* the lit pipe's; its mode set gives it back */
        CHECK(!gma_system_prepare(&host_pci.dev));
        CHECK(quiesce.offs == 1 && owner.poulsback_quiesced);
        CHECK(!gma_system_suspend(&host_pci.dev));
        CHECK(sleep_model.pci_suspends == 1 && owner.poulsback_sleep_entries == 32768);
        pci_core_resume();
        memset(owner.gtt_map, 0, (size_t)owner.gtt.gatt_pages * sizeof(u32));
        pgetbl = 0;
        if (lost)
            sleep_model.stolen = 0;
        CHECK(!gma_system_resume(&host_pci.dev));
        CHECK(sleep_model.bsm_writes == lost && sleep_model.stolen == owner.stolen_base);
        CHECK(pgetbl == owner.gtt.gtt_phys_start && !sleep_model.msac_reads);
        for (u32 i = 0; i < capacity; i++)
            CHECK(owner.gtt_map[i] ==
                  (i < owner.gtt.gatt_pages ? ((i << PAGE_SHIFT) | 1U) : 0xdeadbeefU));
        CHECK(restore_calls == 1 && irq_calls == 1 && !sleep_model.losses && !quiesce.ons);
        CHECK(!probes);
        gma_system_complete(&host_pci.dev);
        CHECK(quiesce.ons == 1 && quiesce.puts == 1 && !owner.poulsback_quiesced && probes == 1);
        CHECK(!sleep_model.module_refs && !sleep_model.device_refs);
        release_owner();
    }

    /* A board that the load did not admit keeps its picture. */
    sleep_prepared_cdv();
    owner.cdv_sleep = false;
    CHECK(gma_system_prepare(&host_pci.dev) == -EOPNOTSUPP && !quiesce.offs);
    CHECK(!strcmp(sleep_model.uevent, "POULSBACK_SLEEP=board"));
    release_owner();

    /* Pipes that do not go off refuse; an engine that refuses gets them lit again. */
    sleep_prepared_cdv();
    quiesce.off_error = -ENOMEM;
    CHECK(gma_system_prepare(&host_pci.dev) == -EBUSY);
    CHECK(!owner.poulsback_quiesced && !owner.poulsback_sleep_prepared && !sleep_model.prepares);
    quiesce.off_error = 0;
    sleep_model.prepare_error = -ETIMEDOUT;
    CHECK(gma_system_prepare(&host_pci.dev) == -ETIMEDOUT);
    CHECK(quiesce.offs == 2 && quiesce.ons == 1 && !owner.poulsback_quiesced);
    release_owner();

    sleep_overlay();

    /* A cached table with less room than the aperture has pages. */
    sleep_prepared_cdv();
    CHECK(!gma_system_prepare(&host_pci.dev));
    owner.gtt.gtt_pages = 31;
    CHECK(gma_system_suspend(&host_pci.dev) == -ENODEV && !config_reads && !sleep_model.irq_seals);
    gma_system_complete(&host_pci.dev);
    CHECK(quiesce.ons == 1);
    owner.gtt.gtt_pages = 64;
    release_owner();

    /* The firmware's own table, base or graphics control: held, and dark. */
    for (unsigned int c = 0; c < 3; c++) {
        sleep_prepared_cdv();
        CHECK(!gma_system_prepare(&host_pci.dev));
        CHECK(!gma_system_suspend(&host_pci.dev));
        pci_core_resume();
        if (c == 0)
            pgetbl -= SZ_1M;
        if (c == 1)
            sleep_model.stolen -= SZ_1M;
        if (c == 2)
            gmch ^= 0x10;
        size_t table_writes = writes;
        CHECK(gma_system_resume(&host_pci.dev) == (c == 2 ? -EIO : -ENODEV));
        CHECK(writes == table_writes && !restore_calls && !irq_calls);
        sleep_held();
        CHECK(!quiesce.ons && !probes);
    }

    /* Held before any power goes: the pipes stay off all the same, until the reboot. */
    sleep_prepared_cdv();
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.save_error = -EIO;
    CHECK(gma_system_suspend(&host_pci.dev) == -EIO && owner.poulsback_sleep_error == -EIO);
    CHECK(!sleep_model.downs && !sleep_model.pci_suspends && sleep_model.losses == 1);
    gma_system_complete(&host_pci.dev);
    CHECK(owner.poulsback_quiesced && !quiesce.ons && !probes);
    CHECK(sleep_model.module_refs == 1 && sleep_model.device_refs == 1);
    kvfree(owner.poulsback_sleep_gtt); /* host-only */
    owner.poulsback_sleep_gtt = NULL;
    release_owner();
}

/* The stolen base reset by firmware is restored at resume; a moved
 * or all-ones base holds with no write, and so does a write the chip ignores.
 * Graphics control must match its suspend-time word, the enable bit aside,
 * before and after the resume write. */
static void sleep_q550_config_words(void)
{
    for (unsigned int c = 0; c < 7; c++) {
        sleep_prepared_q550();
        CHECK(!gma_system_prepare(&host_pci.dev));
        CHECK(!gma_system_suspend(&host_pci.dev));
        CHECK(owner.poulsback_sleep_gmch == gmch);
        pci_core_resume();
        switch (c) {
        case 0:
            sleep_model.stolen = 0;
            break;
        case 1:
            sleep_model.stolen += SZ_1M;
            break;
        case 2:
            gmch ^= 0x10U;
            break;
        case 3:
            gmch = U16_MAX;
            break;
        case 4:
            sleep_model.gmch_write_xor = 0x10U;
            break;
        case 5:
            sleep_model.stolen = 0;
            sleep_model.bsm_write_ignored = true;
            break;
        case 6:
            sleep_model.stolen = U32_MAX;
            break;
        }
        bool base_held = c == 1 || c >= 5;
        int ret = gma_system_resume(&host_pci.dev);
        CHECK(sleep_model.bsm_writes == (c == 0 || c == 5));
        if (!c) {
            CHECK(!ret && sleep_model.stolen == owner.stolen_base && restore_calls == 1);
            CHECK(!owner.poulsback_sleep_gmch);
            gma_system_complete(&host_pci.dev);
            release_owner();
            continue;
        }
        CHECK(ret == (base_held ? -ENODEV : -EIO) && !restore_calls && sleep_model.losses == 1);
        CHECK(!sleep_model.blanks == base_held);
        sleep_held();
    }
}

/* A failed graphics cut or display power-down after the cut holds
 * without D3hot; pipe B on refuses through the cancel path with no port step. */
static void sleep_q550_power_and_refusal(void)
{
    for (unsigned int c = 0; c < 2; c++) {
        sleep_prepared_q550();
        CHECK(!gma_system_prepare(&host_pci.dev));
        if (c)
            sleep_model.down_error = -ETIMEDOUT;
        else
            sleep_model.sgx_off_error = -ETIMEDOUT;
        CHECK(gma_system_suspend(&host_pci.dev) == -ETIMEDOUT);
        CHECK(sleep_model.sgx_off_calls == 1 && sleep_model.downs == c &&
              !sleep_model.pci_suspends);
        CHECK(sleep_model.port_checks == 1);
        sleep_held();
    }
    sleep_prepared_q550();
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.save_error = -EOPNOTSUPP;
    CHECK(gma_system_suspend(&host_pci.dev) == -EOPNOTSUPP);
    CHECK(!sleep_model.losses && !owner.poulsback_sleeping && !owner.poulsback_sleep_gtt);
    CHECK(sleep_model.allocations == sleep_model.frees && sleep_model.irq_cancel_publishes == 1);
    CHECK(!sleep_model.sgx_off_calls && !sleep_model.downs && !sleep_model.pci_suspends);
    CHECK(sleep_model.port_checks == 1 && !sleep_model.blanks);
    CHECK(!owner.poulsback_sleep_gmch);
    gma_system_complete(&host_pci.dev);
    CHECK(!sleep_model.module_refs && !sleep_model.device_refs);
    release_owner();
}

/* Graphics control unreadable at suspend (all-ones or a failed
 * read) is unknown: it holds "validate" before the table save and D3hot. */
static void sleep_q550_gmch_unreadable(void)
{
    for (unsigned int c = 0; c < 2; c++) {
        sleep_prepared_q550();
        CHECK(!gma_system_prepare(&host_pci.dev));
        if (c)
            sleep_model.runtime_gmch_read_error = true;
        else
            gmch = U16_MAX;
        CHECK(gma_system_suspend(&host_pci.dev) < 0);
        CHECK(owner.poulsback_sleeping && owner.poulsback_sleep_error);
        CHECK(sleep_model.pci_pins == 1 && sleep_model.losses == 1 && sleep_model.irq_holds == 1);
        CHECK(!sleep_model.sgx_off_calls && !sleep_model.downs && !sleep_model.pci_suspends);
        CHECK(!owner.poulsback_sleep_gtt && !sleep_model.allocations && !sleep_model.saves);
        CHECK(!owner.poulsback_sleep_gmch);
        gma_system_complete(&host_pci.dev);
        CHECK(sleep_model.module_refs == 1 && sleep_model.device_refs == 1);
        sleep_model.runtime_gmch_read_error = false;
        release_owner();
    }
}

/* The stolen-base write-back is Oak Trail only; on Poulsbo a base
 * reset to 0 at resume stays unknown and holds with no config write. */
static void sleep_sch_stolen_reset(void)
{
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    pci_core_resume();
    sleep_model.stolen = 0;
    CHECK(gma_system_resume(&host_pci.dev) == -ENODEV);
    CHECK(!sleep_model.bsm_writes && !restore_calls && sleep_model.losses == 1);
    sleep_held();
}

static void sleep_lost_root_enable(void)
{
    sleep_prepared();
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!gma_system_suspend(&host_pci.dev));
    pci_core_resume();
    pgetbl &= ~_PSB_PGETBL_ENABLED;
    sleep_model.root_enable_ignored = true;
    size_t table_writes = writes;
    CHECK(gma_system_resume(&host_pci.dev) == -ENODEV);
    CHECK(writes == table_writes && !restore_calls && !irq_calls);
    sleep_held();
}

/* A resume leaves no CRTC on the DPMS-on fast path over
 * registers the sleep lost (an enabled pipe B off under DPMS, Oak Trail's HDMI). A pipe that a
 * refused mode left off under an active state is off here too: nothing of it is saved or restored
 * and its vblank does not go on. */
static void sleep_no_active_crtcs(void)
{
    sleep_prepared();
    struct drm_crtc_state off = {0},
                          refused = {.enable = true, .active = true, .adjusted_mode = {1024, 600}};
    struct gma_crtc second = {
        .base = {.dev = &owner.dev, .state = &off}, .pipe = 1, .active = true, .programmed = true};
    struct gma_crtc first = {.base = {.dev = &owner.dev, .state = &refused, .next = &second.base},
                             .pipe = 0,
                             .programmed = true,
                             .mode_failed = true};
    struct psb_intel_lvds_priv saved = {.savePP_CONTROL = POWER_TARGET_ON,
                                        .saveBLC_PWM_CTL = 0x7a120100U};
    owner.dev.mode_config.crtc_list = &first.base;
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.real_panel = true;
    CHECK(!gma_system_suspend(&host_pci.dev));
    CHECK(first.programmed && second.programmed);
    pci_core_resume();
    lvds_encoder.dev_priv = &saved;
    panel_frozen = false;
    panel_status = panel_sleeps = restored_count = 0;
    CHECK(!gma_system_resume(&host_pci.dev));
    CHECK(!first.programmed && !second.programmed && first.cursor_lost && second.cursor_lost);
    lvds_encoder.dev_priv = NULL;
    CHECK(!sleep_model.crtc_saves && !sleep_model.crtc_restores);
    CHECK(!sleep_model.vblank_offs && !sleep_model.vblank_ons);
    gma_system_complete(&host_pci.dev);
    release_owner();
}

/* The panel's pipe runs; the other CRTC has a mode but is off, as under a blanked text console:
 * its registers are neither saved nor restored, and its cursor's are marked lost. */
static void sleep_panel_restore(bool on, int expected, int pipe)
{
    sleep_prepared();
    struct drm_crtc_state enabled = {.enable = true, .active = true, .adjusted_mode = {1024, 600}},
                          blanked = {.enable = true, .adjusted_mode = {1024, 600}};
    struct gma_crtc inactive = {
        .base = {.dev = &owner.dev, .state = &blanked}, .pipe = 1 - pipe, .active = true};
    struct gma_crtc active = {
        .base = {.dev = &owner.dev, .state = &enabled, .next = &inactive.base},
        .pipe = pipe,
        .active = false,
    };
    const u32 power = on ? POWER_TARGET_ON : 0;
    const u32 pwm = 0x7a120100;
    struct psb_intel_lvds_priv saved = {0};
    static const struct register_word firmware[] = {{LVDSPP_ON, 0x019007d1},
                                                    {LVDSPP_OFF, 0x015e07d2},
                                                    {PP_CYCLE, 0x00000004},
                                                    {PFIT_CONTROL, 0x80000660},
                                                    {PFIT_PGM_RATIOS, 0x10001000},
                                                    {LVDS, 0xc0308300},
                                                    {0, 0}};
    /* What the suspend read comes back. The power word goes out as saved and, after the port, with
     * its power bit for certain. */
    const struct register_word panel_words[] = {
        {VGACNTRL, 0x80000000},     {BLC_PWM_CTL, pwm},
        {PFIT_CONTROL, 0x80000660}, {PFIT_PGM_RATIOS, 0x10001000},
        {LVDSPP_ON, 0x019007d1},    {LVDSPP_OFF, 0x015e07d2},
        {PP_CYCLE, 0x00000004},     {PP_CONTROL, power},
        {LVDS, 0xc0308300},         {PP_CONTROL, power}};
    owner.dev.mode_config.crtc_list = &active.base;
    drm_calc_timestamping_constants(&active.base, &enabled.adjusted_mode);
    CHECK(!gma_system_prepare(&host_pci.dev));
    sleep_model.real_panel = true;
    panel_connector.save = psb_intel_lvds_save;
    lvds_encoder.dev_priv = &saved;
    panel_words_read = firmware;
    panel_pwm = pwm;
    panel_control = power;
    CHECK(!gma_system_suspend(&host_pci.dev));
    panel_connector.save = NULL;
    panel_words_read = NULL;
    panel_pwm = panel_control = 0;
    CHECK(sleep_model.crtc_saves == 1 && sleep_model.display_reads == 8);
    CHECK(!connector_iter_open && !display_modeset_locked);
    pci_core_resume();
    CHECK(sleep_model.vblank_offs == 1 && sleep_model.off_mask == (1U << pipe) &&
          !sleep_model.vblank_ons);

    panel_frozen = expected != 0;
    panel_status = expected == -EIO ? U32_MAX : on ? 0 : PP_ON;
    panel_sleeps = restored_count = 0;
    CHECK(gma_system_resume(&host_pci.dev) == expected);
    CHECK(restore_calls == 1 && sleep_model.crtc_restores == 1);
    CHECK(restored_count == ARRAY_SIZE(display_words) + ARRAY_SIZE(panel_words));
    CHECK(!memcmp(restored, display_words, sizeof(display_words)));
    CHECK(!memcmp(&restored[ARRAY_SIZE(display_words)], panel_words, sizeof(panel_words)));
    /* G_DEBUG bit 11 again after DSPARB, DSPFW1-6 and DSPCHICKENBIT, before VGACNTRL. */
    CHECK(sleep_model.priority_sets == 1 && sleep_model.priority_after == 8);
    CHECK(!connector_iter_open && !display_modeset_locked);
    CHECK(!active.programmed && !inactive.programmed);
    CHECK(!active.cursor_lost && inactive.cursor_lost);
    CHECK(panel_pwm == pwm && panel_control == power);
    CHECK(panel_sleeps == (expected == -ETIMEDOUT ? 5000 : 0));
    panel_frozen = false;
    lvds_encoder.dev_priv = NULL;
    if (expected) {
        CHECK(!sleep_model.sgx_calls && !irq_calls);
        sleep_held();
    } else {
        CHECK(!!(panel_status & PP_ON) == on && sleep_model.sgx_calls == 1 && irq_calls == 1);
        CHECK(sleep_model.vblank_ons == 1 && sleep_model.on_mask == (1U << pipe));
        gma_system_complete(&host_pci.dev);
        CHECK(!owner.poulsback_sleep_prepared && !sleep_model.module_refs &&
              !sleep_model.device_refs);
        release_owner();
    }
}

/* A chip whose ops have no system sleep (Tunnel Creek) is refused before any engine, GTT, PCI configuration or register access, and resume is a no-op. */
static void sleep_unsupported_untouched(void)
{
    static const struct psb_ops none = {MODEL_OPS};

    sleep_prepared();
    owner.ops = &none;
    CHECK(gma_system_prepare(&host_pci.dev) == -EOPNOTSUPP);
    CHECK(gma_system_suspend(&host_pci.dev) == -EOPNOTSUPP);
    CHECK(!gma_system_resume(&host_pci.dev));
    gma_system_complete(&host_pci.dev);
    CHECK(!config_reads && !config_writes && !mmio_reads && !mmio_writes);
    CHECK(!reads && !writes && !power_calls && !irq_calls && !restore_calls);
    CHECK(!sleep_model.prepares && !sleep_model.saves && !sleep_model.allocations);
    CHECK(!sleep_model.poll_disables && !sleep_model.module_refs && !sleep_model.device_refs);
    CHECK(!owner.poulsback_sleep_prepared && !owner.poulsback_sleeping);
    release_owner();
}

/* A flip release still queued at prepare runs in the park's flush: the snapshot
 * already holds its unmapped page, and no release runs while the device sleeps. */
static void sleep_queued_flip_release(void)
{
    sleep_prepared();
    u32 index = owner.gtt.stolen_size >> PAGE_SHIFT;
    u32 scratch_pte = psb_gtt_mask_pte(scratch.pfn, PSB_MMU_CACHED_MEMORY);
    retired_flip = index;
    CHECK(owner.gtt_map[index] != scratch_pte);
    CHECK(!gma_display_get(&owner.dev));
    sleep_model.flip_release_queued = true;

    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(!sleep_model.flip_release_queued && !owner.poulsback_display_users);
    CHECK(park.flushes == 1 && !park.sleeps && !park.parked_logs && !park.expiry_logs);
    CHECK(owner.gtt_map[index] == scratch_pte);
    CHECK(!gma_system_suspend(&host_pci.dev));
    CHECK(owner.poulsback_sleep_gtt[index] == scratch_pte);
    owner.gtt_map[index] = 0;
    pci_core_resume();
    CHECK(!gma_system_resume(&host_pci.dev) && owner.gtt_map[index] == scratch_pte);
    gma_system_complete(&host_pci.dev);
    release_owner();
}

/* One pipe as X leaves it after the suspend console switch: fbdev's stolen
 * legacy framebuffer on the primary plane, no cursor image; with an owner, no
 * typed image shown, its window's images still mapped, and its display user. */
struct park_fixture {
    struct drm_crtc_state state;
    struct drm_plane plane, cursor;
    struct gma_crtc crtc;
    struct poulsback_display_owner o;
    struct poulsback_display_image typed;
    struct psb_gem_object fbdev, cursor_bo, front_bo;
    struct drm_framebuffer legacy, typed_fb, cursor_fb, front_fb;
};
static void park_pipe(struct park_fixture *f, u32 pipe, struct drm_crtc_state *state)
{
    memset(f, 0, sizeof(*f));
    f->state =
        (struct drm_crtc_state){.enable = true, .active = true, .adjusted_mode = {1024, 600}};
    f->fbdev.stolen = true;
    f->legacy.obj[0] = &f->fbdev.base;
    f->typed_fb.typed = true;
    f->cursor_fb.obj[0] = &f->cursor_bo.base;
    f->front_fb.obj[0] = &f->front_bo.base;
    f->plane.fb = &f->legacy;
    f->crtc.base.dev = &owner.dev;
    f->crtc.base.primary = &f->plane;
    f->crtc.base.cursor = &f->cursor;
    f->crtc.base.state = state ? state : &f->state;
    f->crtc.pipe = (int)pipe;
    owner.pipe_to_crtc_mapping[pipe] = &f->crtc.base;
}
static void park_owner(struct park_fixture *f, u32 pipe, struct drm_crtc_state *state)
{
    park_pipe(f, pipe, state);
    f->o.legacy = &f->legacy;
    f->o.crtc = &f->crtc.base;
    f->o.pipe = pipe;
    f->o.window.dev = &owner.dev;
    f->o.window.lock.initialized = 1;
    f->typed.window = &f->o.window;
    f->typed.mapped = true;
    owner.poulsback_display_owners[pipe] = &f->o;
    CHECK(!gma_display_get(&owner.dev));
}
static void unpark(struct park_fixture *f)
{
    CHECK(owner.poulsback_display_owners[f->o.pipe] == &f->o && !f->o.window.lock.held);
    CHECK(f->typed.mapped);
    owner.poulsback_display_owners[f->o.pipe] = NULL;
    owner.pipe_to_crtc_mapping[f->o.pipe] = NULL;
    gma_display_put(&owner.dev);
}
/* A nonstolen GEM object's first pin (poulsback_gem_object.c): its user, then its binding. */
static void park_bind(unsigned int n)
{
    for (unsigned int i = 0; i < n; i++) {
        CHECK(!gma_display_get(&owner.dev));
        gma_display_bind(&owner.dev);
    }
}
static void park_unbind(unsigned int n)
{
    for (unsigned int i = 0; i < n; i++)
        gma_display_unbind(&owner.dev);
    CHECK(!owner.poulsback_display_bindings);
}

/* Prepare closes the gate, stops the lid and connector polls, then waits up to
 * one second for the transient display users; idle owners and nonstolen GEM
 * bindings no plane fetches park. */
static void sleep_display_park(void)
{
    enum {
        PARKED,
        TWO_OWNERS,
        SHOWN,
        FOREIGN_FB,
        HELD,
        FLIP_SETTLES,
        RELEASE_RETIRES,
        FLIP_STUCK,
        LID_WORKER,
        RETIRING,
        COMMIT_LEAVES,
        CURSOR_MAPPED,
        CURSOR_SHOWN,
        FRONT_PINNED,
        FRONT_SCANNED,
        GEM_USER,
        GEM_USER_ROUNDED,
        GEM_USER_WRAP,
        CASES
    };
    for (unsigned int c = 0; c < CASES; c++) {
        struct park_fixture f, second;
        int expected = 0;
        unsigned int sleeps = 0, users, binds = 0, owners = 1;
        sleep_prepared();
        park_owner(&f, 1, NULL);
        switch (c) {
        case TWO_OWNERS:
            park_owner(&second, 0, NULL);
            owners = 2;
            break;
        case SHOWN:
            f.o.shown = f.plane.fb = &f.typed_fb;
            expected = -EBUSY;
            break;
        case FOREIGN_FB:
            f.plane.fb = &f.typed_fb;
            expected = -EBUSY;
            break;
        case HELD:
            f.o.held = true;
            expected = -EIO;
            break;
        case FLIP_SETTLES:
            /* The release's user; the flip settles at the third look. */
            CHECK(!gma_display_get(&owner.dev));
            park.flip_pending[1] = 3;
            sleeps = 2;
            break;
        case RELEASE_RETIRES:
            /* The park's own flush runs a release that destroys a removed typed
             * framebuffer; its retirement polls twice, 5 ms apart. */
            CHECK(!gma_display_get(&owner.dev));
            park.flip_pending[1] = 1;
            park.release_retires = 2;
            sleeps = 2;
            break;
        case FLIP_STUCK:
            CHECK(!gma_display_get(&owner.dev));
            park.flip_pending[1] = 1000;
            expected = -EBUSY;
            sleeps = 201;
            break;
        case LID_WORKER:
            CHECK(!gma_display_get(&owner.dev));
            park.lid_user = park.lid_rearm = true;
            break;
        case RETIRING:
            /* A retirement queued before prepare, still two frames short: its
             * first poll in the flush requeues it, and it holds its user. */
            owner.poulsback_display_users++;
            park.retiring = 3;
            sleeps = 2;
            break;
        case COMMIT_LEAVES:
            CHECK(!gma_display_get(&owner.dev));
            park.leave_after = sleeps = 10;
            break;
        case CURSOR_MAPPED:
            /* X's cursor buffer, a dumb object its first CPU fault pinned for
             * good; LeaveVT hid the cursor (seen on device). */
            park_bind(binds = 1);
            break;
        case CURSOR_SHOWN:
            /* A cursor left on the plane (DPMS off skips the hide): it fetches
             * its copy in stolen cursor memory, not the binding. */
            park_bind(binds = 1);
            f.cursor.fb = &f.cursor_fb;
            break;
        case FRONT_PINNED:
            /* The cursor and a pinned legacy front that no plane shows. */
            park_bind(binds = 2);
            break;
        case FRONT_SCANNED:
            /* Pipe A scans a nonstolen legacy front out through its binding. */
            park_pipe(&second, 0, NULL);
            second.plane.fb = &second.front_fb;
            park_bind(binds = 1);
            expected = -EBUSY;
            break;
        case GEM_USER:
        case GEM_USER_ROUNDED:
        case GEM_USER_WRAP:
            /* A user that is neither (nor transient) stays: refused after the
             * bounded wait, measured in jiffies (HZ 250 rounds each 5 ms sleep
             * up to 12 ms), with the counts in its line. */
            CHECK(!gma_display_get(&owner.dev));
            park_bind(binds = c == GEM_USER_WRAP);
            expected = -EBUSY;
            park.tick = c == GEM_USER_ROUNDED ? 12 : 0;
            jiffies = c == GEM_USER_WRAP ? (unsigned long)-500 : 0;
            sleeps = c == GEM_USER_ROUNDED ? 84 : 201;
            break;
        }
        users = owner.poulsback_display_users;
        CHECK(gma_system_prepare(&host_pci.dev) == expected);
        CHECK(park.sleeps == sleeps);
        CHECK(park.expiry_logs == (c == FLIP_STUCK || c >= GEM_USER));
        if (c >= GEM_USER)
            CHECK(park.logged[1] == users && park.logged[2] == 1 && park.logged[3] == binds);
        CHECK(park.parked_logs == !expected);
        if (!expected)
            CHECK(park.logged[0] == owners && park.logged[1] == binds);
        CHECK(sleep_model.poll_disables == 1 && sleep_model.lid_pauses == 1);
        CHECK(owner.poulsback_display_owners[1] == &f.o && f.typed.mapped);
        CHECK(owner.poulsback_display_bindings == binds);
        CHECK(!f.o.window.lock.held && !modeset_all_locked && !owner.dev.event_lock);
        CHECK(!park.retiring && !park.retire_delayed);
        CHECK(park.retire_reads == (c == RETIRING ? 3 : c == RELEASE_RETIRES ? 2 : 0));
        CHECK(park.released == (c == FLIP_SETTLES || c == RELEASE_RETIRES) && !park.lid_user);
        if (expected) {
            /* Refused: the gate, the lid and the polls reopen; nothing changed. */
            CHECK(!owner.poulsback_sleep_prepared && !sleep_model.prepares);
            CHECK(sleep_model.poll_enables == 1 && sleep_model.lid_resumes == 1);
            CHECK(owner.poulsback_display_users == users && !sleep_model.module_refs);
            if (c == FLIP_STUCK) {
                park.flip_pending[1] = 0;
                gma_display_put(&owner.dev);
            }
            if (c >= GEM_USER)
                gma_display_put(&owner.dev);
        } else {
            /* Only the parked owners' and bindings' users remain; the gate holds. */
            CHECK(owner.poulsback_sleep_prepared && sleep_model.prepares == 1);
            CHECK(owner.poulsback_display_users == owners + binds);
            CHECK(gma_display_get(&owner.dev) == -EBUSY);
            CHECK(!sleep_model.poll_enables && !sleep_model.lid_resumes);
            gma_system_complete(&host_pci.dev);
            CHECK(sleep_model.poll_enables == 1 && sleep_model.lid_resumes == 1);
            CHECK(owner.poulsback_display_users == owners + binds);
            CHECK(!gma_display_get(&owner.dev));
            gma_display_put(&owner.dev);
        }
        f.o.held = false;
        park_unbind(binds);
        if (c == TWO_OWNERS)
            unpark(&second);
        if (c == FRONT_SCANNED)
            owner.pipe_to_crtc_mapping[0] = NULL;
        unpark(&f);
        CHECK(!owner.poulsback_display_users);
        release_owner();
    }
}

/* A parked owner on the panel's pipe B, with X's mapped cursor buffer, through
 * a whole sleep, DPMS on or off (panel off, pipe running, the cursor image
 * left on its plane): the window's and the binding's words are in the
 * snapshot, replayed before restore_regs writes DSPBASE, and both come back. */
static void sleep_parked_owner(bool dpms_on)
{
    sleep_prepared();
    struct park_fixture f;
    struct drm_crtc_state enabled = {.enable = true, .active = true, .adjusted_mode = {1024, 600}};
    park_owner(&f, 1, &enabled);
    park_bind(1);
    if (!dpms_on)
        f.cursor.fb = &f.cursor_fb;
    owner.dev.mode_config.crtc_list = &f.crtc.base;
    drm_calc_timestamping_constants(&f.crtc.base, &enabled.adjusted_mode);
    struct psb_intel_lvds_priv saved = {.savePP_CONTROL = dpms_on ? POWER_TARGET_ON : 0,
                                        .saveBLC_PWM_CTL = 0x7a120100U};
    park.window_index = 64;
    park.window_word = owner.gtt_map[64] = 0x12345001U;
    park.binding_index = 65;
    park.binding_word = owner.gtt_map[65] = 0x23456001U;
    CHECK(!gma_system_prepare(&host_pci.dev));
    CHECK(park.parked_logs == 1 && park.logged[0] == 1 && park.logged[1] == 1);
    CHECK(!park.sleeps && owner.poulsback_display_users == 2);
    sleep_model.real_panel = true;
    CHECK(!gma_system_suspend(&host_pci.dev));
    CHECK(owner.poulsback_sleep_gtt[64] == park.window_word);
    CHECK(owner.poulsback_sleep_gtt[65] == park.binding_word);
    pci_core_resume();
    memset(owner.gtt_map, 0, (size_t)owner.gtt.gatt_pages * sizeof(u32));
    lvds_encoder.dev_priv = &saved;
    panel_frozen = false;
    panel_status = dpms_on ? 0 : PP_ON;
    panel_sleeps = restored_count = 0;
    CHECK(!gma_system_resume(&host_pci.dev));
    CHECK(restore_calls == 1 && owner.gtt_map[64] == park.window_word);
    CHECK(owner.gtt_map[65] == park.binding_word);
    CHECK(!!(panel_status & PP_ON) == dpms_on && panel_control == saved.savePP_CONTROL);
    CHECK(sleep_model.vblank_ons == 1 && sleep_model.on_mask == 2);
    lvds_encoder.dev_priv = NULL;
    CHECK(owner.poulsback_display_owners[1] == &f.o && owner.poulsback_display_users == 2);
    gma_system_complete(&host_pci.dev);
    CHECK(!owner.poulsback_sleep_prepared && sleep_model.poll_enables == 1);
    CHECK(owner.poulsback_display_users == 2 && owner.poulsback_display_bindings == 1);
    park_unbind(1);
    unpark(&f);
    owner.dev.mode_config.crtc_list = NULL;
    park.window_word = park.binding_word = 0;
    release_owner();
}

/* Retirement dates across a sleep: the pipe's frame counter restarts at resume,
 * so a date stored before the sleep retires at once or within two frames, never
 * stays mapped; the shown image is never unmapped. */
static void display_retire_dates(void)
{
    struct poulsback_display_owner o = {.pipe = 1};
    struct poulsback_display_image shown = {0}, old = {0};
    const struct {
        u32 stored, unmap_frame;
    } cases[] = {{0x1234, 0}, {0, 2}, {1, 0}, {0xffffff, 1}, {0xfffffe, 0}};
    owner.ops = &ops;
    o.window.dev = &owner.dev;
    o.window.lock.initialized = 1;
    shown.window = old.window = &o.window;
    o.shown = (struct drm_framebuffer *)&shown;
    shown.mapped = true;
    for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
        old.mapped = old.replaced = true;
        old.frame = cases[i].stored;
        for (pipe_frame = 0; pipe_frame <= cases[i].unmap_frame; pipe_frame++) {
            int ret = poulsback_display_psb_retire(&old);
            CHECK(ret == (pipe_frame == cases[i].unmap_frame ? 0 : -EAGAIN));
            CHECK(old.mapped == (pipe_frame != cases[i].unmap_frame));
            CHECK(poulsback_display_psb_retire(&shown) == -ESTALE && shown.mapped);
        }
    }
    o.held = true;
    old.mapped = true;
    CHECK(poulsback_display_psb_retire(&old) == -EIO && old.mapped);
}

/* HW-TNC-001/005: a 4108 whose firmware left the root 0 gets a table the
 * driver owns (here 64 table pages for a 256 MiB aperture, in RAM at
 * 0x2d7c0000): filled with the scratch PTE while uncached, then the root
 * alone, read back; unload restores the firmware's words before the free. */
static void owned_reset(u32 firmware_word)
{
    reset(256, 64);
    host_pci.device = 0x4108;
    pgetbl = firmware_word;
    owned_page.pfn = 0x2d7c0U;
    owned_alloc_error = owned_uc = owned_uc_error = false;
    owned_allocs = owned_frees = owned_wb = owned_order = owned_uc_pages = 0;
    owned_pgetbl_at_free = 0xffffffffU;
    owned_writes_at_root = 0;
    wc_maps = 0;
    sleep_model.stolen = 0x1e000000U;
    sleep_model.root_write_ignored = false;
    root_in_ram = false;
}
static void owned_table_refusal(void)
{
    /* Before any write: bad table BAR sizes, no memory, RAM above 4 GiB, an
     * aperture the table cannot cover, cache mode or GC failures. */
    static const unsigned int bad_pages[] = {0, 129};
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(bad_pages); i++) {
        owned_reset(0);
        host_pci.length[PSB_GTT_RESOURCE] = (resource_size_t)bad_pages[i] << PAGE_SHIFT;
        CHECK(psb_gtt_init(&owner.dev) == -ENODEV && !owned_allocs);
        CHECK(!config_writes && !mmio_writes && !writes && !owner.gtt_mutex.initialized);
    }
    /* An unassigned table or aperture BAR: no stand-in sizes the table. */
    for (i = 0; i < 3; i++) {
        owned_reset(0);
        if (i == 0)
            host_pci.resource[PSB_GTT_RESOURCE].start = 0;
        else if (i == 1)
            host_pci.resource[PSB_GATT_RESOURCE].start = 0;
        else
            host_pci.length[PSB_GATT_RESOURCE] = 0;
        CHECK(psb_gtt_init(&owner.dev) == -ENODEV && !owned_allocs);
        CHECK(!config_writes && !mmio_writes && !writes && !owner.gtt_mutex.initialized);
    }
    owned_reset(0);
    owned_alloc_error = true;
    CHECK(psb_gtt_init(&owner.dev) == -ENOMEM && owned_allocs == 1);
    CHECK(!config_writes && !mmio_writes && !writes && !owner.gtt_mutex.initialized);
    owned_reset(0);
    owned_page.pfn = 0xfffc1U; /* the last of 64 pages would cross 4 GiB */
    CHECK(psb_gtt_init(&owner.dev) == -ENODEV && owned_frees == 1 && !allocation);
    CHECK(!config_writes && !mmio_writes && !writes && !owned_uc_pages);
    owned_reset(0);
    host_pci.length[PSB_GATT_RESOURCE] <<= 1; /* 512 MiB needs 128 table pages */
    host_pci.resource[PSB_GATT_RESOURCE].end = 0x40000000 + host_pci.length[PSB_GATT_RESOURCE] - 1;
    CHECK(psb_gtt_init(&owner.dev) == -EINVAL && owned_frees == 1 && !allocation);
    CHECK(!config_writes && !mmio_writes && !writes && !owned_uc_pages);
    owned_reset(0);
    owned_uc_error = true;
    CHECK(psb_gtt_init(&owner.dev) == -EINVAL && owned_frees == 1 && owned_wb == 1);
    CHECK(!config_writes && !mmio_writes && !writes);
    owned_reset(0);
    config_write_error = 1;
    CHECK(psb_gtt_init(&owner.dev) == -EIO && owned_frees == 1 && owned_wb == 1);
    CHECK(!mmio_writes && !owner.gtt_map && !owner.tnc_gtt_table && gmch == 0x50);
    config_write_error = 0;
    /* The root does not stick: no further write, the table stays allocated. */
    owned_reset(0);
    sleep_model.root_write_ignored = true;
    CHECK(psb_gtt_init(&owner.dev) == -ENODEV);
    CHECK(mmio_writes == 1 && config_writes == 1 && pgetbl == 0 && !owned_frees && allocation);
    CHECK(owned_uc && !owner.gtt_map && !owner.tnc_gtt_table && !owner.gtt_mutex.initialized);
    free(allocation);
    allocation = NULL;
    sleep_model.root_write_ignored = false;
    /* A root in system RAM is an earlier kernel's table, whose pages are others' by now: neither
     * taken nor replaced, and nothing is written. */
    owned_reset(0x2d7c0000U | _PSB_PGETBL_ENABLED);
    root_in_ram = true;
    CHECK(psb_gtt_init(&owner.dev) == -ENODEV && root_asked == 0x2d7c0U);
    CHECK(!owned_allocs && !map_calls && !config_writes && !mmio_writes && !writes);
    CHECK(!owner.gtt_mutex.initialized && !owner.gtt_map && !owner.tnc_gtt_table);
    root_in_ram = false;
}
static void tnc_owned_table(void)
{
    static const u32 words[] = {0, _PSB_PGETBL_ENABLED, 0xffeU};
    u32 expected = psb_gtt_mask_pte(scratch.pfn, PSB_MMU_CACHED_MEMORY);
    unsigned int i;
    size_t j;
    for (i = 0; i < ARRAY_SIZE(words); i++) {
        owned_reset(words[i]);
        CHECK(psb_gtt_init(&owner.dev) == 0);
        CHECK(owned_allocs == 1 && owned_order == 6 && owned_uc_pages == 64 && owned_uc);
        CHECK(!map_calls && owner.tnc_gtt_table == &owned_page && owner.tnc_gtt_order == 6);
        CHECK(owner.gtt_map == allocation + 1 && capacity == 65536);
        CHECK(writes == 65536 && owned_writes_at_root == 65536 && mmio_writes == 1);
        for (j = 0; j < capacity; j++)
            CHECK(allocation[j + 1] == expected);
        CHECK(allocation[0] == 0xdeadbeefU && allocation[capacity + 1] == 0xdeadbeefU);
        CHECK(pgetbl == 0x2d7c0000U && owner.pge_ctl == words[i]);
        CHECK(gmch == (0x50 | _PSB_GMCH_ENABLED) && owner.gmch_ctrl == 0x50);
        CHECK(owner.gtt.gtt_phys_start == 0x2d7c0000U && owner.gtt.gatt_pages == 65536);
        /* No stolen memory behind an owned table: no BSM read, no window, no PTE. */
        writes = 0;
        config_reads = 0;
        CHECK(psb_gem_mm_init(&owner.dev) == 0);
        CHECK(!config_reads && !wc_maps && !writes && !owner.vram_addr);
        CHECK(!owner.gtt.stolen_size && !owner.vram_stolen_size && owner.mmap_mutex.initialized);
        mutex_destroy(&owner.mmap_mutex);
        psb_gtt_fini(&owner.dev);
        CHECK(owned_frees == 1 && owned_wb == 1 && owned_pgetbl_at_free == words[i]);
        CHECK(pgetbl == words[i] && gmch == 0x50 && !owner.tnc_gtt_table && !owner.gtt_map);
        CHECK(!unmaps && !allocation && !owner.gtt_mutex.initialized);
    }
    /* On 4102 the driver maps the table at any root, 0 too, and never makes its own; so it does with
     * a firmware's root on 4108. */
    owned_reset(0);
    host_pci.device = 0x4102;
    CHECK(psb_gtt_init(&owner.dev) == 0);
    CHECK(!owned_allocs && map_calls == 1 && config_writes == 1 && mmio_writes == 1);
    CHECK(writes == 65536 && pgetbl == _PSB_PGETBL_ENABLED);
    release_owner();
    owned_reset(0x1f000000U);
    CHECK(psb_gtt_init(&owner.dev) == 0);
    CHECK(!owned_allocs && map_calls == 1 && pgetbl == (0x1f000000U | _PSB_PGETBL_ENABLED));
    writes = config_reads = 0;
    post_read = expect_clear_lock = false; /* populate runs before any user */
    CHECK(psb_gem_mm_init(&owner.dev) == 0 && config_reads == 1 && wc_maps == 1);
    CHECK(owner.vram_stolen_size == 0x1000000U - PAGE_SIZE && writes == 4095);
    release_owner();
    owned_reset(0x1f000000U);
    host_pci.device = 0x4102;
    CHECK(psb_gtt_init(&owner.dev) == 0 && !owned_allocs && map_calls == 1);
    writes = config_reads = 0;
    post_read = expect_clear_lock = false; /* populate runs before any user */
    CHECK(psb_gem_mm_init(&owner.dev) == 0 && config_reads == 1 && wc_maps == 1 && writes == 4095);
    release_owner();
}
int main(int argc, char **argv)
{
    (void)argv;
    CHECK(argc == 1);
    display_finish_budget();
    display_legacy_change();
    display_geometry();
    console_mapping();
    display_pitch_join();
    console_stolen();
    dumb_sizes();
    console_vt_switch();
    display_windows();
    panel_duty();
    panel_never_settles();
    panel_dpms_route();
    requester_domains();
    full_table(128, 32);
    full_table(256, 64);
    full_table(512, 128);
    fallback_ranges();
    stolen_prefix_and_tail();
    stolen_probe_bounds();
    invalid_ranges();
    error_paths();
    owned_table_refusal();
    tnc_owned_table();
    sleep_prepare_cancel();
    sleep_unsupported_untouched();
    sleep_cancel_before_power();
    sleep_snapshot_and_asls_ownership();
    sleep_unvalidated_timer();
    sleep_snapshot_unknown_holds();
    sleep_inaccessible_holds();
    sleep_intx_cases();
    sleep_publish_failures();
    sleep_publish_isolation_error();
    sleep_legacy_intx();
    sleep_lost_config_writes();
    sleep_msi_isolation();
    sleep_power_failures();
    sleep_unrestored_complete();
    sleep_restore_failures();
    sleep_success(128);
    sleep_success(256);
    hibernate_cycles();
    quiesce_cycles();
    quiesce_not_for_suspend();
    sleep_cedarview();
    sleep_q550_success();
    sleep_q550_failures();
    sleep_q550_config_words();
    sleep_q550_gmch_unreadable();
    sleep_sch_stolen_reset();
    sleep_q550_power_and_refusal();
    sleep_lost_root_enable();
    sleep_no_active_crtcs();
    sleep_panel_restore(false, 0, 0);
    sleep_panel_restore(false, 0, 1);
    sleep_panel_restore(true, 0, 0);
    sleep_panel_restore(true, 0, 1);
    sleep_panel_restore(false, -ETIMEDOUT, 0);
    sleep_panel_restore(true, -ETIMEDOUT, 1);
    sleep_panel_restore(true, -EIO, 0);
    sleep_queued_flip_release();
    sleep_display_park();
    sleep_parked_owner(true);
    sleep_parked_owner(false);
    display_retire_dates();
    printf("{\"scope\":\"RAM_SOURCE_BOUND_GTT_AND_SYSTEM_SLEEP\",\"checks\":%u,"
           "\"unsigned_long_bits\":%zu,\"hardware\":false,\"SGX\":false}\n",
           checks, sizeof(unsigned long) * CHAR_BIT);
    return 0;
}
