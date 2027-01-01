// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's PlatformProbe and PreInit (poulsback_drv.c, with poulsback_dri2.c's option step) on X
 * server stand-ins (xorg-mocks). The probe claims a device only when the kernel's poulsback driver
 * binds it, its buffer uAPI is this DDX's and it has display resources; any refusal returns FALSE
 * before a screen exists (the server then offers the device to the next driver) and leaves no fd of
 * its own open. A screen as the server hands it over on autoconfig (no xorg.conf: a Screen section
 * with a Monitor and no Display subsection) ends PreInit with GlxVendorLibrary "poulsback", and a
 * GlxVendorLibrary the configuration names ("mesa") stays. The stand-ins keep the server's order
 * constraints: xf86CollectOptions reads the screen's monitor, Screen section and Display
 * subsection, so it refuses a screen without them, and only xf86SetDepthBpp sets the Display (a
 * default one when the section has none). The device is the server's fd unless a case opens its
 * own node (/dev/null), and the KMS display pre-init is a seam. Also a destroyed pixmap's BO recycle (poulsback_pixmap_recycle_bo)
 * on a pipe standing in for its dma-buf, DRI3's size checks before an import, the steps of a
 * ScreenInit that nothing refuses, and CloseScreen's release of the pixmaps that flips left. CPU
 * only. */
#include "poulsback_drv.c"
#include "poulsback_dri2.c"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
/* A server or driver function no case reaches, and one that ScreenInit alone does. */
#define UNREACHED() (fprintf(stderr, "FAIL: %s called\n", __func__), exit(1))
static Bool starting;
#define SCREEN_INIT() (starting ? (void)0 : UNREACHED())
/* One that CloseScreen alone calls, noted in its order. */
static char *ended;
#define SCREEN_END(step) (ended ? (void)(*ended++ = (step)) : UNREACHED())

/* An option list as the server keeps it: name, value, next. */
struct _XF86OptionRec {
    const char *name, *value;
    struct _XF86OptionRec *next;
};

static XF86OptionPtr option_dup(XF86OptionPtr list, XF86OptionPtr tail)
{
    for (; list; list = list->next) {
        XF86OptionPtr copy = calloc(1, sizeof(*copy));
        CHECK(copy);
        copy->name = list->name;
        copy->value = list->value;
        copy->next = tail;
        tail = copy;
    }
    return tail;
}

/* The server's merge order: later sources first in the list, so xf86FindOptionValue sees them
 * first (a Display subsection overrides the Screen section, which overrides the Monitor). */
void xf86CollectOptions(ScrnInfoPtr s, XF86OptionPtr extra)
{
    CHECK(!extra);
    /* the server dereferences all three; a NULL one crashed Xorg on device (0xb0) */
    CHECK(s->monitor);
    CHECK(s->confScreen);
    CHECK(s->display);
    s->options = NULL;
    s->options = option_dup(s->monitor->options, s->options);
    s->options = option_dup(s->confScreen->options, s->options);
    s->options = option_dup(s->display->options, s->options);
}

const char *xf86FindOptionValue(XF86OptionPtr list, const char *name)
{
    for (; list; list = list->next)
        if (!strcasecmp(list->name, name))
            return list->value;
    return NULL;
}

XF86OptionPtr xf86AddNewOption(XF86OptionPtr head, const char *name, const char *value)
{
    XF86OptionPtr *link = &head;
    while (*link)
        link = &(*link)->next;
    *link = calloc(1, sizeof(**link));
    CHECK(*link);
    (*link)->name = name;
    (*link)->value = value;
    return head;
}

/* The platform device: by default the server's fd (logind or seatd) of a node the kernel's
 * poulsback driver binds; a case may change the driver, the fd or open its own node. */
static struct xf86_platform_device platform;
static const char *platform_driver, *platform_path;
static int server_fd, server_node = -1; /* server_node: the server's open fd (/dev/null) */

static void platform_reset(void)
{
    platform.flags = XF86_PDEV_SERVER_FD;
    platform_driver = "poulsback";
    platform_path = "/dev/dri/card0";
    server_fd = server_node;
}

const char *xf86_get_platform_device_attrib(struct xf86_platform_device *dev, int attrib)
{
    CHECK(dev == &platform);
    return attrib == ODEV_ATTRIB_PATH     ? platform_path
           : attrib == ODEV_ATTRIB_DRIVER ? platform_driver
                                          : NULL;
}

int xf86_get_platform_device_int_attrib(struct xf86_platform_device *dev, int attrib, int def)
{
    CHECK(dev == &platform && attrib == ODEV_ATTRIB_FD && (platform.flags & XF86_PDEV_SERVER_FD));
    (void)def;
    return server_fd;
}

char *drmGetRenderDeviceNameFromFd(int fd)
{
    CHECK(fd >= 0);
    return strdup("/dev/dri/renderD128");
}

/* The kernel's answers to the probe: GPU_INFO (gpu_info_errno EINVAL: a kernel without the query),
 * DISPLAY_INFO of the DDX's abi (0: this uAPI; EINVAL: another abi layout or no such query) and the
 * KMS resources (NULL: the call failed). The probe's fd, for the close checks. */
