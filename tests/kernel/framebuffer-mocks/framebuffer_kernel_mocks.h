// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `framebuffer` host suite's CPU stand-ins for the kernel calls of
 * poulsback_framebuffer.c: allocation that can fail on request, counted GEM references, a
 * framebuffer registration that can be refused, and a display workqueue that records the
 * work queued instead of running it. */
#ifndef FRAMEBUFFER_KERNEL_MOCKS_H
#define FRAMEBUFFER_KERNEL_MOCKS_H
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t resource_size_t;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define smp_load_acquire(p) (*(p))
#define GFP_KERNEL 0
#define SZ_256K 0x40000
#define SZ_32M 0x2000000

static inline void *ERR_PTR(long error)
{
    return (void *)(intptr_t)error;
}
static inline long PTR_ERR(const void *p)
{
    return (long)(intptr_t)p;
}
static inline bool IS_ERR(const void *p)
{
    return (uintptr_t)p >= (uintptr_t)-4095;
}

struct resource {
    resource_size_t start, end;
};
struct mutex {
    bool held;
};

/* kzalloc fails when mock_alloc_fail is set; every allocation is counted until freed. */
static bool mock_alloc_fail;
static int mock_allocs;
static inline void *kzalloc(size_t size, int gfp)
{
    (void)gfp;
    if (mock_alloc_fail)
        return NULL;
    mock_allocs++;
    return calloc(1, size);
}
static inline void kfree(const void *p)
{
    if (p)
        mock_allocs--;
    free((void *)p);
}

typedef struct {
    int counter;
} atomic_t;
static inline void atomic_inc(atomic_t *a)
{
    a->counter++;
}
static inline int atomic_read(const atomic_t *a)
{
    return a->counter;
}

/* A queued work item is recorded with its delay (jiffies are milliseconds here); the
 * test runs it. */
struct work_struct {
    void (*func)(struct work_struct *work);
};
struct delayed_work {
    struct work_struct work;
};
#define INIT_DELAYED_WORK(w, f) ((w)->work.func = (f))
static inline struct delayed_work *to_delayed_work(struct work_struct *work)
{
    return container_of(work, struct delayed_work, work);
}
struct workqueue_struct {
    struct delayed_work *queued;
    unsigned long delay;
    int count;
};
static inline bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *work,
                                      unsigned long delay)
{
    wq->queued = work;
    wq->delay = delay;
    wq->count++;
    return true;
}
static inline unsigned long msecs_to_jiffies(unsigned int ms)
{
    return ms;
}

#define fourcc_code(a, b, c, d) ((u32)(a) | ((u32)(b) << 8) | ((u32)(c) << 16) | ((u32)(d) << 24))
#define DRM_FORMAT_XRGB8888 fourcc_code('X', 'R', '2', '4')
#define DRM_FORMAT_ARGB8888 fourcc_code('A', 'R', '2', '4')
#define DRM_MODE_FB_INTERLACED (1 << 0)
#define DRM_MODE_FB_MODIFIERS (1 << 1)
#define DRM_FORMAT_RGB565 fourcc_code('R', 'G', '1', '6')
#define DRM_FORMAT_NV12 fourcc_code('N', 'V', '1', '2')
#define DRM_FORMAT_YUV420 fourcc_code('Y', 'U', '1', '2')
#define DRM_FORMAT_YVU420 fourcc_code('Y', 'V', '1', '2')
#define DRM_FORMAT_YUYV fourcc_code('Y', 'U', 'Y', 'V')
#define DRM_FORMAT_UYVY fourcc_code('U', 'Y', 'V', 'Y')

/* event_lock counts holders: the suite checks it is free again. */
struct drm_device {
    int event_lock;
};
#define spin_lock_irqsave(lock, flags) ((void)(flags), (*(lock))++)
#define spin_unlock_irqrestore(lock, flags) ((void)(flags), (*(lock))--)
struct drm_file;
/* The suite's own poulsback_bo_is_scanout, poulsback_bo_is_display_source and
 * poulsback_bo_is_object read the flags. */
