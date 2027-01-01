// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The driver's entry points, DRI3 and pixmap BOs (docs/internals/xorg.md). */
#include "poulsback_drv.h"
#include "poulsback_render.h"
#include "poulsback_video.h"
#include "poulsback_gpu_caps.h"
#include "../../include/uapi/poulsback/poulsback_bo_uapi.h"
#include "../../include/uapi/poulsback/poulsback_exec_uapi.h"
#include "xf86_OSproc.h"
#include "xf86platformBus.h"
#include "dix.h"
#include "dri2.h"
#include "xf86Crtc.h"
#include "xf86Modes.h"
#include "dri3.h"
#include "exa.h"
#include "fb.h"
#include "micmap.h"
#include "mipointer.h"
#include "misyncshm.h"
#include "present.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define POULSBACK_DRIVER_NAME "poulsback"
#define POULSBACK_VERSION 1

enum { OPTION_KMSDEV };
static const OptionInfoRec options[] = {
    {OPTION_KMSDEV, "kmsdev", OPTV_STRING, {0}, FALSE},
    {-1, NULL, OPTV_NONE, {0}, FALSE},
};

static void Identify(int flags)
{
    (void)flags;
    xf86Msg(X_INFO, "%s: driver for poulsback (SGX535 and SGX545) KMS devices\n", POULSBACK_NAME);
}

static const OptionInfoRec *AvailableOptions(int chipid, int busid)
{
    (void)chipid;
    (void)busid;
    return options;
}

static Bool DriverFunc(ScrnInfoPtr scrn, xorgDriverFuncOp op, void *data)
{
    (void)scrn;
    if (op == GET_REQUIRED_HW_INTERFACES) {
        *(xorgHWFlags *)data = 0; /* X opens and owns its VT */
        return TRUE;
    }
    return op == SUPPORTS_SERVER_FDS;
}

static Bool open_device(struct poulsback *pb, struct xf86_platform_device *dev)
{
    const char *path = xf86_get_platform_device_attrib(dev, ODEV_ATTRIB_PATH);
    pb->server_fd = (dev->flags & XF86_PDEV_SERVER_FD) != 0;
    errno = ENODEV; /* a server fd of -1 sets no errno */
    pb->fd = pb->server_fd ? xf86_get_platform_device_int_attrib(dev, ODEV_ATTRIB_FD, -1)
                           : open(path, O_RDWR | O_CLOEXEC);
    if (pb->fd < 0)
        return FALSE;
    pb->card_node = xnfstrdup(path);
    pb->render_node = drmGetRenderDeviceNameFromFd(pb->fd);
    return TRUE;
}

/* The server closes its own fd. */
static void close_device(struct poulsback *pb)
{
    if (pb->fd >= 0 && !pb->server_fd)
        close(pb->fd);
    free(pb->card_node);
    free(pb->render_node);
    free(pb);
}

/* NULL when the kernel runs an engine on a core that this driver knows (poulsback_gpu_caps), speaks
 * the DDX's buffer uAPI (DISPLAY_INFO refuses another layout or none with EINVAL) and has a CRTC and
 * a connector; else why not. Sets PB's core and twod. */
static const char *device_refusal(struct poulsback *pb)
{
    struct poulsback_display_info info = {.abi = POULSBACK_BO_ABI};
    drmModeResPtr res;
    Bool has_outputs;
    uint32_t caps;
    const int unknown = poulsback_gpu_caps(pb->fd, &pb->core, &caps);
    if (unknown)
        return unknown == -EOPNOTSUPP ? "this driver cannot draw with its GPU"
                                      : "its kernel does not name its GPU";
    pb->twod = (caps & POULSBACK_GPU_CAP_2D) != 0;
    if (drmIoctl(pb->fd, DRM_IOCTL_PB_DISPLAY_INFO, &info))
        return "its kernel's buffer uAPI is not the one this driver speaks";
    res = drmModeGetResources(pb->fd);
    has_outputs = res && res->count_crtcs > 0 && res->count_connectors > 0;
    drmModeFreeResources(res);
    return has_outputs ? NULL : "it has no display resources";
}