static int gpu_info_errno, display_info_errno, probe_fd, crtcs, connectors;
static unsigned gpu_caps, gpu_core;
static Bool no_resources;

drmModeResPtr drmModeGetResources(int fd)
{
    drmModeResPtr res;
    CHECK(fd == probe_fd);
    if (no_resources)
        return NULL;
    res = calloc(1, sizeof(*res));
    CHECK(res);
    res->count_crtcs = crtcs;
    res->count_connectors = connectors;
    return res;
}

void drmModeFreeResources(drmModeResPtr res)
{
    free(res);
}

void *xnfcalloc(size_t count, size_t size)
{
    void *p = calloc(count, size);
    CHECK(p);
    return p;
}

char *xnfstrdup(const char *s)
{
    char *p = strdup(s);
    CHECK(p);
    return p;
}

void xf86Msg(MessageType type, const char *format, ...)
{
    (void)type;
    (void)format;
}

void xf86DrvMsg(int index, MessageType type, const char *format, ...)
{
    va_list args;
    if (type != X_ERROR)
        return;
    va_start(args, format);
    fprintf(stderr, "X_ERROR (screen %d): ", index);
    vfprintf(stderr, format, args);
    va_end(args);
}

static DispRec default_display;

/* As the server's: depth 24 at 32 bpp, then the Screen section's Display subsection of that depth,
 * or a new default one when it has none (autoconfig). */
Bool xf86SetDepthBpp(ScrnInfoPtr s, int depth, int bpp, int fbbpp, int flags)
{
    CHECK(depth == 24 && !bpp && !fbbpp && (flags & Support32bppFb));
    CHECK(s->confScreen);
    s->depth = 24;
    s->bitsPerPixel = 32;
    for (int i = 0; i < s->confScreen->numdisplays; i++)
        if (s->confScreen->displays[i]->depth == 24 || s->confScreen->displays[i]->depth <= 0) {
            s->display = s->confScreen->displays[i];
            return TRUE;
        }
    default_display = (DispRec){.depth = 24, .fbbpp = 32};
    s->display = &default_display;
    return TRUE;
}

void xf86PrintDepthBpp(ScrnInfoPtr s)
{
    CHECK(s->display);
}

Bool xf86SetWeight(ScrnInfoPtr s, rgb weight, rgb mask)
{
    (void)s;
    (void)weight;
    (void)mask;
    return TRUE;
}

Bool xf86SetDefaultVisual(ScrnInfoPtr s, int visual)
{
    (void)visual;
    s->defaultVisual = 4; /* TrueColor */
    return TRUE;
}

Bool xf86SetGamma(ScrnInfoPtr s, Gamma gamma)
{
    (void)gamma;
    CHECK(s->monitor); /* the server reads monitor->gamma */
    return TRUE;
}

void xf86SetDpi(ScrnInfoPtr s, int x, int y)
{
    (void)x;
    (void)y;
    s->xDpi = s->yDpi = 96;
}

static int submodules;

void *xf86LoadSubModule(ScrnInfoPtr s, const char *name)
{
    (void)s;
    CHECK(!strcmp(name, "fb") || !strcmp(name, "exa"));
    submodules++;
    return &submodules;
}

/* The seam: poulsback_display.c's KMS pre-init, which names the outputs and modes. */
static DisplayModeRec mode;
static int display_pre_inits;

Bool poulsback_display_pre_init(ScrnInfoPtr s, struct poulsback *pb)
{
    CHECK(pb == s->driverPrivate && pb->fd == server_node && pb->server_fd);
    CHECK(s->depth == 24 && s->bitsPerPixel == 32);
    display_pre_inits++;
    s->modes = &mode;
    s->virtualX = 1024;
    s->virtualY = 600;
    return TRUE;
}

/* The recycle's clock, its BO closes and the BO creates (the kernel's BO is whole pages; it
 * leaves the asked size as it was, and the map is /dev/zero's at offset 0). */
static unsigned gem_closes, gem_creates;
uint32_t GetTimeInMillis(void)
{
    return 1000;
}
int drmIoctl(int fd, unsigned long request, void *arg)
{
    if (request == DRM_IOCTL_PB_GPU_INFO) {
        struct poulsback_gpu_info *info = arg;
        CHECK(info->abi == POULSBACK_GPU_INFO_ABI && !info->caps && !info->core_id);
        probe_fd = fd;
        errno = gpu_info_errno;
        info->caps = gpu_info_errno ? 0 : gpu_caps;
        info->core_id = gpu_info_errno ? 0 : gpu_core;
        return gpu_info_errno ? -1 : 0;
    }
    if (request == DRM_IOCTL_PB_DISPLAY_INFO) {
        const struct poulsback_display_info *info = arg;
        CHECK(info->abi == POULSBACK_BO_ABI && !info->width && !info->height && !info->stride);
        probe_fd = fd;
        errno = display_info_errno;
        return display_info_errno ? -1 : 0;
    }
    if (request == DRM_IOCTL_PB_BO_CREATE) {
        struct poulsback_bo_create *create = arg;
        create->handle = 40 + ++gem_creates;
        create->gpu_va = 0x10000000u + 0x10000u * gem_creates;
        create->mmap_offset = 0;
        return 0;
    }
    if (request != DRM_IOCTL_GEM_CLOSE)
        UNREACHED();
    gem_closes++;
    return 0;
}

