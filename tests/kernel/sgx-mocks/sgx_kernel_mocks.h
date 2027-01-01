// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `sgx` host suite's CPU stand-ins for the kernel calls of poulsback_sgx.c. Register accesses
 * and waits go to the suite, which records them in order. */
#ifndef SGX_KERNEL_MOCKS_H
#define SGX_KERNEL_MOCKS_H
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define __iomem
#define PAGE_SIZE 4096U
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
struct mutex {
    int unused;
};

struct drm_device {
    int unused;
};
struct page {
    u32 words[PAGE_SIZE / sizeof(u32)];
    bool flushed;
};
struct poulsback_gpu;
struct psb_ops {
    const struct poulsback_gpu *gpu;
};
struct drm_psb_private {
    struct drm_device dev;
    const struct psb_ops *ops;
    u8 *sgx_reg;
    struct page *sgx_empty_pd;
    u32 sgx_revision;
    u32 bif_reset_fault_clears;
};
#define to_drm_psb_private(d)                                                                      \
    ((struct drm_psb_private *)(void *)((char *)(d) - offsetof(struct drm_psb_private, dev)))

#define GFP_KERNEL 1U
#define __GFP_DMA32 2U
#define __GFP_ZERO 4U
struct page *alloc_page(unsigned gfp);
void __free_page(struct page *page);
#define page_address(p) ((void *)(p)->words)
uint64_t page_to_phys(struct page *page);
void clflush_cache_range(void *address, unsigned size);

u32 readl(const void *address);
void writel(u32 value, void *address);
void udelay(unsigned long us);
void usleep_range(unsigned long min, unsigned long max);

void sgx_log(struct drm_device *dev, const char *format, ...);
#define drm_warn sgx_log
#define drm_err sgx_log
#endif
