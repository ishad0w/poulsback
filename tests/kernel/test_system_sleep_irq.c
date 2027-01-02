// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* tools/check-display-gtt.py extracts the IRQ, lid and ASLE bodies of
 * kernel/gma500. Execute those bodies with explicit device stand-ins. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint16_t u16;
#define U16_MAX UINT16_MAX
#define U32_MAX UINT32_MAX
#define PCI_COMMAND 4
#define PCI_COMMAND_INTX_DISABLE 0x400U
typedef int irqreturn_t;
#define BIT(n) (1U << (n))
#define IRQ_NONE 0
#define IRQ_HANDLED 1
#define IRQ_NOTCONNECTED (-1)
#define IRQF_SHARED 1
#define HZ 100
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define WARN_ON(cond) (assert(!(cond)), false)
#define POULSBACK_ERRSITE(error) (error)

#include "poulsback_sgx_regs.h"
#include "sleep-irq-registers.current.inc"

struct work_struct {
    void (*func)(struct work_struct *);
    bool pending;
};
struct delayed_work {
    struct work_struct work;
};
struct opregion_asle {
    u32 aslc, bclp;
};
struct psb_intel_opregion {
    struct opregion_asle *asle;
    struct work_struct asle_work;
    u32 *lid_state;
};
struct pci_dev {
    int irq;
    u16 command;
};
struct drm_driver {
    const char *name;
};
struct drm_device {
    struct pci_dev *dev;
    const struct drm_driver *driver;
    unsigned int event_lock, num_crtcs;
    struct {
        bool enabled;
    } vblank[2];
};
struct psb_ops {
    u32 vblank_irq[2];
    int (*hotplug)(struct drm_device *);
    void (*hotplug_enable)(struct drm_device *, bool);
    int (*sgx_power)(struct drm_device *, bool);
};
/* The islands' lock (poulsback_island_lock): never taken twice, counted. */
struct mutex {
    bool held;
    unsigned int taken;
};
struct drm_psb_private {
    struct drm_device dev;
    const struct psb_ops *ops;
    struct mutex poulsback_island_lock;
    bool use_msi, irq_enabled, poulsback_sleeping, poulsback_sleep_prepared,
        poulsback_display_cycling, lid_enabled;
    bool poulsback_intx_inhibited, poulsback_intx_original_disabled;
    unsigned int irqmask_lock, poulsback_display_users;
    u32 vdc_irq_mask, lid_last_state, pipestat[2], poulsback_vblank_disable_pending;
    struct delayed_work lid_work;
    struct psb_intel_opregion opregion;
};

static struct drm_psb_private owner;
static struct pci_dev device;
static const struct drm_driver driver = {"irq-model"};
static const struct psb_ops ops = {.vblank_irq = {1U << 7, 1U << 5}};
static struct opregion_asle model_asle;
static irqreturn_t (*handler)(int, void *);
static u32 mask, enables, identity, panel_control, lid_state, sgx[1024], pipe_status[2];
static unsigned int pipe_reads, pipe_writes;
static unsigned int reads, writes, sgx_reads, sgx_writes, resets, bases, frees, requests;
static unsigned int panel_writes, panel_waits, brightness, asle_updates, delivered, sealed_syncs;
static unsigned int syncs;
static unsigned int saved_brightness = 100;
static bool msi, modeset_locked, ignore_irq_disable, ignore_irq_enable, power_off;
static bool ignore_irq_unmask;
/* The panel's DPMS as its encoder's CRTC records it (gma_crtc->panel_dpms). */
static bool panel_dpms_on = true;
static unsigned int lock_alls;
/* SGX events the engine route acknowledged; whether INT_IDENTITY_R latches the
 * SGX output's rising edge while INT_MASK_R masks it (no source says either). */
static u32 delivered_events;
static bool sgx_latch_masked;
static int request_error;
static bool msi_error;

static struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    assert(dev == &owner.dev);
    return &owner;
}
#define to_pci_dev(dev) (dev)
static int pci_read_config_word(struct pci_dev *p, int reg, u16 *value)
{
    assert(p == &device && reg == PCI_COMMAND);
    *value = p->command;
    return 0;
}
static int pci_write_config_word(struct pci_dev *p, int reg, u16 value)
{
    assert(p == &device && reg == PCI_COMMAND);
    p->command = value;
    return 0;
}
static int pcibios_err_to_errno(int ret)
{
    return ret ? -EIO : 0;
}

static void spin_lock(unsigned int *lock)
{
    assert(!*lock);
    *lock = 1;
}
static void spin_unlock(unsigned int *lock)
{
    assert(*lock);
    *lock = 0;
}
#define spin_lock_irqsave(lock, flags) ((flags) = 0, spin_lock(lock))
#define spin_unlock_irqrestore(lock, flags) ((void)(flags), spin_unlock(lock))
#define rmb() ((void)0)
#define wmb() ((void)0)
#define dev_warn(dev, ...) ((void)(dev))
#define DRM_DEBUG_DRIVER(...) ((void)0)

/* While set, every access to the interrupt registers holds the island lock (an
 * overlay display island cycle holds it while the display island is off). */