/* Everything else poulsback_drv.c and poulsback_dri2.c reference: none of it runs in PreInit. */
int drmModeAddFB2(int fd, uint32_t width, uint32_t height, uint32_t format,
                  const uint32_t handles[4], const uint32_t pitches[4], const uint32_t offsets[4],
                  uint32_t *id, uint32_t flags)
{
    UNREACHED();
}
int drmModeRmFB(int fd, uint32_t id)
{
    SCREEN_END((char)id);
    return 0;
}
/* DRI3's import reaches the buffer's handle only after its size checks: counted, refused. */
static unsigned imports;
static int import_errno = EBADF;
int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
    imports++;
    *handle = 0xdeadu; /* a failed import's handle is not one to use */
    errno = import_errno;
    return -1;
}
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
    UNREACHED();
}
int drmSetMaster(int fd)
{
    UNREACHED();
}
int drmDropMaster(int fd)
{
    UNREACHED();
}
/* The screen DRI3 imports on (dri3_import). */
static ScrnInfoRec dri3_scrn;
ScrnInfoPtr xf86ScreenToScrn(ScreenPtr screen)
{
    return &dri3_scrn;
}
/* The one pixmap an import makes (dri3_import_lost), its devKind the client's stride. */
static struct _Pixmap dri3_pixmap;
static struct poulsback_pixmap dri3_priv;
static unsigned records_released, pixmaps_destroyed;
/* EXA gives the pixmap no record; its header refuses the client's size. */
static Bool dri3_no_record, dri3_refuse_header;
void *exaGetPixmapDriverPrivate(PixmapPtr pixmap)
{
    CHECK(pixmap == &dri3_pixmap);
    return dri3_no_record ? NULL : &dri3_priv;
}
static PixmapPtr dri3_create_pixmap(ScreenPtr s, int width, int height, int depth, unsigned hint)
{
    dri3_priv = (struct poulsback_pixmap){.fd = -1};
    dri3_pixmap.refcnt = 1;
    dri3_pixmap.drawable.pScreen = s;
    return &dri3_pixmap;
}
void exa_pixmap_destroyed(PixmapPtr pixmap)
{
    CHECK(pixmap == &dri3_pixmap);
    if (!dri3_no_record)
        poulsback_pixmap_recycle_bo(dri3_scrn.driverPrivate, &dri3_priv);
    records_released++;
}
static Bool dri3_destroy_pixmap(PixmapPtr pixmap)
{
    CHECK(pixmap->refcnt == 1 && records_released == ++pixmaps_destroyed);
    return TRUE;
}
static Bool dri3_modify_pixmap(PixmapPtr pixmap, int width, int height, int depth, int bpp,
                               int pitch, void *data)
{
    pixmap->devKind = pitch;
    return !dri3_refuse_header;
}
xf86CrtcConfigPtr XF86_CRTC_CONFIG_PTR(ScrnInfoPtr s)
{
    UNREACHED();
}
void miClearVisualTypes(void)
{
    SCREEN_INIT();
}
Bool miSetVisualTypes(int depth, int visuals, int bits, int preferred)
{
    SCREEN_INIT();
    return TRUE;
}
int miGetDefaultVisualMask(int depth)
{
    SCREEN_INIT();
    return 0;
}
Bool miSetPixmapDepths(void)
{
    SCREEN_INIT();
    return TRUE;
}
Bool fbScreenInit(ScreenPtr screen, void *base, int x, int y, int dpix, int dpiy, int width,
                  int bpp)
{
    SCREEN_INIT();
    return TRUE;
}
Bool fbPictureInit(ScreenPtr screen, void *formats, int count)
{
    SCREEN_INIT();
    return TRUE;
}
void xf86SetBlackWhitePixels(ScreenPtr screen)
{
    SCREEN_INIT();
}
void xf86SetBackingStore(ScreenPtr screen)
{
    SCREEN_INIT();
}
void xf86SetSilkenMouse(ScreenPtr screen)
{
    SCREEN_INIT();
}
void *xf86GetPointerScreenFuncs(void)
{
    SCREEN_INIT();
    return NULL;
}
void miDCInitialize(ScreenPtr screen, void *funcs)
{
    SCREEN_INIT();
}
Bool miCreateDefColormap(ScreenPtr screen)
{
    SCREEN_INIT();
    return TRUE;
}
Bool xf86SaveScreen(ScreenPtr screen, int mode_)
{
    UNREACHED();
}
/* The fences' functions: the server's, then the DDX's around them. */
static unsigned fences;
Bool miSyncShmScreenInit(ScreenPtr screen)
{
    SCREEN_INIT();
    CHECK(!fences++);
    return TRUE;
}
Bool xf86SetDesiredModes(ScrnInfoPtr s)
{
    SCREEN_INIT();
    return TRUE;
}
void xf86_hide_cursors(ScrnInfoPtr s)
{
    UNREACHED();
}
Bool dri3_screen_init(ScreenPtr screen, const dri3_screen_info_rec *info)
{
    SCREEN_INIT();
    return TRUE;
}
void xf86AddDriver(DriverPtr driver, void *module, int flags)
{
    UNREACHED();
}
Bool DRI2ScreenInit(ScreenPtr screen, DRI2InfoPtr info)
{
    SCREEN_INIT();
    return TRUE;
}
void DRI2CloseScreen(ScreenPtr screen)
{
    SCREEN_END('2');
}
Bool poulsback_server_check_runtime(int *errmaj)
{
    UNREACHED();
}
Bool poulsback_server_can_window_flip(WindowPtr win)
{
    UNREACHED();
}
static Bool regenerating;
Bool poulsback_server_is_regenerating(void)
{
    CHECK(ended);
    return regenerating;
}
Bool poulsback_display_screen_init(ScreenPtr screen, struct poulsback *pb)
{
    SCREEN_INIT();
    return TRUE;
}
void poulsback_display_close_screen(ScreenPtr screen, struct poulsback *pb)
{
    CHECK(pb->closing); /* pixmaps stay listed for CloseScreen, and none is destroyed */
    SCREEN_END('d');
}
void poulsback_display_restore_console_gamma(ScrnInfoPtr s)
{
    UNREACHED();
}
Bool poulsback_exa_init(ScreenPtr screen, struct poulsback *pb)
{
    SCREEN_INIT();
    return TRUE;
}
Bool poulsback_exa_promote_scanout(struct poulsback *pb, PixmapPtr pixmap)
{
    UNREACHED();
}
uint32_t poulsback_exa_now_ms(void)
{
    UNREACHED();
}
Bool poulsback_exa_client_pixels(const struct poulsback_pixmap *priv, uint32_t now)
{
    UNREACHED();
}
Bool poulsback_exa_demote_scanout(struct poulsback *pb, PixmapPtr pixmap, uint32_t now)
{
    UNREACHED();
}
void poulsback_exa_close_screen(ScreenPtr screen, struct poulsback *pb)
{
    SCREEN_END('e');
}
void poulsback_exa_free(struct poulsback *pb)
{
    SCREEN_END('f');
}
/* Whether one of X's 2D jobs failed (a held job): set by a case. */
static Bool jobs_failed;
void poulsback_exa_sync_init(ScreenPtr screen)
{
    SCREEN_INIT();
    CHECK(fences++ == 1);
}
Bool poulsback_exa_jobs_failed(struct poulsback *pb)
{
    return jobs_failed;
}
static unsigned losses;
void poulsback_exa_lost(struct poulsback *pb, int err)
{
    CHECK(err == EIO);
    losses++;
    pb->accel = FALSE;
    pb->lost = TRUE;
}
void poulsback_exa_settle(PixmapPtr pixmap)
{
    CHECK(pixmap == &dri3_pixmap);
}
void poulsback_render_capture_fb(struct poulsback *pb, ScreenPtr screen)
{
    SCREEN_INIT();
}
void poulsback_video_screen_init(ScreenPtr screen, struct poulsback *pb)
{
    SCREEN_INIT();
}
void poulsback_video_close(struct poulsback *pb)
{
    SCREEN_END('v');
}
void poulsback_video_forget(struct poulsback *pb, struct poulsback_pixmap *priv)
{
    UNREACHED();
}
void poulsback_video_enter_vt(struct poulsback *pb)
{
    UNREACHED();
}
void poulsback_display_enter_vt(ScrnInfoPtr scrn)
{
    UNREACHED();
}
void poulsback_display_leave_vt(ScrnInfoPtr scrn)
{
    UNREACHED();
}
Bool poulsback_display_switch_mode(ScrnInfoPtr scrn, DisplayModePtr switched)
{
    UNREACHED();
}
void poulsback_display_adjust_frame(ScrnInfoPtr scrn, int x, int y)
{
    UNREACHED();
}
Bool poulsback_present_screen_init(ScreenPtr screen, struct poulsback *pb)
{
    SCREEN_INIT();
    return TRUE;
}
void poulsback_present_close_screen(struct poulsback *pb)
{
    SCREEN_END('p');
}

