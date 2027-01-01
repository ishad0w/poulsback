// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU substitutes for the kernel interfaces kernel/video/poulsback_msvdx_hw.c
 * and poulsback_msvdx_fw.c use, for the `msvdx-hw` host suite, over the vm
 * suite's pages and allocations. MMIO goes to the suite's register model (mock_mmio_read/write,
 * defined by the test); the clock moves 1 us per read, so every poll is
 * bounded. Nothing else models the device. */
#ifndef MSVDX_KERNEL_MOCKS_H
#define MSVDX_KERNEL_MOCKS_H

#include "../vm-mocks/vm_kernel_mocks.h"
#include "poulsback_msvdx_platform.h"

#include <stdio.h>

typedef uint8_t u8;
typedef long long s64;
typedef long long ktime_t;

#define __iomem
#define U32_MAX UINT32_MAX
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define min_t(type, a, b) ((type)(a) < (type)(b) ? (type)(a) : (type)(b))

/* The register model: an offset into the unit's MMIO window. */
static u32 mock_mmio_read(u32 offset);
static void mock_mmio_write(u32 offset, u32 value);
static unsigned char mock_mmio_window[0x10000];
static u64 mock_now_ns;

static inline u32 mock_mmio_offset(const volatile void *addr)
{
    return (u32)((const volatile unsigned char *)addr - mock_mmio_window);
}
static inline u32 readl(const volatile void *addr)
{
    mock_now_ns += 1000;
    return mock_mmio_read(mock_mmio_offset(addr));
}
static inline void writel(u32 value, volatile void *addr)
{
    mock_mmio_write(mock_mmio_offset(addr), value);
}
static u64 mock_ioremap_phys; /* the last mapping */
static size_t mock_ioremap_size;
static inline void *ioremap(u64 phys, size_t size)
{
    mock_ioremap_phys = phys;
    mock_ioremap_size = size;
    return size <= sizeof(mock_mmio_window) ? mock_mmio_window : NULL;
}
static inline void iounmap(volatile void *addr)
{
    (void)addr;
}

static inline ktime_t ktime_get(void)
{
    return (ktime_t)mock_now_ns;
}
static inline u64 ktime_get_ns(void)
{
    return mock_now_ns;
}
static inline s64 ktime_us_delta(ktime_t later, ktime_t earlier)
{
    return (later - earlier) / 1000;
}
static inline void udelay(unsigned long us)
{
    mock_now_ns += (u64)us * 1000;
}
static inline void usleep_range(unsigned long min, unsigned long max)
{
    (void)max;
    udelay(min);
}
#define cpu_relax() ((void)0)
#define wmb() ((void)0)

#define read_poll_timeout(op, val, cond, sleep_us, timeout_us, sleep_before_read, ...)             \
    __extension__({                                                                                \
        u64 timeout_ = ktime_get_ns() + (u64)(timeout_us) * 1000;                                  \
        for (;;) {                                                                                 \
            (val) = op(__VA_ARGS__);                                                               \
            if (cond)                                                                              \
                break;                                                                             \
            if (ktime_get_ns() > timeout_) {                                                       \
                (val) = op(__VA_ARGS__);                                                           \
                break;                                                                             \
            }                                                                                      \
            udelay(sleep_us);                                                                      \
        }                                                                                          \
        (cond) ? 0 : -ETIMEDOUT;                                                                   \
    })
#define readl_poll_timeout(addr, val, cond, delay_us, timeout_us)                                  \
    read_poll_timeout(readl, val, cond, delay_us, timeout_us, false, addr)
#define readl_poll_timeout_atomic(addr, val, cond, delay_us, timeout_us)                           \
    read_poll_timeout(readl, val, cond, delay_us, timeout_us, false, addr)

static inline void put_unaligned_le32(u32 value, void *p)
{
    unsigned char *b = p;
    b[0] = (unsigned char)value;
    b[1] = (unsigned char)(value >> 8);
    b[2] = (unsigned char)(value >> 16);
    b[3] = (unsigned char)(value >> 24);
}

static inline u32 get_unaligned_le32(const void *p)
{
    const unsigned char *b = p;
    return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}

/* drm_print: errors are counted and the last one kept for the suite. */
struct device;
struct drm_device {
    struct device *dev;
};
static unsigned mock_drm_errors;
static char mock_drm_last_error[256];
static char mock_drm_line[256];
#define drm_info(dev, ...)                                                                         \
    ((void)(dev), (void)snprintf(mock_drm_line, sizeof(mock_drm_line), __VA_ARGS__))