static Bool PreInit(ScrnInfoPtr scrn, int flags)
{
    struct poulsback *pb = pb_of(scrn);
    rgb zeros = {0, 0, 0};
    Gamma no_gamma = {0.0, 0.0, 0.0};
    if (flags & PROBE_DETECT)
        return FALSE;
    scrn->monitor = scrn->confScreen->monitor; /* for xf86SetGamma */
    if (!xf86SetDepthBpp(scrn, 24, 0, 0, Support32bppFb) || scrn->depth != 24 ||
        scrn->bitsPerPixel != 32) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "depth 24 / 32 bpp only\n");
        return FALSE;
    }
    xf86PrintDepthBpp(scrn);
    /* xf86CollectOptions reads scrn->monitor and scrn->display (set by xf86SetDepthBpp). */
    poulsback_dri2_pre_init(scrn);
    if (!xf86SetWeight(scrn, zeros, zeros) || !xf86SetDefaultVisual(scrn, -1) ||
        !xf86SetGamma(scrn, no_gamma))
        return FALSE;
    if (!poulsback_display_pre_init(scrn, pb))
        return FALSE;
    scrn->currentMode = scrn->modes;
    scrn->displayWidth = scrn->virtualX; /* ScreenInit uses the front's pitch */
    scrn->progClock = TRUE;
    scrn->rgbBits = 8;
    xf86SetDpi(scrn, 0, 0);
    return xf86LoadSubModule(scrn, "fb") && xf86LoadSubModule(scrn, "exa");
}

static void gem_close(void *owner, uint32_t handle)
{
    struct drm_gem_close close_bo = {.handle = handle};
    drmIoctl(((struct poulsback *)owner)->fd, DRM_IOCTL_GEM_CLOSE, &close_bo);
}

/* Maps the new BO for the CPU; NULL, and no handle left, on failure. */
static void *bo_create_map(struct poulsback *pb, struct poulsback_bo_create *create)
{
    void *map;
    if (drmIoctl(pb->fd, DRM_IOCTL_PB_BO_CREATE, create))
        return NULL;
    map = mmap(NULL, (size_t)create->size, PROT_READ | PROT_WRITE, MAP_SHARED, pb->fd,
               (off_t)create->mmap_offset);
    if (map == MAP_FAILED) {
        const int err = errno; /* the caller reads why */
        gem_close(pb, create->handle);
        errno = err;
        return NULL;
    }
    return map;
}

uint32_t poulsback_front_pitch(int width)
{
    uint32_t pitch = ((uint32_t)width * 4 + 127) & ~127u;
    return pitch;
}

Bool poulsback_front_create(struct poulsback *pb, int width, int height,
                            struct poulsback_front *front)
{
    uint32_t pitch = poulsback_front_pitch(width);
    struct poulsback_bo_create create = {.abi = POULSBACK_BO_ABI,
                                         .flags = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC,
                                         .bo_class = POULSBACK_BO_CLASS_2D,
                                         .size = (uint64_t)pitch * (uint32_t)height};
    memset(front, 0, sizeof(*front));
    front->map = bo_create_map(pb, &create);
    if (!front->map)
        return FALSE;
    front->handle = create.handle;
    front->gpu_va = create.gpu_va;
    front->pitch = pitch;
    front->size = (size_t)create.size;
    return TRUE;
}

Bool poulsback_front_add_fb(struct poulsback *pb, int width, int height,
                            struct poulsback_front *front, uint32_t pipe)
{
    uint32_t handles[4] = {front->handle}, pitches[4] = {front->pitch}, offsets[4] = {0};
    if (drmModeAddFB2(pb->fd, (uint32_t)width, (uint32_t)height, DRM_FORMAT_XRGB8888, handles,
                      pitches, offsets, &front->fb[pipe], 0)) {
        front->fb[pipe] = 0;
        return FALSE;
    }
    return TRUE;
}

static void remove_fbs(struct poulsback *pb, uint32_t *fb)
{
    for (int i = 0; i < POULSBACK_PIPES; i++)
        if (fb[i])
            drmModeRmFB(pb->fd, fb[i]);
    memset(fb, 0, sizeof(uint32_t) * POULSBACK_PIPES);
}

void poulsback_front_release(struct poulsback *pb, struct poulsback_front *front)
{
    remove_fbs(pb, front->fb);
    if (front->map)
        munmap(front->map, front->size);
    /* An exported front's handle is listed (list_handle). */
    if (front->handle && !poulsback_handles_release(&pb->handles, front->handle))
        gem_close(pb, front->handle);
    memset(front, 0, sizeof(*front));
}

/* The kernel imports only its own BOs. Once a loss holds X's address space it gives X no handle for a
 * new one (EIO): the pixmap then has none (0) and lives on the client's mapping, which is all that X
 * needs without the GPU. */