/* A screen as the server's platform probe and autoconfig leave it before PreInit: one entity, the
 * driver's hooks, and a Screen section with a Monitor and no Display subsection. */
static int entities[1];
static MonRec monitor;
static confScreenRec conf_screen;
static ScrnInfoRec screen;
static int allocations;

ScrnInfoPtr xf86AllocateScreen(DriverPtr drv, int flags)
{
    CHECK(drv == &POULSBACK && !flags);
    allocations++;
    memset(&screen, 0, sizeof(screen));
    monitor = (MonRec){0};
    conf_screen = (confScreenRec){.monitor = &monitor};
    screen.confScreen = &conf_screen;
    return &screen;
}

void xf86AddEntityToScreen(ScrnInfoPtr s, int entity)
{
    CHECK(s == &screen && entity == 0);
    s->entityList = entities;
}

/* The kernel answers as the poulsback driver does: a GPU with a 2D core, this uAPI, one CRTC and one
 * connector. */
static void kernel_reset(void)
{
    platform_reset();
    gpu_info_errno = display_info_errno = 0;
    gpu_caps = POULSBACK_GPU_CAP_ENGINE | POULSBACK_GPU_CAP_2D;
    gpu_core = POULSBACK_GPU_CORE_SGX535;
    no_resources = FALSE;
    crtcs = connectors = 1;
    probe_fd = -1;
    allocations = 0;
}