static bool island_checked;
static void mutex_lock(struct mutex *m)
{
    /* the island lock before the mask lock, never inside it */
    assert(!m->held && !owner.irqmask_lock);
    m->held = true;
    m->taken++;
}
static void mutex_unlock(struct mutex *m)
{
    assert(m->held);
    m->held = false;
}
static void island_access(u32 register_offset)
{
    if (island_checked &&
        (register_offset == PSB_INT_IDENTITY_R || register_offset == PSB_INT_MASK_R ||
         register_offset == PSB_INT_ENABLE_R))
        assert(owner.poulsback_island_lock.held && owner.irqmask_lock);
}
static u32 irq_read(u32 register_offset)
{
    reads++;
    island_access(register_offset);
    if (register_offset == PIPEASTAT || register_offset == PIPEBSTAT) {
        pipe_reads++;
        assert(owner.irqmask_lock && owner.poulsback_sleeping && !enables);
        return pipe_status[register_offset == PIPEBSTAT];
    }
    if (register_offset == PSB_INT_IDENTITY_R)
        return identity;
    if (register_offset == PSB_INT_MASK_R)
        return mask;
    assert(register_offset == PSB_INT_ENABLE_R);
    return enables;
}
static void irq_write(u32 value, u32 register_offset)
{
    writes++;
    island_access(register_offset);
    switch (register_offset) {
    case PIPEASTAT:
    case PIPEBSTAT: {
        unsigned int pipe = register_offset == PIPEBSTAT;
        assert(owner.irqmask_lock && owner.poulsback_sleeping && !enables);
        assert(!(value & 0xffff)); /* lower half is W1C */
        /* So is bit 31 (FIFO underrun); bits 30-16 are enables. */
        pipe_status[pipe] = (value & 0x7fff0000U) | (pipe_status[pipe] & 0x8000ffffU & ~value);
        pipe_writes++;
        break;
    }
    case PSB_INT_MASK_R:
        if (value == UINT32_MAX || !ignore_irq_unmask)
            mask = value;
        break;
    case PSB_INT_ENABLE_R:
        if (value) {
            assert(handler && owner.irqmask_lock);
            /* the sources are unmasked before they are enabled */
            assert(ignore_irq_unmask || !(mask & value));
        }
        if ((value && !ignore_irq_enable) || (!value && !ignore_irq_disable))
            enables = value;
        break;
    case PSB_INT_IDENTITY_R:
        identity &= ~value;
        break;
    default:
        assert(register_offset == PSB_HWSTAM);
    }
}
static u32 sgx_read(u32 register_offset)
{
    assert(register_offset / 4 < 1024);
    sgx_reads++;
    return sgx[register_offset / 4];
}
static void sgx_write(u32 value, u32 register_offset)
{
    assert(register_offset / 4 < 1024);
    sgx_writes++;
    sgx[register_offset / 4] = value;
}
#define PSB_RVDC32(reg) irq_read(reg)
#define PSB_WVDC32(word, reg) irq_write((word), (reg))

/* Invoke the shared handler even while hardware masks prevent our own IRQ. */
static void inject_shared_irq(irqreturn_t (*fn)(int, void *))
{
    assert(!enables && mask == UINT32_MAX && owner.poulsback_sleeping);
    unsigned int before = reads + writes + sgx_reads + sgx_writes;
    identity = _PSB_IRQ_SGX_FLAG;
    assert(fn(device.irq, &owner.dev) == IRQ_NONE);
    assert(reads + writes + sgx_reads + sgx_writes == before);
}
static int request_irq(int irq, irqreturn_t (*fn)(int, void *), unsigned int flags,
                       const char *name, void *arg)
{
    assert(!handler && irq == device.irq && flags == IRQF_SHARED && name == driver.name);
    assert(arg == &owner.dev);
    requests++;
    if (owner.poulsback_sleeping)
        inject_shared_irq(fn);
    if (!request_error)
        handler = fn;
    return request_error;
}
static void free_irq(int irq, void *arg)
{
    assert(handler && irq == device.irq && arg == &owner.dev &&
           (!enables || owner.poulsback_sleeping));
    handler = NULL;
    frees++;
}
static void synchronize_irq(int irq)
{
    assert(irq == device.irq && !owner.poulsback_island_lock.held);
    syncs++;
    if (owner.poulsback_sleeping && handler) {
        unsigned int before = reads + writes + sgx_reads + sgx_writes;
        assert(handler(irq, &owner.dev) == IRQ_NONE);
        assert(reads + writes + sgx_reads + sgx_writes == before);
        sealed_syncs++;
    } else {
        assert(!(enables & _PSB_IRQ_SGX_FLAG));
    }
}
static int pci_enable_msi(struct pci_dev *pci)
{
    assert(pci == &device && !msi);
    if (msi_error)
        return -EIO;
    msi = true;
    return 0;
}
static void pci_disable_msi(struct pci_dev *pci)
{
    assert(pci == &device && msi && !handler);
    msi = false;
}
static u32 gma_pipestat(int pipe)
{
    assert(pipe == 0 || pipe == 1);
    return pipe ? PIPEBSTAT : PIPEASTAT;
}
static void gma_enable_pipestat(struct drm_psb_private *p, int i, u32 which)
{
    assert(p == &owner && p->dev.vblank[i].enabled && which == PIPE_VBLANK_INTERRUPT_ENABLE);
}
static void gma_disable_pipestat(struct drm_psb_private *p, int i, u32 which)
{
    assert(p == &owner && i < 2 && which == PIPE_VBLANK_INTERRUPT_ENABLE);
}
/* poulsback_sgx.c's reset, request bases and host events (test_poulsback_sgx.c runs them). */
static void poulsback_sgx_reset(struct drm_device *dev)
{
    assert(dev == &owner.dev && !(enables & _PSB_IRQ_SGX_FLAG));
    resets++;
}
static void poulsback_sgx_bases(struct drm_device *dev)
{
    assert(dev == &owner.dev);
    bases++;
}
static void poulsback_sgx_events(struct drm_device *dev, bool on)
{
    assert(dev == &owner.dev && owner.irqmask_lock);
    sgx_write(on ? EV_TWOD_COMPLETE : 0, REG_HOST_ENABLE);
}
/* gma_pipe_event_handler (the mode fixture runs it) takes the mask's lock itself, and clears the pipe's
 * status before the handler acknowledges the pipe's bit. */