static Bool import_handle(struct poulsback *pb, int fd, uint32_t *handle, uint32_t *flags,
                          uint32_t *bo_class, uint64_t *gpu_va)
{
    struct poulsback_bo_info info = {.abi = POULSBACK_BO_ABI};
    if (drmPrimeFDToHandle(pb->fd, fd, handle)) {
        if (errno != EIO)
            return FALSE;
        if (!pb->lost)
            poulsback_exa_lost(pb, EIO);
        *handle = *flags = *bo_class = 0;
        *gpu_va = 0;
        return TRUE;
    }
    if (!poulsback_handles_ref(&pb->handles, *handle)) {
        gem_close(pb, *handle);
        return FALSE;
    }
    info.handle = *handle;
    if (drmIoctl(pb->fd, DRM_IOCTL_PB_BO_INFO, &info)) {
        poulsback_handles_release(&pb->handles, *handle);
        return FALSE;
    }
    *flags = info.flags;
    *bo_class = info.bo_class;
    *gpu_va = info.gpu_va;
    return TRUE;
}

Bool poulsback_pixmap_create_bo(struct poulsback *pb, struct poulsback_pixmap *priv, size_t size,
                                uint32_t flags)
{
    struct poulsback_bo_create create = {
        .abi = POULSBACK_BO_ABI, .flags = flags, .bo_class = POULSBACK_BO_CLASS_2D, .size = size};
    struct poulsback_cached_bo kept;
    if (!flags &&
        poulsback_bo_cache_take(&pb->bo_cache, size, (uint32_t)GetTimeInMillis(), &kept)) {
        create.handle = kept.handle;
        create.size = kept.size;
        create.gpu_va = kept.gpu_va;
        priv->map = kept.map;
    } else {
        priv->map = bo_create_map(pb, &create);
        if (!priv->map)
            return FALSE;
        /* The kernel makes whole pages and returns the asked size unchanged. A kept BO serves any
         * size of its page count, so its size is its pages. */
        create.size = (create.size + 4095u) & ~(uint64_t)4095u;
        poulsback_bo_cache_created(&pb->bo_cache, (size_t)create.size);
    }
    priv->size = (size_t)create.size;
    priv->handle = create.handle;
    priv->gpu_va = create.gpu_va;
    priv->flags = flags & ~POULSBACK_BO_NO_WAIT;
    priv->bo_class = POULSBACK_BO_CLASS_2D;
    return TRUE;
}

void poulsback_pixmap_release_bo(struct poulsback *pb, struct poulsback_pixmap *priv)
{
    if (poulsback_fb_any(priv->fb)) {
        remove_fbs(pb, priv->fb);
        xorg_list_del(&priv->scanout);
    }
    munmap(priv->map, priv->size);
    poulsback_bo_cache_freed(&pb->bo_cache, priv->size);
    if (priv->fd >= 0)
        close(priv->fd);
    if (priv->listed)
        poulsback_handles_release(&pb->handles, priv->handle);
    else if (priv->handle)
        gem_close(pb, priv->handle);
    priv->map = NULL;
    priv->listed = FALSE;
    priv->fd = -1;
    priv->gpu_va = 0;
}

void poulsback_pixmap_recycle_bo(struct poulsback *pb, struct poulsback_pixmap *priv)
{
    if (priv->overlay_fb) /* a VA surface's on the overlay plane */
        poulsback_video_forget(pb, priv);
    const struct poulsback_cached_bo bo = {priv->handle, priv->map, priv->size, priv->gpu_va, 0};
    unsigned held = (priv->shared || priv->listed ? POULSBACK_BO_HELD_CLIENT : 0u) |
                    (poulsback_fb_any(priv->fb) || priv->flags ? POULSBACK_BO_HELD_SCANOUT : 0u) |
                    (pb->closing ? POULSBACK_BO_HELD_CLOSING : 0u);
    /* A done fence does not say that the job succeeded: a held job's BO must not be reused. This
     * reads X's 2D context only. A held Render job's BO, or any job's on a GPU without a 2D core,
     * can come back while the lost GPU may still write it, but only after a HOLD, which ends in a
     * reboot; the worst is wrong pixels in a new pixmap. */
    if (!held && priv->pending && priv->fd >= 0) {
        struct pollfd idle = {.fd = priv->fd, .events = POLLOUT};
        if (poll(&idle, 1, 0) == 1 && (idle.revents & POLLOUT) && !poulsback_exa_jobs_failed(pb))
            priv->pending = FALSE;
    }
    held |= priv->queued || priv->pending ? POULSBACK_BO_HELD_GPU : 0u;
    if (poulsback_bo_cache_put(&pb->bo_cache, &bo, held, (uint32_t)GetTimeInMillis())) {
        if (priv->fd >= 0) /* the cache keeps X's handle and map only */
            close(priv->fd);
        priv->fd = -1;
        priv->map = NULL;
    } else
        poulsback_pixmap_release_bo(pb, priv);
}