static ScrnInfoPtr autoconfig_screen(void)
{
    kernel_reset();
    CHECK(POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
    CHECK(allocations == 1 && screen.PreInit == PreInit && screen.FreeScreen == FreeScreen);
    CHECK(pb_of(&screen)->fd == server_node && pb_of(&screen)->server_fd &&
          probe_fd == server_node);
    return &screen;
}

static void finished(ScrnInfoPtr s)
{
    struct poulsback *pb = pb_of(s);
    CHECK(display_pre_inits == 1 && submodules == 2);
    CHECK(s->monitor == &monitor && s->display);
    CHECK(s->currentMode == &mode && s->displayWidth == 1024);
    CHECK(!strcmp(pb->card_node, "/dev/dri/card0"));
    CHECK(!strcmp(pb->render_node, "/dev/dri/renderD128"));
    s->FreeScreen(s);
    CHECK(!s->driverPrivate);
    display_pre_inits = submodules = 0;
}

/* (a) No xorg.conf: the DDX names its own GLX vendor. */
static void no_options(void)
{
    ScrnInfoPtr s = autoconfig_screen();
    CHECK(s->PreInit(s, 0));
    CHECK(s->display == &default_display);
    CHECK(xf86FindOptionValue(s->options, "GlxVendorLibrary"));
    CHECK(!strcmp(xf86FindOptionValue(s->options, "GlxVendorLibrary"), "poulsback"));
    finished(s);
}

/* (b) The configuration's GlxVendorLibrary "mesa" stays the user's. */
static void user_vendor(void)
{
    struct _XF86OptionRec mesa = {"GlxVendorLibrary", "mesa", NULL};
    ScrnInfoPtr s = autoconfig_screen();
    conf_screen.options = &mesa;
    CHECK(s->PreInit(s, 0));
    CHECK(!strcmp(xf86FindOptionValue(s->options, "GlxVendorLibrary"), "mesa"));
    for (XF86OptionPtr o = s->options; o; o = o->next)
        CHECK(strcasecmp(o->name, "GlxVendorLibrary") || !strcmp(o->value, "mesa"));
    finished(s);
}

/* A probe for detection only does nothing; the screen's device goes with it. */
static void probe_detect(void)
{
    ScrnInfoPtr s = autoconfig_screen();
    CHECK(!s->PreInit(s, PROBE_DETECT));
    CHECK(!s->options && display_pre_inits == 0);
    s->FreeScreen(s);
    CHECK(!s->driverPrivate);
}

/* Each refusal returns FALSE before a screen exists, so the server offers the device to the next
 * driver: another kernel driver (gma500_gfx) or a GPU screen without a query, and on a poulsback
 * kernel another buffer abi, no display resources or no device fd. The server's fd stays open. */
static void probe_declines(void)
{
    kernel_reset();
    platform_driver = "gma500";
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
    kernel_reset();
    platform_driver = NULL;
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
    kernel_reset();
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, PLATFORM_PROBE_GPU_SCREEN, &platform, 0));
    CHECK(probe_fd == -1 && allocations == 0);
    /* No engine, with a 2D core or without one, and an engine of a core that the driver does not know. */
    for (unsigned i = 0; i < 3; i++) {
        kernel_reset();
        gpu_caps = i == 1 ? POULSBACK_GPU_CAP_2D : i == 2 ? POULSBACK_GPU_CAP_ENGINE : 0;
        gpu_core = i == 2 ? 0x01140000U : POULSBACK_GPU_CORE_SGX535;
        CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
        CHECK(probe_fd == server_node && allocations == 0);
    }
    /* An answer that says nothing about the core. */
    kernel_reset();
    gpu_info_errno = EACCES;
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
    CHECK(probe_fd == server_node && allocations == 0);
    kernel_reset();
    display_info_errno = EINVAL;
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
    CHECK(probe_fd == server_node && allocations == 0);
    /* No refusal closes the server's fd. */
    CHECK(fcntl(server_node, F_GETFD) != -1);
    kernel_reset();
    crtcs = 0;
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0) && allocations == 0);
    kernel_reset();
    connectors = 0;
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0) && allocations == 0);
    kernel_reset();
    no_resources = TRUE;
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0) && allocations == 0);
    kernel_reset();
    server_fd = -1;
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
    CHECK(probe_fd == -1 && allocations == 0);
}