static unsigned int pipe_events[2];
static void gma_pipe_event_handler(struct drm_device *dev, int pipe)
{
    assert(dev == &owner.dev && !owner.poulsback_sleeping && !owner.irqmask_lock);
    assert(identity & owner.ops->vblank_irq[pipe]);
    pipe_events[pipe]++;
}
/* The SGX output: an event the host enables and has not acknowledged. */
static bool sgx_asserted(void)
{
    return sgx[REG_EVENT_STATUS / 4] & sgx[REG_HOST_ENABLE / 4];
}
/* An SGX event: INT_IDENTITY_R sees only a rising output, and under a full
 * INT_MASK_R only when sgx_latch_masked. */
static void sgx_raise(u32 event)
{
    bool was = sgx_asserted();
    sgx[REG_EVENT_STATUS / 4] |= event;
    if (!was && sgx_asserted() && (sgx_latch_masked || !(mask & _PSB_IRQ_SGX_FLAG)))
        identity |= _PSB_IRQ_SGX_FLAG;
}
/* The engine acknowledges the host events it reads (HOST_CLEAR). */
static void poulsback_sgx_service(struct drm_device *dev)
{
    u32 first = sgx_read(REG_EVENT_STATUS);

    assert(dev == &owner.dev && !owner.poulsback_sleeping && (enables & _PSB_IRQ_SGX_FLAG));
    sgx[REG_EVENT_STATUS / 4] &= ~first;
    delivered_events |= first;
    delivered++;
}

static u32 reg_read(u32 reg)
{
    assert(reg == PP_CONTROL && modeset_locked && owner.poulsback_display_users == 1);
    return panel_control;
}
#define REG_READ(reg) reg_read(reg)
#define readl(ptr) (*(ptr))
static void drm_modeset_lock_all(struct drm_device *dev)
{
    assert(dev == &owner.dev && !modeset_locked);
    modeset_locked = true;
    lock_alls++;
}
static void drm_modeset_unlock_all(struct drm_device *dev)
{
    assert(dev == &owner.dev && modeset_locked);
    modeset_locked = false;
}
static bool gma_power_begin(struct drm_device *dev, bool force)
{
    assert(dev == &owner.dev && !force && modeset_locked && !owner.poulsback_sleeping);
    return !power_off;
}
static void gma_power_end(struct drm_device *dev)
{
    assert(dev == &owner.dev && modeset_locked);
}
/* The panel's DPMS step: off saves the live duty while the target is on and
 * zeroes it, on restores the saved duty (100 % at load). */
static int psb_intel_lvds_set_power(struct drm_device *dev, bool on)
{
    assert(dev == &owner.dev && modeset_locked && owner.poulsback_display_users == 1);
    if (on) {
        panel_control |= POWER_TARGET_ON;
        brightness = saved_brightness;
    } else {
        if (panel_control & POWER_TARGET_ON)
            saved_brightness = brightness;
        brightness = 0;
        panel_control &= ~POWER_TARGET_ON;
    }
    panel_writes++;
    panel_waits++;
    return 0;
}
static bool psb_intel_lvds_dpms_on(struct drm_device *dev)
{
    assert(dev == &owner.dev && modeset_locked);
    return panel_dpms_on;
}
static unsigned int asle_set_backlight(struct drm_device *dev, u32 value)
{
    assert(dev == &owner.dev && value && owner.poulsback_display_users == 1);
    asle_updates++;
    return 0;
}
static void schedule_work(struct work_struct *work)
{
    assert(work->func);
    work->pending = true;
}
static void cancel_work_sync(struct work_struct *work)
{
    assert(work->func);
    work->pending = false;
}
#define INIT_DELAYED_WORK(delayed, callback) ((delayed)->work.func = (callback))
#define to_delayed_work(work) container_of(work, struct delayed_work, work)
#define schedule_delayed_work(delayed, delay)                                                      \
    (assert((delay) == HZ / 10), schedule_work(&(delayed)->work))
#define cancel_delayed_work_sync(delayed) cancel_work_sync(&(delayed)->work)

/* The MSVDX output (MTX raised, not cleared): INT_IDENTITY_R sees only a rising
 * output on an open route, as for the SGX. */