static void free_kept_bo(void *owner, const struct poulsback_cached_bo *bo)
{
    munmap(bo->map, bo->size);
    gem_close(owner, bo->handle);
}

static int dri3_open_client(ClientPtr client, ScreenPtr screen, RRProviderPtr provider, int *out)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(screen));
    int fd;
    (void)client;
    (void)provider;
    fd = pb->render_node ? open(pb->render_node, O_RDWR | O_CLOEXEC) : -1;
    if (fd < 0)
        return BadAlloc;
    *out = fd;
    return Success;
}

static PixmapPtr dri3_pixmap_from_fds(ScreenPtr screen, CARD8 num_fds, const int *fds, CARD16 width,
                                      CARD16 height, const CARD32 *strides, const CARD32 *offsets,
                                      CARD8 depth, CARD8 bpp, CARD64 modifier)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(screen));
    struct poulsback_pixmap *priv;
    PixmapPtr pixmap;
    uint32_t handle, flags, bo_class;
    uint64_t gpu_va;
    off_t size;
    void *map;
    /* CPU accesses address rows of the client's stride inside the mapping, so the rows must fit the
     * BO, in 64 bits: their product can pass 4 GiB. */
    if (num_fds != 1 || bpp != 32 || (depth != 24 && depth != 32) || offsets[0] ||
        (modifier != DRM_FORMAT_MOD_INVALID && modifier != DRM_FORMAT_MOD_LINEAR) ||
        strides[0] < (CARD32)width * 4u || strides[0] > INT32_MAX || !width || !height)
        return NULL;
    size = lseek(fds[0], 0, SEEK_END);
    if (size < 0 || (uint64_t)strides[0] * height > (uint64_t)size ||
        !import_handle(pb, fds[0], &handle, &flags, &bo_class, &gpu_va))
        return NULL;
    map = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
    if (map == MAP_FAILED) {
        xf86Msg(X_WARNING, "%s: dri3 pixmap %ux%u: mmap: %s\n", POULSBACK_NAME, width, height,
                strerror(errno));
        poulsback_handles_release(&pb->handles, handle);
        return NULL;
    }
    /* The pixmap owns the BO from here: destroying it releases the mapping and the handle. */
    pixmap = screen->CreatePixmap(screen, 0, 0, depth, 0);
    priv = pixmap ? exaGetPixmapDriverPrivate(pixmap) : NULL;
    if (!priv) {
        if (pixmap)
            dixDestroyPixmap(pixmap, 0);
        munmap(map, (size_t)size);
        poulsback_handles_release(&pb->handles, handle);
        return NULL;
    }
    priv->map = map;
    priv->size = (size_t)size;
    priv->handle = handle;
    priv->listed = handle != 0;
    priv->gpu_va = gpu_va;
    priv->flags = flags;
    priv->bo_class = bo_class;
    priv->shared = TRUE;
    /* The server closes the request's fd. */
    priv->fd = fcntl(fds[0], F_DUPFD_CLOEXEC, 0);
    if (priv->fd < 0)
        xf86Msg(X_WARNING, "%s: dri3 pixmap %ux%u: dup: %s\n", POULSBACK_NAME, width, height,
                strerror(errno));
    if (priv->fd < 0 ||
        !screen->ModifyPixmapHeader(pixmap, width, height, depth, bpp, (int)strides[0], NULL)) {
        dixDestroyPixmap(pixmap, 0);
        return NULL;
    }
    return pixmap;
}

static PixmapPtr dri3_pixmap_from_fd(ScreenPtr screen, int fd, CARD16 width, CARD16 height,
                                     CARD16 stride, CARD8 depth, CARD8 bpp)
{
    CARD32 strides[1] = {stride}, offsets[1] = {0};
    return dri3_pixmap_from_fds(screen, 1, &fd, width, height, strides, offsets, depth, bpp,
                                DRM_FORMAT_MOD_INVALID);
}