/* Without a server fd the probe opens the node itself: a refusal closes it, a claimed screen's
 * FreeScreen does. */
static void probe_own_fd(void)
{
    kernel_reset();
    platform.flags = 0;
    platform_path = "/dev/null";
    display_info_errno = EINVAL;
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
    CHECK(probe_fd >= 0 && fcntl(probe_fd, F_GETFD) == -1 && errno == EBADF);
    kernel_reset();
    platform.flags = 0;
    platform_path = "/nonexistent/card0";
    CHECK(!POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
    CHECK(probe_fd == -1 && allocations == 0);
    kernel_reset();
    platform.flags = 0;
    platform_path = "/dev/null";
    gpu_info_errno = EINVAL; /* a kernel from before the query */
    CHECK(POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
    CHECK(pb_of(&screen)->fd == probe_fd && !pb_of(&screen)->server_fd);
    CHECK(pb_of(&screen)->twod);
    CHECK(fcntl(probe_fd, F_GETFD) != -1);
    screen.FreeScreen(&screen);
    CHECK(fcntl(probe_fd, F_GETFD) == -1 && errno == EBADF);
    /* the core and the 2D core as the kernel tells them */
    for (unsigned i = 0; i < 3; i++) {
        const Bool twod = i == 1;
        kernel_reset();
        gpu_caps = POULSBACK_GPU_CAP_ENGINE | (twod ? POULSBACK_GPU_CAP_2D : 0);
        gpu_core = i == 2 ? POULSBACK_GPU_CORE_SGX545 : POULSBACK_GPU_CORE_SGX535;
        CHECK(POULSBACK.platformProbe(&POULSBACK, 0, 0, &platform, 0));
        CHECK(pb_of(&screen)->twod == twod &&
              pb_of(&screen)->core == (i == 2 ? SGX_USE_SGX545 : SGX_USE_SGX535));
        screen.FreeScreen(&screen);
    }
}

/* A recycled BO with a dma-buf is kept once its fences are done (POLLOUT, here a pipe with room)
 * and its dma-buf closed; a busy one (a full pipe), a queued one, a pending one without a dma-buf
 * and a done one after a failed job of X's are released. */
static void recycle(void)
{
    struct poulsback pb = {.fd = -1};
    int ends[2], idle_end;
    char byte = 0;
    CHECK(!pipe(ends));
    poulsback_bo_cache_init(&pb.bo_cache, free_kept_bo, &pb);
    for (unsigned c = 0; c < 4; c++) {
        void *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        struct poulsback_pixmap priv = {.handle = 5 + c,
                                        .map = map,
                                        .size = 4096,
                                        .fd = c == 3 ? -1 : fcntl(ends[1], F_DUPFD_CLOEXEC, 0),
                                        .pending = TRUE,
                                        .queued = c == 2,
                                        .bo_class = POULSBACK_BO_CLASS_2D};
        const unsigned closes = gem_closes;
        CHECK(map != MAP_FAILED && (c == 3 || priv.fd >= 0));
        if (c == 1) { /* fill the pipe: no room, so POLLOUT stays clear */
            CHECK(fcntl(priv.fd, F_SETFL, O_NONBLOCK) == 0);
            while (write(priv.fd, &byte, 1) == 1)
                ;
        }
        idle_end = priv.fd;
        poulsback_pixmap_recycle_bo(&pb, &priv);
        CHECK(pb.bo_cache.small.count == 1 && pb.bo_cache.held == c);
        CHECK(priv.fd == -1 && !priv.map && gem_closes == closes + (c ? 1u : 0u));
        CHECK(c == 3 || (fcntl(idle_end, F_GETFD) == -1 && errno == EBADF));
    }
    /* idle by its fences, but a job of X's failed: the BO is released, not kept */
    void *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct poulsback_pixmap failed = {.handle = 9,
                                      .map = map,
                                      .size = 4096,
                                      .fd = fcntl(ends[1], F_DUPFD_CLOEXEC, 0),
                                      .pending = TRUE,
                                      .bo_class = POULSBACK_BO_CLASS_2D};
    const unsigned closes = gem_closes;
    CHECK(map != MAP_FAILED && failed.fd >= 0);
    jobs_failed = TRUE;
    poulsback_pixmap_recycle_bo(&pb, &failed);
    jobs_failed = FALSE;
    CHECK(pb.bo_cache.small.count == 1 && gem_closes == closes + 1 && !failed.map);
    close(ends[0]);
    close(ends[1]);
}

/* DRI3 PixmapFromBuffers: a client's CARD32 stride and height must fit the buffer, in 64 bits (a
 * 32-bit off_t wrapped 0x40000000 x 4 to 0), and the stride must fit devKind (an int); only
 * then is the buffer imported. */
static void dri3_import(void)
{
    struct poulsback pb = {.fd = -1};
    const CARD32 offsets[1] = {0};
    FILE *bo = tmpfile();
    const int fd = bo ? fileno(bo) : -1;
    CHECK(fd >= 0 && !ftruncate(fd, 4096));
    dri3_scrn.driverPrivate = &pb;
    const CARD32 wraps[1] = {0x40000000u}, fits[1] = {64};
    CHECK(
        !dri3_pixmap_from_fds(NULL, 1, &fd, 1, 4, wraps, offsets, 24, 32, DRM_FORMAT_MOD_LINEAR) &&
        !imports);
    CHECK(
        !dri3_pixmap_from_fds(NULL, 1, &fd, 16, 65, fits, offsets, 24, 32, DRM_FORMAT_MOD_LINEAR) &&
        !imports);
    CHECK(
        !dri3_pixmap_from_fds(NULL, 1, &fd, 16, 64, fits, offsets, 24, 32, DRM_FORMAT_MOD_LINEAR) &&
        imports == 1);
    /* a 2 GiB stride over a (sparse) buffer of 2 GiB and a page: no int devKind holds it */
    const CARD32 negative[1] = {0x80000000u};
    if (sizeof(off_t) == 8 && !ftruncate(fd, (off_t)0x80001000))
        CHECK(!dri3_pixmap_from_fds(NULL, 1, &fd, 1, 1, negative, offsets, 24, 32,
                                    DRM_FORMAT_MOD_LINEAR) &&
              imports == 1);
    fclose(bo);
    dri3_scrn.driverPrivate = NULL;
}

/* After a loss that held X's address space (its own blit was on the GPU) the kernel gives X no
 * handle for a new buffer: -EIO. The client's pixmap is made all the same, over the mapping of its
 * fd, without a handle or a GPU address; the loss is reported once. Such a pixmap can be exported
 * again and never becomes a framebuffer, and its release closes no handle. */
static void dri3_import_lost(void)
{
    struct poulsback pb = {.fd = -1, .accel = TRUE};
    ScreenRec s = {.CreatePixmap = dri3_create_pixmap,
                   .DestroyPixmap = dri3_destroy_pixmap,
                   .ModifyPixmapHeader = dri3_modify_pixmap};
    const CARD32 offsets[1] = {0}, stride[1] = {64};
    FILE *bo = tmpfile();
    const int fd = bo ? fileno(bo) : -1;
    const unsigned closes = gem_closes;
    CHECK(fd >= 0 && !ftruncate(fd, 4096));
    CHECK(pwrite(fd, "client", 6, 0) == 6);
    poulsback_handles_init(&pb.handles, gem_close, &pb);
    dri3_scrn.driverPrivate = &pb;
    import_errno = EIO;
    for (unsigned n = 0; n < 2; n++) {
        PixmapPtr pixmap = dri3_pixmap_from_fds(&s, 1, &fd, 16, 64, stride, offsets, 24, 32,
                                                DRM_FORMAT_MOD_LINEAR);
        CHECK(pixmap == &dri3_pixmap && pixmap->devKind == 64 && !pixmaps_destroyed);
        CHECK(losses == 1 && pb.lost && !pb.accel);
        CHECK(dri3_priv.map && !memcmp(dri3_priv.map, "client", 6) && dri3_priv.size == 4096);
        CHECK(dri3_priv.shared && !dri3_priv.listed && !dri3_priv.handle && !dri3_priv.gpu_va &&
              !dri3_priv.flags && dri3_priv.fd >= 0);
        int out = -1;
        uint32_t pitch, offset;
        uint64_t modifier;
        CHECK(dri3_fds_from_pixmap(&s, pixmap, &out, &pitch, &offset, &modifier) == 1 && out >= 0 &&
              pitch == 64);
        close(out);
        poulsback_pixmap_recycle_bo(&pb, &dri3_priv);
        CHECK(!dri3_priv.map && dri3_priv.fd == -1);
    }
    /* a pixmap that cannot be completed goes again, with the client's buffer */
    dri3_no_record = TRUE;
    CHECK(
        !dri3_pixmap_from_fds(&s, 1, &fd, 16, 64, stride, offsets, 24, 32, DRM_FORMAT_MOD_LINEAR));
    dri3_no_record = FALSE;
    CHECK(records_released == 1 && pixmaps_destroyed == 1);
    dri3_refuse_header = TRUE;
    CHECK(
        !dri3_pixmap_from_fds(&s, 1, &fd, 16, 64, stride, offsets, 24, 32, DRM_FORMAT_MOD_LINEAR));
    dri3_refuse_header = FALSE;
    CHECK(records_released == 2 && pixmaps_destroyed == 2 && !dri3_priv.map && dri3_priv.fd == -1);
    /* any other refusal is the client's */
    import_errno = EBADF;
    CHECK(
        !dri3_pixmap_from_fds(&s, 1, &fd, 16, 64, stride, offsets, 24, 32, DRM_FORMAT_MOD_LINEAR));
    const struct poulsback_handle_count count = poulsback_handles_finish(&pb.handles);
    CHECK(gem_closes == closes && !count.opened && !count.left);
    fclose(bo);
    dri3_scrn.driverPrivate = NULL;
}

/* A BO's size is its whole pages, kept or new: a kept BO goes to the next pixmap of its page
 * count, so a 384-byte A8 pixmap's BO, kept and then taken by a 1536-byte ARGB pixmap, must not
 * say 384 bytes (Render's texture() then refused the sampled pixmap and its composite left the
 * GPU: render-quick-gpu --repeat pad). */
static void kept_size(void)
{
    struct poulsback pb = {.fd = open("/dev/zero", O_RDWR)};
    struct poulsback_pixmap a8 = {.fd = -1}, argb = {.fd = -1};
    CHECK(pb.fd >= 0);
    poulsback_bo_cache_init(&pb.bo_cache, free_kept_bo, &pb);
    CHECK(poulsback_pixmap_create_bo(&pb, &a8, 32 * 12, 0) && a8.map && a8.size == 4096);
    const uint32_t handle = a8.handle;
    poulsback_pixmap_recycle_bo(&pb, &a8);
    CHECK(pb.bo_cache.small.count == 1 && !a8.map);
    CHECK(poulsback_pixmap_create_bo(&pb, &argb, 128 * 12, 0) && argb.handle == handle);
    CHECK(argb.size == 4096 && gem_creates == 1 && !pb.bo_cache.small.count);
    poulsback_pixmap_release_bo(&pb, &argb);
    close(pb.fd);
}

/* A server generation's ScreenInit with a kept front, every step taken: X's sync fences submit the
 * open job before they trigger (poulsback_exa_sync_init, tests/unit/test_poulsback_exa_access.c). */
static void screen_init(void)
{
    static VisualRec visual = {.class = DirectColor};
    static ScreenRec started = {.visuals = &visual, .numVisuals = 1};
    static struct poulsback pb;
    pb = (struct poulsback){.server_fd = TRUE, .front = {.handle = 1, .pitch = 256}};
    dri3_scrn = (ScrnInfoRec){.driverPrivate = &pb, .mask.red = 0xff0000};
    starting = TRUE;
    fences = 0;
    CHECK(ScreenInit(&started, 0, NULL));
    starting = FALSE;
    CHECK(fences == 2 && dri3_scrn.vtSema && started.CloseScreen == CloseScreen &&
          visual.redMask == 0xff0000);
}

static Bool server_close_screen(ScreenPtr closing)
{
    (void)closing;
    SCREEN_END('s');
    return TRUE;
}

/* The pixmaps still listed at CloseScreen are those of flips whose event X did not read: one with
 * framebuffers, and one whose framebuffers went when the console came back. After that both lose
 * their buffer, once, and no handle is left. A regeneration that keeps the front after the GPU's
 * loss may still show one, so it keeps them; their handles go with the generation's. */
static void close_screen(void)
{
    for (int keep = 0; keep < 2; keep++) {
        static struct poulsback pb;
        char steps[32] = "";
        ScreenRec started = {.CloseScreen = CloseScreen};
        struct poulsback_pixmap with = {.fd = -1, .handle = 41, .listed = TRUE, .fb = {'A', 'B'}};
        struct poulsback_pixmap without = {.fd = -1, .handle = 42, .listed = TRUE};
        const unsigned closes = gem_closes;
        pb = (struct poulsback){
            .server_fd = TRUE, .lost = keep, .close_screen = server_close_screen};
        dri3_scrn = (ScrnInfoRec){.driverPrivate = &pb, .vtSema = TRUE};
        poulsback_handles_init(&pb.handles, gem_close, &pb);
        poulsback_bo_cache_init(&pb.bo_cache, free_kept_bo, &pb);
        xorg_list_init(&pb.scanouts);
        for (int i = 0; i < 2; i++) {
            struct poulsback_pixmap *priv = i ? &without : &with;
            priv->size = 4096;
            priv->map =
                mmap(NULL, priv->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            CHECK(priv->map != MAP_FAILED && poulsback_handles_ref(&pb.handles, priv->handle));
            xorg_list_add(&priv->scanout, &pb.scanouts);
        }
        regenerating = keep;
        ended = steps;
        CHECK(CloseScreen(&started));
        ended = NULL;
        CHECK(!strcmp(steps, keep ? "2evpdsf" : "2evpdABsf") && !dri3_scrn.vtSema);
        CHECK(gem_closes == closes + 2 && !pb.handles.list);
        CHECK(!with.map == !keep && !without.map == !keep && with.listed == keep);
        if (keep) {
            munmap(with.map, with.size);
            munmap(without.map, without.size);
        }
    }
    dri3_scrn.driverPrivate = NULL;
}

int main(void)
{
    server_node = open("/dev/null", O_RDWR | O_CLOEXEC);
    CHECK(server_node >= 0);
    probe_declines();
    probe_own_fd();
    probe_detect();
    no_options();
    user_vendor();
    recycle();
    kept_size();
    dri3_import();
    dri3_import_lost();
    screen_init();
    close_screen();
    printf(
        "PASS: DDX PlatformProbe refusals and PreInit on an autoconfigured screen (%lu checks)\n",
        checks);
    return 0;
}