static bool msvdx_asserted, msvdx_late_event;
static unsigned int video_irqs;
static void msvdx_raise(void)
{
    if (!msvdx_asserted && !(mask & _PSB_IRQ_MSVDX_FLAG))
        identity |= _PSB_IRQ_MSVDX_FLAG;
    msvdx_asserted = true;
}
/* Reads INTERRUPT_STATUS and clears MTX; a late event is the firmware's next
 * reply raised after that read. */
static void poulsback_video_irq(struct drm_device *dev)
{
    assert(dev == &owner.dev);
    video_irqs++;
    msvdx_asserted = false;
    if (msvdx_late_event) {
        msvdx_late_event = false;
        msvdx_raise();
    }
}
/* gma_irq_publish's MSVDX service: the same service. */
static void poulsback_video_route_opened(struct drm_device *dev)
{
    poulsback_video_irq(dev);
}
void psb_lid_resume(struct drm_psb_private *p);
void psb_intel_opregion_asle_intr(struct drm_device *dev);
void gma_irq_route(struct drm_psb_private *dev_priv);
#include "sleep-irq.current.inc"

static void test_irq_routes(void)
{
    owner.poulsback_sleeping = true;
    /* Firmware returned with its route enabled. Install our route masked. */
    enables = _PSB_IRQ_SGX_FLAG;
    ignore_irq_disable = true;
    assert(gma_irq_mask(&owner.dev) == -EIO && !handler);
    ignore_irq_disable = false;
    assert(!gma_irq_mask(&owner.dev));
    assert(!psb_sgx_restore(&owner.dev) && resets == 1 && bases == 1 && !handler);
    assert(!gma_irq_install_masked(&owner.dev) && owner.irq_enabled);
    inject_shared_irq(handler);
    /* The owner shadow survives power loss, while the hardware enable does not. */
    owner.pipestat[0] = PIPE_LEGACY_BLC_EVENT_ENABLE;
    /* A FIFO underrun stays for the display debugfs. */
    pipe_status[0] = 0x80020041U;
    pipe_status[1] = 0x00020080U;
    ignore_irq_enable = true;
    assert(gma_irq_publish(&owner.dev) == -EIO);
    assert(owner.poulsback_sleeping);
    ignore_irq_enable = false;
    assert(!gma_irq_mask(&owner.dev));
    ignore_irq_unmask = true;
    assert(gma_irq_publish(&owner.dev) == -EIO && owner.poulsback_sleeping);
    ignore_irq_unmask = false;
    assert(!gma_irq_mask(&owner.dev));
    pipe_reads = pipe_writes = 0;
    assert(!gma_irq_publish(&owner.dev));
    assert(pipe_status[0] == (PIPE_LEGACY_BLC_EVENT_ENABLE | 0x80020041U));
    assert(pipe_status[1] == 0x00020080U && pipe_reads == 1 && pipe_writes == 1);
    owner.pipestat[0] = 0;
    assert(!owner.poulsback_sleeping && (enables & _PSB_IRQ_SGX_FLAG));
    /* Publication services the SGX once; the latched bit finds nothing more. */
    assert(delivered == 1);
    assert(handler(device.irq, &owner.dev) == IRQ_HANDLED && delivered == 2 && !identity);
    gma_irq_uninstall(&owner.dev);
    assert(!handler && !enables && frees == 1);

    owner.poulsback_sleeping = true;
    owner.use_msi = true;
    msi_error = true;
    assert(gma_irq_install_masked(&owner.dev) == -EIO);
    assert(owner.use_msi && !handler && !msi && owner.poulsback_sleeping);
    msi_error = false;
    request_error = -EBUSY;
    assert(gma_irq_install_masked(&owner.dev) == -EBUSY);
    assert(!handler && !owner.irq_enabled && !msi && !enables);
    request_error = 0;
    assert(!gma_irq_install_masked(&owner.dev) && msi);
    inject_shared_irq(handler);
    owner.pipestat[1] = PIPE_LEGACY_BLC_EVENT_ENABLE;
    unsigned int before = reads + writes + sgx_reads + sgx_writes;
    /* A partial engine restore failed while the registered route was still masked. */
    gma_irq_free(&owner.dev);
    assert(!handler && !owner.irq_enabled && !msi && owner.poulsback_sleeping);
    assert(reads + writes + sgx_reads + sgx_writes == before && frees == 2);
    assert(pipe_reads == 1 && pipe_writes == 1);
    /* The second pipe is also restored only after a successful engine resume. */
    assert(!gma_irq_install_masked(&owner.dev));
    assert(!gma_irq_publish(&owner.dev));
    assert(pipe_status[1] == (PIPE_LEGACY_BLC_EVENT_ENABLE | 0x00020080U));
    assert(pipe_reads == 2 && pipe_writes == 2);
    owner.pipestat[1] = 0;
    gma_irq_uninstall(&owner.dev);

    owner.poulsback_sleeping = true;
    assert(!gma_irq_install_masked(&owner.dev));
    assert(!gma_irq_publish(&owner.dev));
    assert(pipe_reads == 2 && pipe_writes == 2); /* no ASLE owner */
    gma_irq_uninstall(&owner.dev);

    owner.poulsback_sleeping = false;
    owner.use_msi = false;
    assert(!gma_irq_install(&owner.dev) && (enables & _PSB_IRQ_SGX_FLAG));
    /* Model a persistent asserted owned level and a NIC sharing its host line. */
    device.command = 0x0006;
    identity = _PSB_IRQ_ASLE;
    assert(identity & enables & ~mask);
    bool unchanged = false;
    assert(!poulsback_sleep_intx_inhibit(&owner.dev, &unchanged) && !unchanged);
    gma_irq_seal(&owner.dev);
    unsigned int sealed_mmio = reads + writes + sgx_reads + sgx_writes;
    for (int i = 0; i < 8; i++) {
        assert(identity & enables & ~mask);                  /* source is still pending */
        assert(device.command & PCI_COMMAND_INTX_DISABLE);   /* device cannot assert */
        assert(handler(device.irq, &owner.dev) == IRQ_NONE); /* NIC-only shared delivery */
    }
    assert(reads + writes + sgx_reads + sgx_writes == sealed_mmio);
    assert(gma_irq_unseal(&owner.dev, true));
    gma_irq_seal(&owner.dev); /* the second seal keeps the pin inhibited */
    assert(!gma_irq_mask(&owner.dev));
    assert(!poulsback_sleep_intx_restore(&owner.dev) && device.command == 0x0006);
    assert(!enables && identity); /* source stays masked until publication */
    assert(!gma_irq_publish(&owner.dev));
    assert(handler(device.irq, &owner.dev) == IRQ_HANDLED && !identity);
    sealed_syncs = 0; /* the following existing tests count their own seals */
    assert(!psb_sgx_power(&owner.dev, false) && !(enables & _PSB_IRQ_SGX_FLAG));
    assert(!psb_sgx_power(&owner.dev, true) && (enables & _PSB_IRQ_SGX_FLAG));
    assert(requests == 6 && resets == 2 && bases == 2);
    /* The SGX's route changes in the registers of a sealed device too. */
    gma_irq_seal(&owner.dev);
    psb_sgx_irq(&owner, false);
    assert(!(enables & _PSB_IRQ_SGX_FLAG) && (mask & _PSB_IRQ_SGX_FLAG));
    psb_sgx_irq(&owner, true);
    assert((enables & _PSB_IRQ_SGX_FLAG) && !(mask & _PSB_IRQ_SGX_FLAG));
    assert(gma_irq_unseal(&owner.dev, true));
    gma_irq_uninstall(&owner.dev);

    /* Deferred vblank reconciliation may not publish a failed route. */
    assert(!gma_irq_install(&owner.dev));
    gma_irq_seal(&owner.dev);
    assert(!gma_irq_mask(&owner.dev));
    owner.poulsback_vblank_disable_pending = 1;
    owner.pipestat[0] = PIPE_VBLANK_INTERRUPT_ENABLE;
    ignore_irq_enable = true;
    assert(!gma_irq_unseal(&owner.dev, true));
    assert(owner.poulsback_sleeping);
    ignore_irq_enable = false;
    assert(!gma_irq_mask(&owner.dev));
    owner.poulsback_vblank_disable_pending = 1;
    ignore_irq_unmask = true;
    assert(!gma_irq_unseal(&owner.dev, true) && owner.poulsback_sleeping);
    ignore_irq_unmask = false;
    assert(!gma_irq_mask(&owner.dev));
    assert(!gma_irq_publish(&owner.dev));
    gma_irq_uninstall(&owner.dev);

    sealed_syncs = 0;
    owner.use_msi = true;
    assert(!gma_irq_install(&owner.dev) && msi && handler);
    before = reads + writes + sgx_reads + sgx_writes;
    gma_irq_seal(&owner.dev);
    assert(owner.poulsback_sleeping && sealed_syncs == 1);
    assert(reads + writes + sgx_reads + sgx_writes == before);
    assert(gma_irq_unseal(&owner.dev, true));
    assert(!owner.poulsback_sleeping && owner.irq_enabled && handler);
    gma_irq_seal(&owner.dev);
    assert(sealed_syncs == 2);
    assert(gma_irq_unseal(&owner.dev, true));
    /* A HOLD exit from an open route, an event pending: a handler in flight is waited for, later
     * ones leave the event and every register alone, and the route and the MSI stay. */
    identity = _PSB_IRQ_ASLE;
    assert(identity & enables & ~mask);
    const u32 held_mask = mask, held_enables = enables;
    gma_irq_hold(&owner.dev);
    assert(owner.poulsback_sleeping && sealed_syncs == 3);
    assert(owner.irq_enabled && handler && msi);
    assert(handler(device.irq, &owner.dev) == IRQ_NONE && identity == _PSB_IRQ_ASLE);
    assert(mask == held_mask && enables == held_enables);
    /* Most HOLD exits come after the seal: the route stays sealed. */
    gma_irq_hold(&owner.dev);
    assert(owner.poulsback_sleeping && sealed_syncs == 4);
    assert(handler(device.irq, &owner.dev) == IRQ_NONE && identity == _PSB_IRQ_ASLE);
    assert(reads + writes + sgx_reads + sgx_writes == before);
    identity = 0;
    /* HOLD retains MSI until reboot; reset only this host model. */
    msi = false;
}