/* Lists the handle of one of X's own BOs at its first export: a client's re-import of the fd gives
 * the same GEM handle in X's file, and must take a reference instead of closing X's BO with its
 * pixmap. An import without a handle has none to list. */
static Bool list_handle(struct poulsback *pb, struct poulsback_pixmap *priv)
{
    if (priv->listed || !priv->handle)
        return TRUE;
    if (!poulsback_handles_ref(&pb->handles, priv->handle))
        return FALSE;
    priv->listed = TRUE;
    return TRUE;
}

static int dri3_fds_from_pixmap(ScreenPtr screen, PixmapPtr pixmap, int *fds, uint32_t *strides,
                                uint32_t *offsets, uint64_t *modifier)
{
    /* The dma-buf X keeps for an exported BO makes its later CPU accesses wait for the client's
     * jobs. A pixmap in system memory has none to give. */
    struct poulsback *pb = pb_of(xf86ScreenToScrn(screen));
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    int fd = -1;
    if (!priv || !priv->map || !list_handle(pb, priv))
        return 0;
    poulsback_exa_settle(pixmap); /* the client reads the BO itself */
    if (priv->fd < 0 && drmPrimeHandleToFD(pb->fd, priv->handle, DRM_CLOEXEC | DRM_RDWR, &priv->fd))
        priv->fd = -1;
    if (priv->fd >= 0)
        fd = fcntl(priv->fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return 0;
    priv->shared = TRUE;
    fds[0] = fd;
    strides[0] = (uint32_t)pixmap->devKind;
    offsets[0] = 0;
    *modifier = DRM_FORMAT_MOD_LINEAR;
    return 1;
}

static int dri3_fd_from_pixmap(ScreenPtr screen, PixmapPtr pixmap, CARD16 *stride, CARD32 *size)
{
    int fds[1];
    uint32_t strides[1], offsets[1];
    uint64_t modifier;
    if (dri3_fds_from_pixmap(screen, pixmap, fds, strides, offsets, &modifier) != 1)
        return -1;
    if (strides[0] > 0xffff) {
        close(fds[0]);
        return -1;
    }
    *stride = (CARD16)strides[0];
    *size = strides[0] * pixmap->drawable.height;
    return fds[0];
}

/* LINEAR only. */
static const CARD32 dri3_formats[] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888};

static int dri3_get_formats(ScreenPtr screen, CARD32 *num_formats, CARD32 **formats)
{
    (void)screen;
    *formats = malloc(sizeof(dri3_formats));
    if (!*formats)
        return FALSE;
    memcpy(*formats, dri3_formats, sizeof(dri3_formats));
    *num_formats = ARRAY_SIZE(dri3_formats);
    return TRUE;
}

static int linear_only(uint32_t format, uint32_t *num, uint64_t **mods)
{
    *num = 0;
    *mods = NULL;
    if (format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888)
        return TRUE;
    *mods = malloc(sizeof(**mods));
    if (!*mods)
        return FALSE;
    **mods = DRM_FORMAT_MOD_LINEAR;
    *num = 1;
    return TRUE;
}

static int dri3_get_modifiers(ScreenPtr screen, uint32_t format, uint32_t *num, uint64_t **mods)
{
    (void)screen;
    return linear_only(format, num, mods);
}

/* As modesetting does: LINEAR where Present could flip the window, else the screen's list
 * applies. */
static int dri3_get_drawable_modifiers(DrawablePtr draw, uint32_t format, uint32_t *num,
                                       uint64_t **mods)
{
    if (draw->type != DRAWABLE_WINDOW || !poulsback_server_can_window_flip((WindowPtr)draw)) {
        *num = 0;
        *mods = NULL;
        return TRUE;
    }
    return linear_only(format, num, mods);
}

static const dri3_screen_info_rec dri3_info = {
    .version = 2,
    .pixmap_from_fd = dri3_pixmap_from_fd,
    .fd_from_pixmap = dri3_fd_from_pixmap,
    .open_client = dri3_open_client,
    .pixmap_from_fds = dri3_pixmap_from_fds,
    .fds_from_pixmap = dri3_fds_from_pixmap,
    .get_formats = dri3_get_formats,
    .get_modifiers = dri3_get_modifiers,
    .get_drawable_modifiers = dri3_get_drawable_modifiers,
};