struct drm_gem_object {
    size_t size;
    int refs;
    bool scanout, poulsback, wc;
};
static inline void drm_gem_object_get(struct drm_gem_object *obj)
{
    obj->refs++;
}
static inline void drm_gem_object_put(struct drm_gem_object *obj)
{
    obj->refs--;
}

struct drm_format_info {
    u32 format;
    u8 cpp[4];
};
struct drm_mode_fb_cmd2 {
    u32 fb_id, width, height, pixel_format, flags;
    u32 handles[4], pitches[4], offsets[4];
    u64 modifier[4];
};
struct drm_framebuffer;
struct drm_framebuffer_funcs {
    void (*destroy)(struct drm_framebuffer *fb);
    int (*create_handle)(struct drm_framebuffer *fb, struct drm_file *file, unsigned int *handle);
};
struct drm_framebuffer {
    struct drm_device *dev;
    const struct drm_framebuffer_funcs *funcs;
    const struct drm_format_info *format;
    u32 width, height, pitches[4], offsets[4];
    u64 modifier;
    struct drm_gem_object *obj[4];
};

/* drm_framebuffer_init returns mock_fb_init_error when set; registrations and cleanups
 * are counted. */
static int mock_fb_init_error, mock_fb_inits, mock_fb_cleanups, mock_errors;
static inline int drm_framebuffer_init(struct drm_device *dev, struct drm_framebuffer *fb,
                                       const struct drm_framebuffer_funcs *funcs)
{
    if (mock_fb_init_error)
        return mock_fb_init_error;
    fb->dev = dev;
    fb->funcs = funcs;
    mock_fb_inits++;
    return 0;
}
static inline void drm_framebuffer_cleanup(struct drm_framebuffer *fb)
{
    (void)fb;
    mock_fb_cleanups++;
}
static const struct drm_format_info mock_formats[] = {
    {DRM_FORMAT_XRGB8888, {4}},
    {DRM_FORMAT_ARGB8888, {4}},
};
/* The command's layout into the framebuffer, as DRM's helper copies it. */
static inline void drm_helper_mode_fill_fb_struct(struct drm_device *dev,
                                                  struct drm_framebuffer *fb,
                                                  const struct drm_mode_fb_cmd2 *cmd)
{
    size_t i;
    fb->dev = dev;
    fb->format = NULL;
    for (i = 0; i < ARRAY_SIZE(mock_formats); i++)
        if (mock_formats[i].format == cmd->pixel_format)
            fb->format = &mock_formats[i];
    fb->width = cmd->width;
    fb->height = cmd->height;
    for (i = 0; i < 4; i++) {
        fb->pitches[i] = cmd->pitches[i];
        fb->offsets[i] = cmd->offsets[i];
    }
    fb->modifier = cmd->modifier[0];
}
static inline int drm_gem_fb_create_handle(struct drm_framebuffer *fb, struct drm_file *file,
                                           unsigned int *handle)
{
    (void)fb, (void)file;
    *handle = 0;
    return 0;
}
static inline void drm_err(const struct drm_device *dev, const char *format, ...)
{
    (void)dev, (void)format;
    mock_errors++;
}

/* gma500's device: the DRM device inside the driver's private state. */
struct drm_psb_private {
    struct drm_device dev;
    struct workqueue_struct *poulsback_display_wq;
    unsigned int poulsback_display_users;
};
static inline struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
    return container_of(dev, struct drm_psb_private, dev);
}
/* gma500's power.c: the display user a pending retirement holds ends here. */
static int mock_put_underflows;
static inline void gma_display_put(struct drm_device *dev)
{
    struct drm_psb_private *p = to_drm_psb_private(dev);
    if (p->poulsback_display_users)
        p->poulsback_display_users--;
    else
        mock_put_underflows++;
}
#endif