/* Resume: the MK init raises its event while the route is masked. Whether or
 * not INT_IDENTITY_R latched it, publication acknowledges it, and the first
 * event after resume (a job's completion) reaches the engine. */
static void test_masked_resume_event(bool latch_masked)
{
    const u32 init_event = 1U << 4, job_event = 1U << 9;
    unsigned int before;

    /* Set aside the route test_irq_routes left on HOLD (host model only). */
    irqreturn_t (*held)(int, void *) = handler;
    bool sleeping = owner.poulsback_sleeping, use_msi = owner.use_msi;

    handler = NULL;
    sgx_latch_masked = latch_masked;
    owner.poulsback_sleeping = true;
    owner.use_msi = false;
    assert(!gma_irq_mask(&owner.dev) && !psb_sgx_restore(&owner.dev));
    assert(!gma_irq_install_masked(&owner.dev));
    identity = 0; /* the shared delivery request_irq models */
    /* engine_program's HOST_ENABLE, then the MK init's event. */
    sgx[REG_HOST_ENABLE / 4] = init_event | job_event;
    sgx_raise(init_event);
    assert(sgx_asserted() && identity == (latch_masked ? _PSB_IRQ_SGX_FLAG : 0U));
    before = delivered;
    delivered_events = 0;
    assert(!gma_irq_publish(&owner.dev) && !owner.poulsback_sleeping);
    assert(delivered == before + 1 && delivered_events == init_event && !sgx_asserted());
    if (latch_masked)
        assert(handler(device.irq, &owner.dev) == IRQ_HANDLED && delivered == before + 2);
    assert(!identity);
    /* The first job after resume: a rising edge on an open route. */
    delivered_events = 0;
    sgx_raise(job_event);
    assert(identity & enables & ~mask & _PSB_IRQ_SGX_FLAG);
    assert(handler(device.irq, &owner.dev) == IRQ_HANDLED && delivered_events == job_event);
    assert(!sgx_asserted() && !identity);
    gma_irq_uninstall(&owner.dev);
    sgx[REG_HOST_ENABLE / 4] = 0;
    sgx_latch_masked = false;
    handler = held;
    owner.irq_enabled = held != NULL;
    owner.poulsback_sleeping = sleeping;
    owner.use_msi = use_msi;
}