uint32_t poulsback_pixmap_scanout(void *crtc, PixmapPtr pixmap)
{
    const xf86CrtcRec *x = crtc;
    struct poulsback *pb = pb_of(x->scrn);
    const uint32_t pipe = ((const struct poulsback_crtc *)x->driver_private)->index;
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    uint32_t handles[4] = {0}, pitches[4] = {pb->front.pitch}, offsets[4] = {0};
    if (!priv || !priv->map)
        return pb->flip_rej[6]++, 0;
    if (priv->front)
        return pb->flip_rej[7]++, 0;
    if (priv->fb_refused)
        return pb->flip_rej[9]++, 0;
    if (pixmap->drawable.width != pb->width || pixmap->drawable.height != pb->height)
        return pb->flip_rej[10]++, 0;
    if (pixmap->devKind != (int)pb->front.pitch)
        return pb->flip_rej[11]++, 0;
    if (pixmap->drawable.bitsPerPixel != 32 || pixmap->drawable.depth != 24)
        return pb->flip_rej[12]++, 0;
    /* X's own pixmap is in scanout memory only while it holds a client's recent pixels
     * (docs/internals/mesa/index.md); otherwise Present copies it. */
    const uint32_t now = poulsback_exa_now_ms();
    if (priv->promoted && poulsback_exa_demote_scanout(pb, pixmap, now))
        return pb->flip_rej[14]++, 0;
    if (!priv->flags && !priv->shared && !priv->listed && priv->bo_class == POULSBACK_BO_CLASS_2D &&
        !poulsback_exa_client_pixels(priv, now))
        return pb->flip_rej[14]++, 0;
    if (!(priv->flags & POULSBACK_BO_SCANOUT) && !poulsback_exa_promote_scanout(pb, pixmap))
        return pb->flip_rej[8]++, 0;
    if (priv->fb[pipe])
        return priv->fb[pipe];
    handles[0] = priv->handle; /* after the promotion, which changes it */
    const Bool in_list = poulsback_fb_any(priv->fb);
    if (drmModeAddFB2(pb->fd, pb->width, pb->height, DRM_FORMAT_XRGB8888, handles, pitches, offsets,
                      &priv->fb[pipe], 0)) {
        const int err = errno;
        priv->fb[pipe] = 0;
        priv->fb_refused = poulsback_scanout_refusal(err);
        pb->flip_rej[13]++;
        /* Each errno once. */
        if (!(pb->addfb_logged & (UINT64_C(1) << (err & 63)))) {
            pb->addfb_logged |= UINT64_C(1) << (err & 63);
            xf86Msg(X_WARNING,
                    "%s: AddFB2 refused a %dx%d pixmap (handle %u, pitch %u, flags 0x%x): %s\n",
                    POULSBACK_NAME, pixmap->drawable.width, pixmap->drawable.height, handles[0],
                    pitches[0], priv->flags, strerror(err));
        }
    } else if (!in_list) {
        xorg_list_add(&priv->scanout, &pb->scanouts);
    }
    return priv->fb[pipe];
}

/* After EXA's caches are gone. A handle left is a leaked reference, closed here: the next
 * generation starts an empty list. */
static void close_handles(struct poulsback *pb)
{
    const struct poulsback_handle_count count = poulsback_handles_finish(&pb->handles);
    char line[96];
    poulsback_handles_line(&count, line, sizeof(line));
    xf86Msg(count.left ? X_WARNING : X_INFO, "%s: %s\n", POULSBACK_NAME, line);
}

static Bool CloseScreen(ScreenPtr screen)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct poulsback *pb = pb_of(scrn);
    struct poulsback_pixmap *priv, *next;
    char line[320];
    Bool ret;
    pb->closing = TRUE;
    DRI2CloseScreen(screen);
    /* After EXA's close, whose last flush may be the first to meet the loss. */
    poulsback_exa_close_screen(screen, pb);
    poulsback_video_close(pb);
    pb->keep_front = pb->lost && poulsback_server_is_regenerating();
    poulsback_present_close_screen(pb);
    poulsback_display_close_screen(screen, pb);
    if (pb->keep_front) {
        xf86Msg(X_INFO, "%s: the regeneration after the GPU loss keeps the front\n",
                POULSBACK_NAME);
    } else {
        /* Only pixmaps of flips whose last event X did not read are left. */
        xorg_list_for_each_entry_safe(priv, next, &pb->scanouts, scanout)
            poulsback_pixmap_release_bo(pb, priv);
        poulsback_front_release(pb, &pb->front);
        poulsback_front_release(pb, &pb->kept);
    }
    if (!pb->server_fd)
        drmDropMaster(pb->fd);
    scrn->vtSema = FALSE;
    screen->CloseScreen = pb->close_screen;
    ret = screen->CloseScreen(screen);
    poulsback_exa_free(pb);
    poulsback_bo_cache_finish(&pb->bo_cache);
    poulsback_bo_cache_line(&pb->bo_cache, line, sizeof(line));
    xf86Msg(X_INFO, "%s: %s\n", POULSBACK_NAME, line);
    close_handles(pb);
    pb->closing = FALSE;
    return ret;
}