static unsigned mock_drm_warns;
#define drm_warn(dev, ...) (mock_drm_warns++, drm_info(dev, __VA_ARGS__))
/* <linux/ratelimit.h>: this suite never limits. */
#define DEFAULT_RATELIMIT_INTERVAL 5
#define DEFAULT_RATELIMIT_BURST 10
#define DEFINE_RATELIMIT_STATE(name, interval, burst) int name
#define __ratelimit(rs) ((void)(rs), 1)
#define drm_err(dev, ...)                                                                          \
    ((void)(dev), mock_drm_errors++,                                                               \
     (void)snprintf(mock_drm_last_error, sizeof(mock_drm_last_error), __VA_ARGS__))

#define drm_info_once(dev, ...) drm_info(dev, __VA_ARGS__)

/* PCI: one Poulsbo function, with Cedarview's fuse word. */
struct pci_dev {
    u16 device;
};
static struct pci_dev mock_pdev = {.device = 0x8108};
#define PCI_REVISION_ID 0x08
static inline struct pci_dev *to_pci_dev(struct device *dev)
{
    (void)dev;
    return &mock_pdev;
}
static inline int pci_read_config_byte(const struct pci_dev *pdev, int where, u8 *value)
{
    (void)pdev;
    (void)where;
    *value = 6;
    return 0;
}
static u32 mock_fuses;
static unsigned mock_fuse_reads;
static inline int pci_read_config_dword(const struct pci_dev *pdev, int where, u32 *value)
{
    (void)pdev;
    mock_fuse_reads++;
    *value = where == 0xB4 ? mock_fuses : U32_MAX;
    return 0;
}

/* psb_drv.h: a Poulsbo device whose power calls always succeed; with
 * mock_oaktrail_ops an Oak Trail one, whose PUnit ports (PM_SSS, APM_STS: an island
 * bit set is off) and VDC clock-gating register the suite sets and reads. */
struct psb_ops {
    const struct poulsback_msvdx_platform *msvdx;
};
static const struct psb_ops mock_poulsbo_ops = {&poulsback_msvdx_poulsbo};
static const struct psb_ops mock_oaktrail_ops = {&poulsback_msvdx_oaktrail};
static const struct psb_ops mock_tunnel_creek_ops = {&poulsback_msvdx_tunnel_creek};
static const struct psb_ops mock_cedarview_ops = {&poulsback_msvdx_cedarview};
struct drm_psb_private {
    const struct psb_ops *ops;
    u64 vdc_phys_start;
    void *vdc_reg;
    unsigned long ospm_base, apm_base;
};
static struct drm_psb_private mock_dev_priv = {.ops = &mock_poulsbo_ops};
static unsigned mock_power_ons, mock_power_offs;
static inline struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    (void)dev;
    return &mock_dev_priv;
}
static inline int psb_msvdx_power(struct drm_device *dev, bool on)
{
    (void)dev;
    if (on)
        mock_power_ons++;
    else
        mock_power_offs++;
    return 0;
}
/* gma500's psb_reg.h and psb_drv.h values. */
#define PSB_PM_SSS 0x30
#define PSB_APM_STS 0x04
#define PSB_PWRGT_DISPLAY_MASK 0xcU
#define PSB_PWRGT_VID_DEC_MASK 0xcU
#define PSB_MSVDX_CLOCKGATING 0x2064
static u32 mock_pm_sss, mock_apm_sts, mock_vdc_clockgating;
static u32 mock_vdc_absent; /* the gate's bits that read back 0 */
static unsigned mock_vdc_writes;
static inline u32 inl(unsigned long port)
{
    if (port == mock_dev_priv.ospm_base + PSB_PM_SSS)
        return mock_pm_sss;
    if (port == mock_dev_priv.apm_base + PSB_APM_STS)
        return mock_apm_sts;
    return U32_MAX;
}
static inline u32 mock_vdc_read(u32 reg)
{
    return reg == PSB_MSVDX_CLOCKGATING ? mock_vdc_clockgating : U32_MAX;
}
static inline void mock_vdc_write(u32 value, u32 reg)
{
    if (reg == PSB_MSVDX_CLOCKGATING)
        mock_vdc_clockgating = value & ~mock_vdc_absent;
    mock_vdc_writes++;
}
#define PSB_RVDC32(reg) ((void)dev_priv, mock_vdc_read(reg))
#define PSB_WVDC32(value, reg) ((void)dev_priv, mock_vdc_write(value, reg))

#endif