/* Resume: the video reload sets the unit's interrupt enable while the route is
 * masked (psb_msvdx_irq only records it while sleeping). An MSVDX event raised
 * then latches nothing; publication services it once, so the next one, on the
 * open route, latches as usual. */
static void test_msvdx_masked_resume_event(void)
{
    irqreturn_t (*held)(int, void *) = handler;
    bool sleeping = owner.poulsback_sleeping, use_msi = owner.use_msi;

    handler = NULL;
    owner.poulsback_sleeping = true;
    owner.use_msi = false;
    assert(!gma_irq_mask(&owner.dev) && !psb_sgx_restore(&owner.dev));
    assert(!gma_irq_install_masked(&owner.dev));
    identity = 0;
    owner.vdc_irq_mask |= _PSB_IRQ_MSVDX_FLAG; /* psb_msvdx_irq(on) while sleeping */
    msvdx_raise();
    assert(msvdx_asserted && !identity);
    video_irqs = 0;
    assert(!gma_irq_publish(&owner.dev) && !owner.poulsback_sleeping);
    assert(video_irqs == 1 && !msvdx_asserted && !identity);
    assert(enables & ~mask & _PSB_IRQ_MSVDX_FLAG);
    msvdx_raise();
    assert(identity == _PSB_IRQ_MSVDX_FLAG);
    assert(handler(device.irq, &owner.dev) == IRQ_HANDLED && video_irqs == 2);
    assert(!msvdx_asserted && !identity);
    owner.vdc_irq_mask &= ~_PSB_IRQ_MSVDX_FLAG;
    gma_irq_uninstall(&owner.dev);
    handler = held;
    owner.irq_enabled = held != NULL;
    owner.poulsback_sleeping = sleeping;
    owner.use_msi = use_msi;
}

/* An MSVDX event raised while the handler services the previous one latches a
 * new interrupt; the other sources' bits are still cleared after their handlers. */