static Bool ScreenInit(ScreenPtr screen, int argc, char **argv)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct poulsback *pb = pb_of(scrn);
    VisualPtr visual;
    (void)argc;
    (void)argv;
    if (!pb->server_fd && drmSetMaster(pb->fd))
        xf86DrvMsg(scrn->scrnIndex, X_WARNING, "drmSetMaster: %s\n", strerror(errno));
    poulsback_handles_init(&pb->handles, gem_close, pb);
    poulsback_bo_cache_init(&pb->bo_cache, free_kept_bo, pb);
    xorg_list_init(&pb->scanouts);
    /* A front the last generation kept after the GPU's loss is the screen again. */
    if (!pb->front.handle &&
        !poulsback_front_create(pb, scrn->virtualX, scrn->virtualY, &pb->front)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "scanout buffer failed: %s\n", strerror(errno));
        return FALSE;
    }
    pb->width = scrn->virtualX;
    pb->height = scrn->virtualY;
    scrn->displayWidth = (int)(pb->front.pitch / 4);
    miClearVisualTypes();
    if (!miSetVisualTypes(scrn->depth, miGetDefaultVisualMask(scrn->depth), scrn->rgbBits,
                          scrn->defaultVisual) ||
        !miSetPixmapDepths() ||
        !fbScreenInit(screen, pb->front.map, scrn->virtualX, scrn->virtualY, scrn->xDpi, scrn->yDpi,
                      scrn->displayWidth, scrn->bitsPerPixel))
        return FALSE;
    for (visual = screen->visuals + screen->numVisuals; --visual >= screen->visuals;)
        if ((visual->class | DynamicClass) == DirectColor) {
            visual->offsetRed = scrn->offset.red;
            visual->offsetGreen = scrn->offset.green;
            visual->offsetBlue = scrn->offset.blue;
            visual->redMask = scrn->mask.red;
            visual->greenMask = scrn->mask.green;
            visual->blueMask = scrn->mask.blue;
        }
    if (!fbPictureInit(screen, NULL, 0))
        return FALSE;
    poulsback_render_capture_fb(pb, screen);
    if (!poulsback_exa_init(screen, pb))
        return FALSE;
    poulsback_video_screen_init(screen, pb);
    xf86SetBlackWhitePixels(screen);
    xf86SetBackingStore(screen);
    xf86SetSilkenMouse(screen);
    miDCInitialize(screen, xf86GetPointerScreenFuncs());
    if (!miCreateDefColormap(screen) || !poulsback_display_screen_init(screen, pb))
        return FALSE;
    screen->SaveScreen = xf86SaveScreen;
    pb->close_screen = screen->CloseScreen;
    screen->CloseScreen = CloseScreen;
    if (!miSyncShmScreenInit(screen) || !dri3_screen_init(screen, &dri3_info) ||
        !poulsback_present_screen_init(screen, pb) || !poulsback_dri2_screen_init(screen, pb)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "DRI3/Present/DRI2 setup failed\n");
        return FALSE;
    }
    poulsback_exa_sync_init(screen);
    xf86DrvMsg(scrn->scrnIndex, X_INFO, "EXA, DRI3 on %s, Present with flips, DRI2 on %s\n",
               pb->render_node ? pb->render_node : "(no render node)", pb->card_node);
    scrn->vtSema = TRUE;
    if (!xf86SetDesiredModes(scrn)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "mode set failed\n");
        return FALSE;
    }
    return TRUE;
}

static Bool EnterVT(ScrnInfoPtr scrn)
{
    if (!pb_of(scrn)->server_fd)
        drmSetMaster(pb_of(scrn)->fd);
    scrn->vtSema = TRUE;
    const Bool ok = xf86SetDesiredModes(scrn);
    poulsback_display_enter_vt(scrn);
    poulsback_video_enter_vt(pb_of(scrn)); /* before Xv's reput */
    return ok;
}

