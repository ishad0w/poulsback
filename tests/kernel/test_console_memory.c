// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Runs the console's framebuffer probe (fbdev.c, or fbdev_6_1.c on Linux 6.1) with the stolen
 * pages before the console free or taken, as Poulsbo's cursors take them: the physical address
 * and length that user space reads (fb_fix_screeninfo) and the driver's own mapping name the
 * same memory, the console's object. A framebuffer that cannot be made leaves no object. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define __iomem
#define ENOMEM 12
#define EBUSY 16
#define PAGE_SIZE 4096UL
#define SZ_64 64
#define ALIGN(x, a) (((x) + (a) - 1) / (a) * (a))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define ERR_PTR(error) ((void *)(long)(error))
#define PTR_ERR(p) ((int)(long)(p))
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define dev_dbg(dev, ...) ((void)(dev))

struct pci_dev {
    int unused;
};
struct drm_device {
    struct pci_dev *dev;
};
struct drm_psb_private {
    struct drm_device dev;
    u32 stolen_base;
    u8 __iomem *vram_addr;
    unsigned long vram_stolen_size;
    struct {
        u32 stolen_size;
    } gtt;
};
#define to_drm_psb_private(d) ((struct drm_psb_private *)(d))
#define to_pci_dev(d) (d)
struct drm_gem_object {
    size_t size;
};
struct psb_gem_object {
    struct drm_gem_object base;
    u32 offset;
};
struct drm_framebuffer {
    u32 width, height;
};
struct drm_client_buffer {
    struct drm_framebuffer *fb;
};
struct drm_file {
    int unused;
};
struct drm_client_dev {
    struct drm_file *file;
};
struct fb_ops {
    int unused;
};
struct fb_info {
    const struct fb_ops *fbops;
    struct {
        unsigned long smem_start, mmio_start;
        u32 smem_len, mmio_len;
        u16 ypanstep, ywrapstep;
    } fix;
    u8 __iomem *screen_base;
    unsigned long screen_size;
    bool skip_vt_switch;
    struct {
        struct {
            unsigned long base, size;
        } ranges[1];
    } *apertures;
};
struct drm_fb_helper {
    struct drm_device *dev;
    struct drm_client_dev client;
    struct drm_client_buffer *buffer;
    struct drm_framebuffer *fb;
    struct fb_info *info;
};
struct drm_fb_helper_surface_size {
    u32 surface_width, surface_height, surface_bpp, surface_depth;
};

/* Stolen memory behind the driver's mapping, whose first FIRST bytes others have. */
#define STOLEN_BASE 0x7f800000U
static u8 stolen[64 * 4096];
static u32 first;
static struct pci_dev gpu;
static struct drm_psb_private priv = {
    .dev = {.dev = &gpu},
    .stolen_base = STOLEN_BASE,
    .vram_addr = stolen,
    .vram_stolen_size = sizeof(stolen),
    .gtt = {.stolen_size = sizeof(stolen)},
};
static struct psb_gem_object console;
static int references; /* the console object's */
static bool framebuffer_fails;
static struct drm_framebuffer framebuffer;

static struct psb_gem_object *psb_gem_create(struct drm_device *dev, u64 size, const char *name,
                                             bool from_stolen, u32 align)
{
    assert(dev == &priv.dev && name && from_stolen && align == PAGE_SIZE && !references);
    if (first + size > sizeof(stolen))
        return ERR_PTR(-EBUSY);
    console = (struct psb_gem_object){{size}, first};
    references = 1;
    return &console;
}
static void drm_gem_object_put(struct drm_gem_object *obj)
{
    assert(obj == &console.base && references-- > 0);
}
static struct drm_framebuffer *framebuffer_over(struct drm_gem_object *obj, u32 width, u32 height,
                                                u32 pitch)
{
    assert(obj == &console.base && (u64)pitch * height <= obj->size);
    if (framebuffer_fails)
        return ERR_PTR(-ENOMEM);
    references++;
    framebuffer = (struct drm_framebuffer){width, height};
    return &framebuffer;
}
#define drm_mode_legacy_fb_format(bpp, depth) ((void)(depth), (bpp))
#define gma_sleep_supported(dev) ((void)(dev), true)
#define pci_resource_start(pdev, bar) ((void)(pdev), 0xfdf00000UL)
#define pci_resource_len(pdev, bar) ((void)(pdev), 0x80000U)
#define drm_fb_helper_fill_info(info, helper, sizes) ((void)(info), (void)(helper), (void)(sizes))
static struct fb_info fbdev;
#if LINUX_SERIES == 601
static const struct fb_ops psbfb_unaccel_ops;
struct drm_mode_fb_cmd2 {
    u32 width, height, pixel_format, pitches[4];
};
#define drm_format_info(fourcc) (fourcc)
static struct drm_framebuffer *psb_framebuffer_create(struct drm_device *dev, u32 format,
                                                      const struct drm_mode_fb_cmd2 *cmd,
                                                      struct drm_gem_object *obj)
{
    assert(dev == &priv.dev && format && format == cmd->pixel_format);
    return framebuffer_over(obj, cmd->width, cmd->height, cmd->pitches[0]);
}
static struct fb_info *drm_fb_helper_alloc_fbi(struct drm_fb_helper *helper)
{
    assert(helper->dev == &priv.dev);
    return &fbdev;
}
#define probe psbfb_probe
#else
static const struct fb_ops psb_fbdev_fb_ops;
#define drm_format_info(fourcc) (fourcc)
#define drm_format_info_min_pitch(format, plane, width) ((format) / 8 * (width))
#define fb_memset_io(at, value, size) memset(at, value, size)
static int psb_fbdev_fb_create(struct drm_fb_helper *helper, struct drm_gem_object *obj, u32 width,
                               u32 height, u32 fourcc, u32 pitch)
{
    assert(helper->dev == &priv.dev && fourcc);
    helper->fb = framebuffer_over(obj, width, height, pitch);
    return IS_ERR(helper->fb) ? PTR_ERR(helper->fb) : 0;
}
#define probe psb_fbdev_driver_fbdev_probe
#endif
#include "console-memory.current.inc"

int main(void)
{
    static const u32 taken[] = {0, 2 * 4 * 4096};

    for (size_t i = 0; i < sizeof(taken) / sizeof(taken[0]); i++) {
        struct drm_fb_helper helper = {.dev = &priv.dev, .info = &fbdev};
        struct drm_fb_helper_surface_size sizes = {160, 100, 32, 24};
        const size_t size = 16 * 4096;
        __typeof__(*fbdev.apertures) apertures = {{{0}}};

        fbdev = (struct fb_info){.apertures = (void *)&apertures};
        first = taken[i];
        memset(stolen, 0xa5, sizeof(stolen));
        assert(!probe(&helper, &sizes) && helper.fb == &framebuffer && references == 1);
        assert(fbdev.fix.smem_start == STOLEN_BASE + taken[i] && fbdev.fix.smem_len == size);
        assert(fbdev.screen_base == stolen + taken[i] && fbdev.screen_size == size);
        /* The console starts black and its neighbours keep their content. */
        for (size_t at = 0; at < sizeof(stolen); at++)
            assert(stolen[at] == (at >= taken[i] && at < taken[i] + size ? 0 : 0xa5));
        references = 0;

        framebuffer_fails = true;
        assert(probe(&helper, &sizes) == -ENOMEM && !references);
        framebuffer_fails = false;
    }
    puts("console memory PASS");
    return 0;
}