static void test_msvdx_late_event(void)
{
    const u32 job_event = 1U << 9;
    irqreturn_t (*held)(int, void *) = handler;
    bool sleeping = owner.poulsback_sleeping, use_msi = owner.use_msi;

    handler = NULL;
    owner.poulsback_sleeping = false;
    owner.use_msi = false;
    assert(!gma_irq_install(&owner.dev));
    /* psb_msvdx_irq(on) */
    owner.vdc_irq_mask |= _PSB_IRQ_MSVDX_FLAG;
    mask &= ~_PSB_IRQ_MSVDX_FLAG;
    enables |= _PSB_IRQ_MSVDX_FLAG;
    sgx[REG_HOST_ENABLE / 4] = job_event;
    identity = _PSB_IRQ_ASLE;
    sgx_raise(job_event);
    msvdx_raise();
    msvdx_late_event = true;
    video_irqs = 0;
    delivered_events = 0;
    assert(handler(device.irq, &owner.dev) == IRQ_HANDLED && video_irqs == 1);
    assert(delivered_events == job_event && !sgx_asserted());
    assert(msvdx_asserted && identity == _PSB_IRQ_MSVDX_FLAG);
    assert(handler(device.irq, &owner.dev) == IRQ_HANDLED && video_irqs == 2);
    assert(!msvdx_asserted && !identity);
    /* psb_msvdx_irq(off): a bit latched before is left to the route owner. */
    owner.vdc_irq_mask &= ~_PSB_IRQ_MSVDX_FLAG;
    mask |= _PSB_IRQ_MSVDX_FLAG;
    enables &= ~_PSB_IRQ_MSVDX_FLAG;
    identity = _PSB_IRQ_MSVDX_FLAG;
    assert(handler(device.irq, &owner.dev) == IRQ_NONE && video_irqs == 2);
    assert(identity == _PSB_IRQ_MSVDX_FLAG);
    identity = 0;
    gma_irq_uninstall(&owner.dev);
    sgx[REG_HOST_ENABLE / 4] = 0;
    handler = held;
    owner.irq_enabled = held != NULL;
    owner.poulsback_sleeping = sleeping;
    owner.use_msi = use_msi;
}

/* The SGX and MSVDX routes change under the island lock, taken before the mask lock
 * (psb_sgx_power's off and on, psb_msvdx_irq awake and sealed); the SGX power-off
 * waits out a handler with neither held. A route that closes leaves no latched bit
 * behind, one that opens keeps it. */
static void test_routes_under_island_lock(void)
{
    irqreturn_t (*held)(int, void *) = handler;
    bool sleeping = owner.poulsback_sleeping, use_msi = owner.use_msi;
    unsigned int taken = owner.poulsback_island_lock.taken, before;

    handler = NULL;
    owner.poulsback_sleeping = false;
    owner.use_msi = false;
    assert(!gma_irq_install(&owner.dev));
    island_checked = true;
    identity = _PSB_IRQ_SGX_FLAG | _PSB_IRQ_MSVDX_FLAG;
    before = syncs;
    assert(!psb_sgx_power(&owner.dev, false) && !(enables & _PSB_IRQ_SGX_FLAG));
    assert(syncs == before + 1 && identity == _PSB_IRQ_MSVDX_FLAG);
    assert(!psb_sgx_power(&owner.dev, true) && (enables & _PSB_IRQ_SGX_FLAG));
    psb_msvdx_irq(&owner, true);
    assert((enables & ~mask & _PSB_IRQ_MSVDX_FLAG) && identity == _PSB_IRQ_MSVDX_FLAG);
    psb_msvdx_irq(&owner, false);
    assert(!identity);
    assert(!(enables & _PSB_IRQ_MSVDX_FLAG) && (mask & _PSB_IRQ_MSVDX_FLAG));
    owner.poulsback_sleeping = true;
    before = reads + writes;
    psb_msvdx_irq(&owner, true);
    assert(reads + writes == before && (owner.vdc_irq_mask & _PSB_IRQ_MSVDX_FLAG));
    psb_msvdx_irq(&owner, false);
    assert(reads + writes == before && !(owner.vdc_irq_mask & _PSB_IRQ_MSVDX_FLAG));
    owner.poulsback_sleeping = false;
    island_checked = false;
    assert(owner.poulsback_island_lock.taken == taken + 6 && !owner.poulsback_island_lock.held);
    gma_irq_uninstall(&owner.dev);
    handler = held;
    owner.irq_enabled = held != NULL;
    owner.poulsback_sleeping = sleeping;
    owner.use_msi = use_msi;
}

static void run_work(struct work_struct *work)
{
    assert(work->pending);
    work->pending = false;
    work->func(work);
}
static void test_async_display(void)
{
    struct work_struct *lid = &owner.lid_work.work;
    struct work_struct *asle_work = &owner.opregion.asle_work;
    owner.opregion.lid_state = &lid_state;
    owner.opregion.asle = &model_asle;
    asle_work->func = psb_intel_opregion_asle_work;
    lid_state = 1;
    model_asle = (struct opregion_asle){ASLE_SET_BACKLIGHT, 1};
    psb_lid_init(&owner);
    psb_intel_opregion_asle_intr(&owner.dev);
    owner.poulsback_sleep_prepared = true;
    /* Already queued callbacks hit the same seal as new requests. */
    run_work(lid);
    run_work(asle_work);
    psb_intel_opregion_asle_intr(&owner.dev);
    assert(!lid->pending && !asle_work->pending && !panel_writes && !asle_updates);
    assert(model_asle.aslc == ASLE_SET_BACKLIGHT && !owner.poulsback_display_users);
    psb_lid_pause(&owner);
    psb_intel_opregion_asle_pause(&owner.dev);
    owner.poulsback_sleeping = true;
    assert(gma_display_get(&owner.dev) == -EBUSY);
    owner.poulsback_sleeping = owner.poulsback_sleep_prepared = false;
    psb_lid_resume(&owner);
    psb_intel_opregion_asle_resume(&owner.dev);
    run_work(lid);
    run_work(asle_work);
    assert(brightness == 100 && panel_control & POWER_TARGET_ON && !model_asle.aslc &&
           asle_updates == 1);
    lid_state = 0;
    run_work(lid);
    assert(!brightness && !(panel_control & POWER_TARGET_ON) && panel_waits == 2 &&
           panel_writes == 2);
    assert(lid->pending && !owner.poulsback_display_users && !modeset_locked);
    /* An unchanged lid word takes no modeset lock or power reference; a
     * change seen while the display is runtime-suspended is applied by a later poll. */
    lock_alls = 0;
    run_work(lid);
    assert(!lock_alls && panel_writes == 2 && lid->pending && !owner.poulsback_display_users);
    power_off = true;
    lid_state = 1;
    run_work(lid);
    assert(lock_alls == 1 && panel_writes == 2 && owner.lid_last_state == 0);
    power_off = false;
    run_work(lid);
    assert(lock_alls == 2 && panel_writes == 3 && panel_control & POWER_TARGET_ON);
    assert(lid->pending && !owner.poulsback_display_users && !modeset_locked);
    psb_lid_fini(&owner);
    assert(!owner.lid_enabled && !lid->pending);
}