static void LeaveVT(ScrnInfoPtr scrn)
{
    xf86_hide_cursors(scrn);
    poulsback_display_leave_vt(scrn);
    poulsback_display_restore_console_gamma(scrn);
    scrn->vtSema = FALSE;
    if (!pb_of(scrn)->server_fd)
        drmDropMaster(pb_of(scrn)->fd);
}

static void FreeScreen(ScrnInfoPtr scrn)
{
    struct poulsback *pb = pb_of(scrn);
    if (!pb)
        return;
    close_device(pb);
    scrn->driverPrivate = NULL;
}

/* Claims the platform device the kernel's poulsback driver binds, which keeps modesetting, fbdev
 * and vesa off it. The device is checked before the claim: a refusal here offers it to the next
 * driver, where a PreInit failure would end the server with "no screens found". No GPU screens. */
static Bool PlatformProbe(DriverPtr drv, int entity, int flags, struct xf86_platform_device *dev,
                          intptr_t match_data)
{
    const char *kernel_driver = xf86_get_platform_device_attrib(dev, ODEV_ATTRIB_DRIVER);
    const char *refusal;
    struct poulsback *pb;
    ScrnInfoPtr scrn;
    (void)match_data;
    if ((flags & PLATFORM_PROBE_GPU_SCREEN) || !kernel_driver ||
        strcmp(kernel_driver, POULSBACK_DRIVER_NAME))
        return FALSE;
    pb = xnfcalloc(1, sizeof(*pb));
    refusal = open_device(pb, dev) ? device_refusal(pb) : strerror(errno);
    if (refusal) {
        xf86Msg(X_WARNING, "%s: not driving %s: %s; the next driver may\n", POULSBACK_NAME,
                xf86_get_platform_device_attrib(dev, ODEV_ATTRIB_PATH), refusal);
        close_device(pb);
        return FALSE;
    }
    scrn = xf86AllocateScreen(drv, 0);
    if (!scrn) {
        close_device(pb);
        return FALSE;
    }
    scrn->driverPrivate = pb;
    xf86AddEntityToScreen(scrn, entity);
    scrn->driverVersion = POULSBACK_VERSION;
    scrn->driverName = (char *)POULSBACK_NAME;
    scrn->name = (char *)"POULSBACK";
    scrn->PreInit = PreInit;
    scrn->ScreenInit = ScreenInit;
    scrn->EnterVT = EnterVT;
    scrn->LeaveVT = LeaveVT;
    scrn->FreeScreen = FreeScreen;
    scrn->SwitchMode = poulsback_display_switch_mode;
    scrn->AdjustFrame = poulsback_display_adjust_frame;
    return TRUE;
}

/* X offers a PCI-backed platform device only to drivers whose PCI table matches, so any
 * display-class device passes here: PlatformProbe goes by the kernel driver's name, and the
 * kernel's ID table stays the only list. */
static const struct pci_id_match display_class[] = {
    {PCI_MATCH_ANY, PCI_MATCH_ANY, PCI_MATCH_ANY, PCI_MATCH_ANY, 0x00030000, 0x00ff0000, 0},
    {0, 0, 0, 0, 0, 0, 0},
};

_X_EXPORT DriverRec POULSBACK = {
    .driverVersion = POULSBACK_VERSION,
    .driverName = POULSBACK_NAME,
    .Identify = Identify,
    .AvailableOptions = AvailableOptions,
    .driverFunc = DriverFunc,
    .supported_devices = display_class,
    .platformProbe = PlatformProbe,
};

static void *Setup(void *module, void *opts, int *errmaj, int *errmin)
{
    static Bool done;
    (void)opts;
    (void)errmin;
    if (done) {
        if (errmaj)
            *errmaj = LDR_ONCEONLY;
        return NULL;
    }
    if (!poulsback_server_check_runtime(errmaj))
        return NULL;
    done = TRUE;
    xf86AddDriver(&POULSBACK, module, HaveDriverFuncs);
    return (void *)1;
}

static XF86ModuleVersionInfo version = {
    POULSBACK_NAME,
    MODULEVENDORSTRING,
    MODINFOSTRING1,
    MODINFOSTRING2,
    XORG_VERSION_CURRENT,
    0,
    1,
    0,
    ABI_CLASS_VIDEODRV,
    ABI_VIDEODRV_VERSION,
    MOD_CLASS_VIDEODRV,
    {0, 0, 0, 0},
};

_X_EXPORT XF86ModuleData poulsbackModuleData = {&version, Setup, NULL};