/* The lid keeps the level the user or ASLE set before close
 * and leaves a panel that DPMS turned off dark. */
static void test_lid_level_and_dpms(void)
{
    struct work_struct *lid = &owner.lid_work.work;

    lid_state = owner.lid_last_state = 1;
    panel_control = POWER_TARGET_ON;
    brightness = 40;
    psb_lid_init(&owner);
    lid_state = 0;
    run_work(lid);
    assert(!brightness && !(panel_control & POWER_TARGET_ON));
    lid_state = 1;
    run_work(lid);
    assert(brightness == 40 && panel_control & POWER_TARGET_ON);
    /* DPMS off (the panel's own step: target off, duty saved), then the lid. */
    panel_dpms_on = false;
    panel_control &= ~POWER_TARGET_ON;
    brightness = 0;
    panel_writes = 0;
    lid_state = 0;
    run_work(lid);
    lid_state = 1;
    run_work(lid);
    assert(!(panel_control & POWER_TARGET_ON) && !panel_writes && !brightness);
    /* A DPMS on while the lid was closed lit the panel: open keeps its level. */
    lid_state = 0;
    run_work(lid);
    panel_dpms_on = true;
    panel_control |= POWER_TARGET_ON;
    brightness = 55;
    lid_state = 1;
    run_work(lid);
    assert(brightness == 55 && panel_control & POWER_TARGET_ON && !panel_writes);
    assert(lid->pending && !owner.poulsback_display_users && !modeset_locked);
    psb_lid_fini(&owner);
}

/* Each display bit of the identity register reaches its own pipe or the firmware's request, one of
 * the chip's other bits neither, and one that the driver masked nobody. */
static void test_display_events(void)
{
    static const struct psb_ops chips[] = {{.vblank_irq = {1U << 7, 1U << 5}},
                                           {.vblank_irq = {1U << 7, 1U << 4}}};
    struct work_struct *asle_work = &owner.opregion.asle_work;
    const bool sleeping = owner.poulsback_sleeping;
    const u32 enabled = owner.vdc_irq_mask;

    owner.poulsback_sleeping = false;
    owner.opregion.asle = &model_asle;
    asle_work->func = psb_intel_opregion_asle_work;
    for (unsigned int chip = 0; chip < 2; chip++)
        for (u32 raised = 1; raised < 256; raised++)
            for (int open = 0; open < 2; open++) {
                const u32 pipe_a = chips[chip].vblank_irq[0], pipe_b = chips[chip].vblank_irq[1];
                const u32 display = _PSB_IRQ_ASLE | pipe_a | pipe_b;

                owner.ops = &chips[chip];
                owner.vdc_irq_mask = open ? display : 0;
                identity = raised;
                pipe_events[0] = pipe_events[1] = 0;
                asle_work->pending = false;
                assert(gma_irq_handler(device.irq, &owner.dev) ==
                       (raised & display ? IRQ_HANDLED : IRQ_NONE));
                assert(pipe_events[0] == (open && raised & pipe_a));
                assert(pipe_events[1] == (open && raised & pipe_b));
                assert(asle_work->pending == (open && raised & _PSB_IRQ_ASLE));
                assert(identity == (open ? raised & ~display : raised) && !owner.irqmask_lock);
            }
    asle_work->pending = false;
    owner.opregion.asle = NULL;
    owner.ops = &ops;
    owner.vdc_irq_mask = enabled;
    owner.poulsback_sleeping = sleeping;
    identity = 0;
}

int main(void)
{
    device.irq = 16;
    owner.dev = (struct drm_device){.dev = &device, .driver = &driver, .num_crtcs = 2};
    owner.ops = &ops;
    test_irq_routes();
    test_display_events();
    test_masked_resume_event(false);
    test_masked_resume_event(true);
    test_msvdx_masked_resume_event();
    test_msvdx_late_event();
    test_async_display();
    test_lid_level_and_dpms();
    test_routes_under_island_lock();
    puts("PASS exact IRQ publication, masked failure cleanup, masked resume events, MSVDX late "
         "events, MSVDX masked resume events, lid and ASLE admission, engine routes under the "
         "island lock (CPU)");
    return 0;
}
