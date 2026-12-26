// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* RandR's rotation shadow and extended CRTCs (poulsback_display.c crtc_shadow_*, shadow_*,
 * crtc_set_mode_major, drop_scanouts, config_resize, poulsback_display_copy_extended and
 * poulsback_display_close_screen) on X server stand-ins (xorg-mocks) and a two-pipe KMS model,
 * with the screen's front as poulsback_front_create sizes it (the DDX's 128-byte row, one BO of
 * pitch x height, its framebuffers made per pipe at its first show there):
 * - A shadow kept by a refused shadow_destroy is reused only at the screen's current size;
 *   after a resize it is replaced, or the rotation is refused while a CRTC still shows it.
 * - An unrotated mode set (resize mode change, same-mode recovery, retry after a failed
 *   unrotate, or hardware plane turn) releases a kept shadow once no CRTC shows it, while keeping
 *   active shadows, still-shown shadows and CloseScreen keep_front shadows intact.
 * - Two pipes at once: the kernel maps a typed framebuffer id into one pipe only (EXDEV on the
 *   other) and refuses RmFB of a framebuffer a CRTC shows (counted, never expected). Both CRTCs
 *   show one front through one id each; a mode change on one pipe drops only that pipe's ids and
 *   leaves the other pipe's image; a kept front goes once neither pipe shows it; a CRTC RandR turns
 *   off goes back to its legacy framebuffer without its pipe's ids.
 * - PreInit's initial configuration (poulsback_display_pre_init on a stand-in of the server's):
 *   two connected outputs whose preferred modes have one size light both CRTCs in clone; outputs
 *   of different sizes fall back to the first output alone, from the screen size PreInit had; the
 *   screen's range is the 2D core's surface within the kernel's. A disconnected connector has its
 *   output too, unlit.
 * - Hotplug: a uevent of the card with HOTPLUG=1 probes the outputs again (RRGetInfo) and tells
 *   RandR's clients (RRTellChanged), lighting nothing; other uevents are ignored; the uevent socket
 *   goes at CloseScreen, a regeneration's too.
 * - Extended: the screen resized from 1280x800 to 3200x1080 sets both CRTCs again (xrandr sets
 *   only CRTCs whose own configuration changes); on it, pipe A at 0,0 in 1280x800 and pipe B at
 *   1280,0 in 1920x1080 each show a shadow of their mode's size (the kernel shows a typed
 *   framebuffer only in a mode of its size), filled from the screen at the mode set (copy
 *   submitted before the show). The BlockHandler copies the damaged boxes that meet a CRTC,
 *   clipped, at its offset, and empties the damage; a box outside every CRTC copies nothing. A VT
 *   switch keeps the shadows (their framebuffers go) and EnterVT's mode sets show and fill them
 *   again. A CRTC turned off, and one back in clone (0,0 in the screen's size), releases its
 *   shadow; with none left the damage goes. 180 degrees on an extended CRTC is refused, and so is
 *   a resize whose front would be over 16 MiB. CloseScreen releases the shadows' records, BOs and
 *   the damage; a regeneration that keeps the front keeps the shown shadows, whose pixmaps and
 *   whole copies the next generation's first BlockHandler makes.
 * - Scaling mode: a connector with the kernel's "scaling mode" enum gets the RandR output property
 *   of that name with the kernel's names but "None", in its order, showing the kernel's value; a
 *   set reaches the kernel as that name's value, and the kernel's refusal, a name not offered or
 *   a value of another type is refused; a read shows the kernel's value now. A connector without
 *   the property, or whose value is not offered, gets none, and other properties stay RandR's.
 * - VidMode: SwitchMode to a smaller mode leaves the screen's size and makes the CRTC extended;
 *   at 0,0, where the kernel takes the front's pitch for the mode, it shows an alias over the front
 *   (no shadow, copy or damage), elsewhere or under a console of another pitch a shadow. The
 *   kernel model refuses a typed image of another pitch than the legacy framebuffer's or the
 *   mode's aligned row. AdjustFrame sets the CRTC again only at a new position; a VT switch, a
 *   resize and the switch back replace or release the alias.
 * The other server, libdrm and DDX functions are never reached. CPU only. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <xf86drmMode.h>

/* What the shadow paths never reach: the rest of poulsback_display.c's server, libdrm and DDX
 * calls. */
static _Noreturn void unreached(const char *name)
{
    fprintf(stderr, "FAIL: %s called\n", name);
    exit(1);
}
/* libdrm releases differ in this one's const qualifiers; crtc_gamma_set calls it on mode set. */
#define drmModeCrtcSetGamma(...) ((void)0)
/* Retry pauses in set_crtc / plane_turn: no wall-clock sleep on host. A signal cuts each 20 ms
 * pause short once (EINTR, half of it left); the time slept is summed. */
static long long paused_ns;
static int mock_nanosleep(const struct timespec *want, struct timespec *left)
{
    const long long ns = want->tv_sec * 1000000000LL + want->tv_nsec;
    if (ns >= 20000000) {
        left->tv_sec = 0;
        left->tv_nsec = (long)(ns / 2);
        paused_ns += ns - ns / 2;
        errno = EINTR;
        return -1;
    }
    paused_ns += ns;
    return 0;
}
#define nanosleep mock_nanosleep
/* The uevent socket: a model of the kernel's NETLINK_KOBJECT_UEVENT group (hotplug). */
#include <sys/socket.h>
#include <sys/stat.h>
static int mock_socket(int domain, int type, int protocol);
static int mock_bind(int fd, const struct sockaddr *addr, socklen_t len);
static ssize_t mock_recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *from,
                             socklen_t *from_len);
static int mock_fstat(int fd, struct stat *st);
#define socket mock_socket
#define bind mock_bind
#define recvfrom mock_recvfrom
#define fstat mock_fstat
#include "poulsback_display.c"
#include "poulsback_display_extended.c"
#include "poulsback_hotplug.c"
#undef socket
#undef bind
#undef recvfrom
#undef fstat

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define INITIAL_FB 1u
#define INITIAL_FB2 2u
#define CONNECTOR_ID 10u
#define CONNECTOR2_ID 11u
#define ENCODER_ID 20u
#define ENCODER2_ID 21u
#define CRTC0_ID 30u
#define CRTC1_ID 31u
#define PLANE0_ID 40u
#define ROT_PROP_ID 50u

/* A framebuffer: typed ones map into the first pipe that shows them (pipe -1: none yet); its
 * pitch (a legacy one's the 64-byte row) and a typed one's BO. */
struct mock_fb {
    uint32_t id, pitch, handle;
    int width, height, pipe;
    Bool typed, alive;
};

/* The kernel's two pipes (CRTC0_ID is pipe A, CRTC1_ID pipe B): what each shows, in which mode,
 * the pipe owner's legacy framebuffer (the kernel's o->legacy: a typed framebuffer goes back only
 * to it, in the pipe's mode; a legacy change finishes the owner) and its SetCrtc calls. The
 * single-pipe tests name pipe A's through hw_fb, hw_mode, hw_mode_valid and owner_legacy. */
struct mock_pipe {
    uint32_t crtc_id, fb, owner;
    drmModeModeInfo mode;
    Bool mode_valid;
    int set_crtcs;
};

static struct mock_fb mock_fbs[64];
static int mock_fb_count;
static struct mock_pipe pipes[2];
#define hw_fb (pipes[0].fb)
#define hw_mode (pipes[0].mode)
#define hw_mode_valid (pipes[0].mode_valid)
#define owner_legacy (pipes[0].owner)
/* RmFB of a framebuffer a pipe shows: the kernel refuses it; no test expects one. */
static int rmfb_shown;
static uint64_t hw_plane_rotation = DRM_MODE_ROTATE_0;
static int fail_set_crtc_count, fail_set_crtc_errno, fail_set_crtc_mode_w;
/* A pipe (index + 1) whose every SetCrtc with a mode the kernel refuses (EIO); pipe A's Nth one
 * from now refused (EIO), 0 none. */
static int fail_set_crtc_pipe, fail_pipe_a_at;
static Bool fail_plane_turn;

static struct poulsback model_pb;
static ScreenRec model_screen;
static ScrnInfoRec model_scrn = {.driverPrivate = &model_pb, .pScreen = &model_screen};
static struct poulsback_crtc private_crtc, private_crtc2;
static xf86CrtcRec model_crtc = {.scrn = &model_scrn, .driver_private = &private_crtc};
static xf86CrtcRec model_crtc2 = {.scrn = &model_scrn, .driver_private = &private_crtc2};
static xf86CrtcPtr crtcs[2] = {&model_crtc, &model_crtc2};
static struct output_private private_output = {.id = CONNECTOR_ID},
                             private_output2 = {.id = CONNECTOR2_ID};
static void mock_output_dpms(xf86OutputPtr output, int mode)
{
    (void)output;
    (void)mode;
}
static const xf86OutputFuncsRec mock_output_funcs = {.dpms = mock_output_dpms};
static xf86OutputRec model_output = {
    .scrn = &model_scrn,
    .funcs = &mock_output_funcs,
    .crtc = &model_crtc,
    .driver_private = &private_output,
};
static xf86OutputRec model_output2 = {
    .scrn = &model_scrn,
    .funcs = &mock_output_funcs,
    .crtc = &model_crtc2,
    .driver_private = &private_output2,
};
static xf86OutputPtr outputs[] = {&model_output, &model_output2};
static xf86CrtcConfigRec config = {
    .num_output = 1, .output = outputs, .num_crtc = 1, .crtc = crtcs};
static miPointerScreenRec model_mipointer;
static uint32_t next_id = 100, created, released, errors, add_fb_calls, freed_wrapped;
/* The console's framebuffer is 16-bit (gma500's fbdev beside a 1080p monitor): the kernel's typed
 * framebuffers do not replace it. dumbs counts live dumb buffers. */
static Bool console_16;
static int dumbs;
static int retire_busy;
/* PreInit (test_initial_configuration): each connector's one mode (its preferred), and the server's
 * initial configuration calls: how many, PreferCloneMode and the screen width at each. */
static Bool preinit;
static DisplayModeRec connector_mode[2];
/* Whether each connector is connected (a disconnected one lists no mode). */
static Bool connector_off[2];
/* The kernel routes the second connector (VGA) to no encoder now. */
static Bool vga_unrouted;
#define DPMS_PROP_ID 77
/* The kernel's "scaling mode" on CONNECTOR_ID (scaling_names[0..scaling_kinds), values 0..3 in
 * the core's order unless scaling_poulsbo lists Full and Full aspect only), its value, the
 * values it refuses (bit per value), and the DDX's sets. */
#define SCALE_PROP_ID 78
static Bool scaling_listed, scaling_poulsbo;
static uint64_t scaling_kernel;
static unsigned scaling_refused;
static int scaling_sets;
/* The server's atoms (MakeAtom: index + 1) and RandR's output property calls: the last
 * configured values and the last value changed. */
static const char *atom_names[16];
static int atom_count, configures, changes;
static INT32 configured[8];
static int configured_count;
static Atom changed;
static void test_hotplug(xf86OutputPtr *made);
/* The uevent socket's fd (hotplug), and its RemoveNotifyFd calls. */
#define UEVENT_FD 1000
static int removed_fds;
static int initial_calls, initial_virtual_x[4];
static Bool initial_clone_asked[4];
/* Extended CRTCs: the screen pixmap, X's 2D job submissions (poulsback_exa_flush), the copies
 * EXA's CopyArea was asked for, scratch GCs out, the damage and its boxes. */
static PixmapRec screen_pixmap = {.drawable = {.depth = 24, .pScreen = &model_screen}};
static int flushes, scratch_gcs, set_fronts;
static Bool undrawn; /* a new rotation shadow's drawing lies in X's open 2D job */
struct copy {
    PixmapPtr dst;
    int sx, sy, w, h, dx, dy;
};
static struct copy copies[8];
static int copy_count;
struct _damage {
    DrawablePtr drawable;
    Bool created, empty;
};
static struct _damage the_damage;
static int damages_made, damages_destroyed;
static BoxRec damage_boxes[4];
static int damage_box_count;

static struct mock_fb *find_fb(uint32_t id)
{
    for (int i = 0; i < mock_fb_count; i++)
        if (mock_fbs[i].id == id)
            return &mock_fbs[i];
    return NULL;
}

static void register_fb(uint32_t id, int width, int height, Bool typed)
{
    struct mock_fb *f = find_fb(id);
    if (!f) {
        CHECK(mock_fb_count < (int)ARRAY_SIZE(mock_fbs));
        f = &mock_fbs[mock_fb_count++];
    }
    f->id = id;
    f->width = width;
    f->height = height;
    f->pitch = ((uint32_t)width * 4 + 63) & ~63u;
    f->handle = 0;
    f->pipe = -1;
    f->typed = typed;
    f->alive = TRUE;
}

static struct mock_pipe *pipe_of(uint32_t crtc_id)
{
    CHECK(crtc_id == CRTC0_ID || crtc_id == CRTC1_ID);
    return &pipes[crtc_id == CRTC1_ID];
}

static Bool fb_alive(uint32_t id)
{
    struct mock_fb *f = find_fb(id);
    return f && f->alive;
}

static DisplayModeRec make_mode(const char *name, int width, int height)
{
    DisplayModeRec m;
    memset(&m, 0, sizeof(m));
    m.name = (char *)name;
    m.Clock = width * height / 16;
    m.HDisplay = width;
    m.HSyncStart = width + 16;
    m.HSyncEnd = width + 32;
    m.HTotal = width + 64;
    m.VDisplay = height;
    m.VSyncStart = height + 4;
    m.VSyncEnd = height + 8;
    m.VTotal = height + 16;
    return m;
}

/* The screen's root window, the driver's records that live, and whether X has freed EXA's privates
 * (dixFreeScreenSpecificPrivates), after which EXA can release no pixmap. */
static WindowRec root;
static int records;
static Bool privates_gone;

static PixmapPtr mock_create_pixmap(ScreenPtr screen, int width, int height, int depth,
                                    unsigned usage)
{
    PixmapPtr p = calloc(1, sizeof(*p));
    (void)usage;
    CHECK(p != NULL);
    p->drawable.pScreen = screen;
    p->refcnt = 1;
    p->drawable.width = (unsigned short)width;
    p->drawable.height = (unsigned short)height;
    p->drawable.depth = (unsigned char)depth;
    p->exa_driver_priv = calloc(1, sizeof(struct poulsback_pixmap));
    CHECK(p->exa_driver_priv != NULL);
    records++;
    return p;
}

static int destroyed_pixmaps;
void exa_pixmap_destroyed(PixmapPtr pixmap)
{
    CHECK(!privates_gone);
    free(pixmap->exa_driver_priv);
    pixmap->exa_driver_priv = NULL;
    records--;
}
static Bool mock_destroy_pixmap(PixmapPtr pixmap)
{
    CHECK(pixmap->refcnt == 1 && !pixmap->exa_driver_priv);
    free(pixmap);
    destroyed_pixmaps++;
    return TRUE;
}

/* Until CreateScreenResources (a mode set in ScreenInit) the screen has no pixmap. */
static Bool no_screen_pixmap;
static PixmapPtr mock_get_screen_pixmap(ScreenPtr screen)
{
    CHECK(screen == &model_screen);
    return no_screen_pixmap ? NULL : &screen_pixmap;
}

/* FRONT's framebuffer for C's pipe shown on it, as a mode set leaves it (made if it has none). */
static void show_on(struct poulsback_crtc *c, struct poulsback_front *front)
{
    struct mock_pipe *p = pipe_of(c->id);
    if (!front->fb[c->index])
        CHECK(poulsback_front_add_fb(&model_pb, model_pb.width, model_pb.height, front, c->index));
    find_fb(front->fb[c->index])->pipe = (int)c->index;
    p->fb = c->shown = c->front = front->fb[c->index];
}

static void reset_model(int width, int height)
{
    DisplayModeRec init_mode = make_mode("1280x800", 1280, 800);
    CHECK(!rmfb_shown);
    memset(&model_pb, 0, sizeof(model_pb));
    memset(&private_crtc, 0, sizeof(private_crtc));
    memset(&private_crtc2, 0, sizeof(private_crtc2));
    memset(&model_crtc, 0, sizeof(model_crtc));
    memset(&model_crtc2, 0, sizeof(model_crtc2));
    memset(&model_screen, 0, sizeof(model_screen));
    memset(mock_fbs, 0, sizeof(mock_fbs));
    mock_fb_count = 0;
    created = released = errors = add_fb_calls = freed_wrapped = 0;
    fail_set_crtc_count = fail_set_crtc_errno = fail_set_crtc_mode_w = fail_set_crtc_pipe = 0;
    fail_plane_turn = FALSE;
    hw_plane_rotation = DRM_MODE_ROTATE_0;
    xorg_list_init(&model_pb.scanouts);
    model_pb.accel = TRUE;
    model_screen.root = &root;
    privates_gone = FALSE;
    records = 0;
    model_screen.CreatePixmap = mock_create_pixmap;
    model_screen.DestroyPixmap = mock_destroy_pixmap;
    model_screen.GetScreenPixmap = mock_get_screen_pixmap;
    flushes = scratch_gcs = set_fronts = copy_count = destroyed_pixmaps = 0;
    damages_made = damages_destroyed = damage_box_count = 0;
    memset(&the_damage, 0, sizeof(the_damage));
    model_scrn.driverPrivate = &model_pb;
    model_scrn.pScreen = &model_screen;
    model_scrn.depth = 24;
    model_scrn.vtSema = TRUE;
    model_crtc.scrn = &model_scrn;
    model_crtc.driver_private = &private_crtc;
    model_crtc2.scrn = &model_scrn;
    model_crtc2.driver_private = &private_crtc2;
    config.num_crtc = 1;
    config.num_output = 1;
    model_output.crtc = &model_crtc;
    private_crtc.id = CRTC0_ID;
    private_crtc.initial_fb = INITIAL_FB;
    private_crtc.initial_width = 1280;
    private_crtc.initial_height = 800;
    private_crtc.initial_pitch = 5120;
    private_crtc.console_xrgb = TRUE;
    mode_to_kernel(&init_mode, &private_crtc.initial_mode);
    private_crtc2.id = CRTC1_ID;
    register_fb(INITIAL_FB, 1280, 800, FALSE);
    private_crtc2.index = 1;
    memset(pipes, 0, sizeof(pipes));
    pipes[0].crtc_id = CRTC0_ID;
    pipes[1].crtc_id = CRTC1_ID;
    owner_legacy = INITIAL_FB;
    hw_fb = INITIAL_FB;
    hw_mode = private_crtc.initial_mode;
    hw_mode_valid = TRUE;
    model_pb.width = width;
    model_pb.height = height;
    CHECK(poulsback_front_create(&model_pb, width, height, &model_pb.front));
    show_on(&private_crtc, &model_pb.front);
    {
        DisplayModeRec m = make_mode("init", width, height);
        mode_to_kernel(&m, &hw_mode);
    }
    add_fb_calls = 0;
}

xf86CrtcConfigPtr XF86_CRTC_CONFIG_PTR(ScrnInfoPtr s)
{
    CHECK(s == &model_scrn);
    return &config;
}

/* poulsback_drv.c's row. */
uint32_t poulsback_front_pitch(int width)
{
    return ((uint32_t)width * 4 + 127) & ~127u;
}
Bool poulsback_front_create(struct poulsback *p, int width, int height,
                            struct poulsback_front *front)
{
    CHECK(p == &model_pb && width > 0 && height > 0);
    memset(front, 0, sizeof(*front));
    front->pitch = poulsback_front_pitch(width);
    front->size = (size_t)front->pitch * (uint32_t)height;
    front->handle = next_id++;
    created++;
    return TRUE;
}

Bool poulsback_front_add_fb(struct poulsback *p, int width, int height,
                            struct poulsback_front *front, uint32_t pipe)
{
    CHECK(p == &model_pb && front->handle && width > 0 && height > 0 && pipe < POULSBACK_PIPES);
    front->fb[pipe] = next_id++;
    register_fb(front->fb[pipe], width, height, TRUE);
    find_fb(front->fb[pipe])->pitch = front->pitch;
    find_fb(front->fb[pipe])->handle = front->handle;
    add_fb_calls++;
    return TRUE;
}

void poulsback_front_release(struct poulsback *p, struct poulsback_front *front)
{
    CHECK(p == &model_pb);
    for (int i = 0; i < POULSBACK_PIPES; i++)
        if (front->fb[i])
            drmModeRmFB(p->fd, front->fb[i]);
    if (front->handle)
        released++;
    memset(front, 0, sizeof(*front));
}

void xf86DrvMsg(int index, MessageType type, const char *format, ...)
{
    (void)index;
    (void)format;
    errors += type == X_ERROR;
}

/* The screen resized to width x height: a new front of that size (config_resize). */
static void screen_size(int width, int height)
{
    model_pb.width = width;
    model_pb.height = height;
    CHECK(poulsback_front_create(&model_pb, width, height, &model_pb.front));
}

void *miPointerScreenKey;
void *dixLookupPrivate(void **privates, void *key)
{
    (void)privates;
    CHECK(key == miPointerScreenKey);
    return &model_mipointer;
}
void *dixLookupScreenPrivate(void **privates, DevScreenPrivateKeyRec *key, ScreenPtr screen)
{
    unreached(__func__);
}
Bool dixRegisterScreenPrivateKey(DevScreenPrivateKeyRec *key, ScreenPtr screen, int type,
                                 unsigned size)
{
    unreached(__func__);
}
/* The GEM handles drmModeGetFB opened for PreInit and not closed yet. */
#define CONSOLE_HANDLE 0x77u
static int console_handles;
int drmIoctl(int fd, unsigned long request, void *arg)
{
    (void)fd;
    if (request == DRM_IOCTL_GEM_CLOSE) {
        const struct drm_gem_close *c = arg;
        CHECK(c->handle == CONSOLE_HANDLE && console_handles > 0);
        console_handles--;
        return 0;
    }
    if (request == DRM_IOCTL_MODE_CREATE_DUMB) {
        struct drm_mode_create_dumb *c = arg;
        CHECK(c->bpp == 32 && c->width > 0 && c->height > 0);
        c->pitch = (c->width * 4 + 63) & ~63u;
        c->handle = next_id++;
        dumbs++;
        return 0;
    }
    CHECK(request == DRM_IOCTL_MODE_DESTROY_DUMB && dumbs > 0);
    CHECK(!preinit);
    dumbs--;
    return 0;
}
int drmModeAddFB(int fd, uint32_t width, uint32_t height, uint8_t depth, uint8_t bpp,
                 uint32_t pitch, uint32_t bo_handle, uint32_t *buf_id)
{
    (void)fd;
    CHECK(depth == 24 && bpp == 32 && pitch >= width * 4 && bo_handle);
    *buf_id = next_id++;
    register_fb(*buf_id, (int)width, (int)height, FALSE);
    return 0;
}
/* The connectors' DPMS property sets (an output's dpms with its property known): the last one's
 * connector and value. */
static int dpms_sets;
static uint32_t dpms_connector;
static uint64_t dpms_value;
int drmModeConnectorSetProperty(int fd, uint32_t connector_id, uint32_t property_id, uint64_t value)
{
    (void)fd;
    if (property_id == SCALE_PROP_ID) {
        CHECK(scaling_listed && connector_id == CONNECTOR_ID && value < 4);
        scaling_sets++;
        if (scaling_refused & (1u << value))
            return -EINVAL;
        scaling_kernel = value;
        return 0;
    }
    CHECK(property_id == DPMS_PROP_ID);
    dpms_sets++;
    dpms_connector = connector_id;
    dpms_value = value;
    return 0;
}
int drmModeCrtcGetGamma(int fd, uint32_t crtc_id, uint32_t size, uint16_t *red, uint16_t *green,
                        uint16_t *blue)
{
    unreached(__func__);
}
void drmModeFreeConnector(drmModeConnectorPtr ptr)
{
    free(ptr);
}
void drmModeFreeCrtc(drmModeCrtcPtr ptr)
{
    free(ptr);
}
void drmModeFreeEncoder(drmModeEncoderPtr ptr)
{
    free(ptr);
}
void drmModeFreeFB(drmModeFBPtr ptr)
{
    free(ptr);
}
void drmModeFreeObjectProperties(drmModeObjectPropertiesPtr ptr)
{
    if (!ptr)
        return;
    free(ptr->props);
    free(ptr->prop_values);
    free(ptr);
}
void drmModeFreePlane(drmModePlanePtr ptr)
{
    unreached(__func__);
}
void drmModeFreePlaneResources(drmModePlaneResPtr ptr)
{
    CHECK(!ptr);
}
void drmModeFreeProperty(drmModePropertyPtr ptr)
{
    free(ptr);
}
void drmModeFreePropertyBlob(drmModePropertyBlobPtr ptr)
{
    CHECK(!ptr); /* output_destroy: no EDID read */
}
void drmModeFreeResources(drmModeResPtr ptr)
{
    if (!ptr)
        return;
    free(ptr->connectors);
    free(ptr->crtcs);
    free(ptr);
}
/* At PreInit: a connected connector with its one mode, driven by its own encoder; the arrays live
 * in the record's block (drmModeFreeConnector frees it). */
drmModeConnectorPtr drmModeGetConnector(int fd, uint32_t connectorId)
{
    struct block {
        drmModeConnector k;
        drmModeModeInfo mode;
        uint32_t encoder;
    } *b = calloc(1, sizeof(*b));
    const int i = connectorId == CONNECTOR2_ID;
    (void)fd;
    CHECK(preinit && b != NULL && (connectorId == CONNECTOR_ID || connectorId == CONNECTOR2_ID));
    b->k.connector_id = connectorId;
    b->k.connection = connector_off[i] ? DRM_MODE_DISCONNECTED : DRM_MODE_CONNECTED;
    b->k.connector_type = i ? DRM_MODE_CONNECTOR_VGA : DRM_MODE_CONNECTOR_LVDS;
    b->k.connector_type_id = 1;
    mode_to_kernel(&connector_mode[i], &b->mode);
    b->k.count_modes = connector_off[i] ? 0 : 1;
    b->k.modes = &b->mode;
    b->encoder = i ? ENCODER2_ID : ENCODER_ID;
    b->k.count_encoders = 1;
    b->k.encoders = &b->encoder;
    return &b->k;
}
drmModeConnectorPtr drmModeGetConnectorCurrent(int fd, uint32_t connector_id)
{
    struct block {
        drmModeConnector k;
        uint32_t prop;
        uint64_t value;
    } *b = calloc(1, sizeof(*b));
    drmModeConnectorPtr k = &b->k;
    (void)fd;
    CHECK(b != NULL);
    k->connector_id = connector_id;
    if (scaling_listed && connector_id == CONNECTOR_ID) {
        b->prop = SCALE_PROP_ID;
        b->value = scaling_kernel;
        k->count_props = 1;
        k->props = &b->prop;
        k->prop_values = &b->value;
    }
    k->encoder_id = connector_id == CONNECTOR_ID                     ? ENCODER_ID
                    : connector_id == CONNECTOR2_ID && !vga_unrouted ? ENCODER2_ID
                                                                     : 0;
    return k;
}
drmModeCrtcPtr drmModeGetCrtc(int fd, uint32_t crtcId)
{
    drmModeCrtcPtr k = calloc(1, sizeof(*k));
    const struct mock_pipe *p = pipe_of(crtcId);
    (void)fd;
    CHECK(k != NULL);
    k->crtc_id = crtcId;
    k->buffer_id = p->fb;
    k->mode_valid = p->mode_valid;
    k->mode = p->mode;
    return k;
}
drmModeEncoderPtr drmModeGetEncoder(int fd, uint32_t encoder_id)
{
    drmModeEncoderPtr e = calloc(1, sizeof(*e));
    (void)fd;
    CHECK(e != NULL);
    e->encoder_id = encoder_id;
    e->crtc_id = encoder_id == ENCODER_ID ? CRTC0_ID : encoder_id == ENCODER2_ID ? CRTC1_ID : 0;
    e->possible_crtcs = encoder_id == ENCODER_ID ? 1u : encoder_id == ENCODER2_ID ? 2u : 0;
    return e;
}
/* A console framebuffer as a master's GETFB reports it: with a GEM handle opened on the fd. */
drmModeFBPtr drmModeGetFB(int fd, uint32_t bufferId)
{
    drmModeFBPtr f = calloc(1, sizeof(*f));
    (void)fd;
    CHECK(preinit && f != NULL && bufferId == INITIAL_FB);
    f->fb_id = bufferId;
    f->width = 1024;
    f->height = 768;
    f->pitch = 4096;
    f->bpp = 32;
    f->depth = 24;
    f->handle = CONSOLE_HANDLE;
    console_handles++;
    return f;
}
drmModePlanePtr drmModeGetPlane(int fd, uint32_t plane_id)
{
    unreached(__func__);
}
/* No plane list: no CRTC turns its plane (find_turn at PreInit). */
drmModePlaneResPtr drmModeGetPlaneResources(int fd)
{
    CHECK(preinit);
    return NULL;
}
/* The scaling mode's enum, in one block (drmModeFreeProperty frees it). */
drmModePropertyPtr drmModeGetProperty(int fd, uint32_t propertyId)
{
    static const char *const names[] = {"None", "Full", "Center", "Full aspect"};
    static const uint64_t poulsbo[] = {DRM_MODE_SCALE_FULLSCREEN, DRM_MODE_SCALE_ASPECT};
    struct block {
        drmModePropertyRes p;
        struct drm_mode_property_enum enums[4];
    } *b = calloc(1, sizeof(*b));
    (void)fd;
    CHECK(b != NULL && propertyId == SCALE_PROP_ID);
    b->p.prop_id = propertyId;
    snprintf(b->p.name, sizeof(b->p.name), "scaling mode");
    b->p.flags = DRM_MODE_PROP_ENUM;
    b->p.count_enums = scaling_poulsbo ? 2 : 4;
    b->p.enums = b->enums;
    for (int i = 0; i < b->p.count_enums; i++) {
        b->enums[i].value = scaling_poulsbo ? poulsbo[i] : (uint64_t)i;
        snprintf(b->enums[i].name, sizeof(b->enums[i].name), "%s", names[b->enums[i].value]);
    }
    return &b->p;
}
drmModePropertyBlobPtr drmModeGetPropertyBlob(int fd, uint32_t blob_id)
{
    unreached(__func__);
}
drmModeResPtr drmModeGetResources(int fd)
{
    drmModeResPtr r = calloc(1, sizeof(*r));
    (void)fd;
    CHECK(r != NULL);
    r->count_connectors = 2;
    r->connectors = calloc(2, sizeof(uint32_t));
    CHECK(r->connectors != NULL);
    r->connectors[0] = CONNECTOR_ID;
    r->connectors[1] = CONNECTOR2_ID;
    r->count_crtcs = 2;
    r->crtcs = calloc(2, sizeof(uint32_t));
    CHECK(r->crtcs != NULL);
    r->crtcs[0] = CRTC0_ID;
    r->crtcs[1] = CRTC1_ID;
    r->max_width = r->max_height = 4096;
    return r;
}
/* The hardware cursor: per pipe the buffer SetCursor names (0: hidden) and the image's first and
 * last pixels as SetCursor read them (Poulsbo copies the buffer at SetCursor; Oak Trail scans the
 * named buffer itself), the calls, and the moves. */
static uint32_t cursor_image[2][POULSBACK_CURSOR_SIZE * POULSBACK_CURSOR_SIZE];
static struct {
    uint32_t handle, copied[2];
    int sets, moves;
} cursor_pipe[2];
static uint32_t *cursor_buffer(uint32_t handle)
{
    CHECK(handle == 901 || handle == 902);
    return cursor_image[handle - 901];
}
/* The input thread's lock (a recursive mutex in the server): its depth and the moves under it. */
static int input_depth, locked_moves;
void input_lock(void)
{
    input_depth++;
}
void input_unlock(void)
{
    CHECK(input_depth > 0);
    input_depth--;
}
int drmModeMoveCursor(int fd, uint32_t crtcId, int x, int y)
{
    CHECK(crtcId == CRTC0_ID || crtcId == CRTC1_ID);
    cursor_pipe[crtcId == CRTC1_ID].moves++;
    locked_moves += input_depth > 0;
    return 0;
}
drmModeObjectPropertiesPtr drmModeObjectGetProperties(int fd, uint32_t object_id,
                                                      uint32_t object_type)
{
    drmModeObjectPropertiesPtr p = calloc(1, sizeof(*p));
    (void)fd;
    CHECK(p != NULL && object_id == PLANE0_ID && object_type == DRM_MODE_OBJECT_PLANE);
    p->count_props = 1;
    p->props = calloc(1, sizeof(uint32_t));
    p->prop_values = calloc(1, sizeof(uint64_t));
    CHECK(p->props != NULL && p->prop_values != NULL);
    p->props[0] = ROT_PROP_ID;
    p->prop_values[0] = hw_plane_rotation;
    return p;
}
int drmModeObjectSetProperty(int fd, uint32_t object_id, uint32_t object_type, uint32_t property_id,
                             uint64_t value)
{
    (void)fd;
    CHECK(object_id == PLANE0_ID && object_type == DRM_MODE_OBJECT_PLANE &&
          property_id == ROT_PROP_ID);
    if (fail_plane_turn && value == DRM_MODE_ROTATE_180) {
        errno = EOPNOTSUPP;
        return -1;
    }
    hw_plane_rotation = value;
    return 0;
}
int drmModeRmFB(int fd, uint32_t bufferId)
{
    struct mock_fb *f = find_fb(bufferId);
    (void)fd;
    CHECK(f != NULL && f->alive);
    if (bufferId == pipes[0].fb || bufferId == pipes[1].fb) {
        rmfb_shown++;
        errno = EBUSY;
        return -1;
    }
    f->alive = FALSE;
    return 0;
}
int drmModeSetCrtc(int fd, uint32_t crtcId, uint32_t bufferId, uint32_t x, uint32_t y,
                   uint32_t *connectors, int count, drmModeModeInfoPtr mode)
{
    struct mock_pipe *p = pipe_of(crtcId);
    const int index = (int)(p - pipes);
    struct mock_fb *next = find_fb(bufferId), *cur = find_fb(p->fb);
    (void)fd;
    (void)x;
    (void)y;
    (void)connectors;
    p->set_crtcs++;
    /* The CRTC off: refused under a shown typed framebuffer; a legacy one's owner finishes once
     * the last typed image has retired (a frame after its RmFB: retire_busy refusals). */
    if (!bufferId) {
        CHECK(!count && !mode);
        if ((cur && cur->typed) || retire_busy) {
            retire_busy -= retire_busy > 0;
            errno = EBUSY;
            return -1;
        }
        p->fb = 0;
        p->mode_valid = FALSE;
        p->owner = 0;
        return 0;
    }
    CHECK(count > 0 && mode != NULL && !undrawn);
    if (fail_set_crtc_count > 0) {
        fail_set_crtc_count--;
        errno = fail_set_crtc_errno;
        return -1;
    }
    if ((fail_set_crtc_mode_w && mode->hdisplay == fail_set_crtc_mode_w) ||
        fail_set_crtc_pipe == index + 1 || (!index && fail_pipe_a_at > 0 && !--fail_pipe_a_at)) {
        errno = EIO;
        return -1;
    }
    if (!next || !next->alive) {
        errno = ENOENT;
        return -1;
    }
    /* Kernel typed-display rules: a typed FB maps into one pipe only, must match the mode's size
     * and never changes the pipe's mode directly. */
    if (next->typed && next->pipe >= 0 && next->pipe != index) {
        errno = EXDEV;
        return -1;
    }
    if (next->typed && (next->width != mode->hdisplay || next->height != mode->vdisplay)) {
        errno = EINVAL;
        return -1;
    }
    /* Its pitch: the legacy framebuffer's (the one shown, or the owner's under a typed one) where
     * it holds the mode's row, or that row aligned to 128 bytes (psb_check_typed). */
    if (next->typed) {
        const struct mock_fb *legacy = cur && !cur->typed ? cur : find_fb(p->owner);
        const uint32_t row = (uint32_t)mode->hdisplay * 4, aligned = (row + 127) & ~127u;
        const uint32_t source = legacy && legacy->pitch >= row ? legacy->pitch : aligned;
        if (next->pitch != source && next->pitch != aligned) {
            errno = EINVAL;
            return -1;
        }
    }
    if (next->typed && cur && cur->typed && p->mode_valid && !same_timings(&p->mode, mode)) {
        errno = EOPNOTSUPP;
        return -1;
    }
    if (next->typed && console_16 && p->fb == INITIAL_FB) {
        errno = EOPNOTSUPP;
        return -1;
    }
    if (!next->typed && cur && cur->typed && p->owner &&
        (bufferId != p->owner || (p->mode_valid && !same_timings(&p->mode, mode)))) {
        errno = EOPNOTSUPP;
        return -1;
    }
    if (next->typed && cur && !cur->typed)
        p->owner = p->fb;
    else if (!next->typed && cur && !cur->typed)
        p->owner = 0;
    if (next->typed)
        next->pipe = index;
    p->fb = bufferId;
    p->mode = *mode;
    p->mode_valid = TRUE;
    return 0;
}
int drmModeSetCursor(int fd, uint32_t crtcId, uint32_t bo_handle, uint32_t width, uint32_t height)
{
    const int pipe = crtcId == CRTC1_ID;
    CHECK((crtcId == CRTC0_ID || pipe) && width == POULSBACK_CURSOR_SIZE &&
          height == POULSBACK_CURSOR_SIZE);
    cursor_pipe[pipe].handle = bo_handle;
    cursor_pipe[pipe].sets++;
    if (bo_handle) {
        const uint32_t *image = cursor_buffer(bo_handle);
        cursor_pipe[pipe].copied[0] = image[0];
        cursor_pipe[pipe].copied[1] = image[POULSBACK_CURSOR_SIZE * POULSBACK_CURSOR_SIZE - 1];
    }
    return 0;
}
int drmSetClientCap(int fd, uint64_t capability, uint64_t value)
{
    CHECK(preinit && capability == DRM_CLIENT_CAP_UNIVERSAL_PLANES && value == 1);
    return 0;
}
void *exaGetPixmapDriverPrivate(PixmapPtr pixmap)
{
    CHECK(!privates_gone);
    return pixmap->exa_driver_priv;
}
void poulsback_exa_flush(struct poulsback *pb)
{
    CHECK(pb == &model_pb);
    flushes++;
    undrawn = FALSE;
}
/* The BOs released before it: its flush may still draw into the front's. */
static uint32_t released_before_record;
void poulsback_exa_free_wrapped(ScreenPtr screen, struct poulsback_pixmap *priv)
{
    CHECK(screen == &model_screen && priv != NULL);
    released_before_record = released;
    free(priv);
    records--;
    freed_wrapped++;
}
static int fail_set_front; /* the call that fails, counted in set_fronts; 0 none */
Bool poulsback_exa_set_front(ScreenPtr screen, struct poulsback *pb)
{
    CHECK(screen == &model_screen && pb == &model_pb);
    return ++set_fronts != fail_set_front;
}
/* EXA's CopyArea on a scratch GC: each copy recorded. */
static RegionPtr mock_copy_area(DrawablePtr src, DrawablePtr dst, GCPtr gc, int sx, int sy, int w,
                                int h, int dx, int dy)
{
    CHECK(src == &screen_pixmap.drawable && gc->pScreen == &model_screen);
    CHECK(copy_count < (int)ARRAY_SIZE(copies));
    copies[copy_count++] = (struct copy){(PixmapPtr)dst, sx, sy, w, h, dx, dy};
    return NULL;
}
static GCOps scratch_ops = {.CopyArea = mock_copy_area};
static GCRec scratch_gc = {.ops = &scratch_ops};
GCPtr GetScratchGC(unsigned depth, ScreenPtr screen)
{
    CHECK(depth == 24 && screen == &model_screen && !scratch_gcs);
    scratch_gcs++;
    scratch_gc.pScreen = screen;
    return &scratch_gc;
}
void ValidateGC(DrawablePtr drawable, GCPtr gc)
{
    CHECK(gc == &scratch_gc && scratch_gcs == 1 && drawable != &screen_pixmap.drawable);
}
void FreeScratchGC(GCPtr gc)
{
    CHECK(gc == &scratch_gc && scratch_gcs == 1);
    scratch_gcs--;
}
DamagePtr DamageCreate(void (*report)(DamagePtr, RegionPtr, void *),
                       void (*destroy)(DamagePtr, void *), DamageReportLevel level, Bool internal,
                       ScreenPtr screen, void *closure)
{
    CHECK(!report && !destroy && level == DamageReportNone && internal && screen == &model_screen);
    CHECK(!the_damage.created);
    the_damage = (struct _damage){.created = TRUE};
    damages_made++;
    return &the_damage;
}
void DamageRegister(DrawablePtr drawable, DamagePtr damage)
{
    CHECK(damage == &the_damage && the_damage.created && !the_damage.drawable);
    CHECK(drawable == &screen_pixmap.drawable);
    the_damage.drawable = drawable;
}
void DamageUnregister(DamagePtr damage)
{
    CHECK(damage == &the_damage && the_damage.drawable);
    the_damage.drawable = NULL;
}
void DamageDestroy(DamagePtr damage)
{
    CHECK(damage == &the_damage && the_damage.created && !the_damage.drawable);
    the_damage.created = FALSE;
    damages_destroyed++;
}
static RegionRec damage_region;
RegionPtr DamageRegion(DamagePtr damage)
{
    CHECK(damage == &the_damage && the_damage.created);
    return &damage_region;
}
BoxPtr RegionRects(RegionPtr region)
{
    CHECK(region == &damage_region);
    return damage_boxes;
}
int RegionNumRects(RegionPtr region)
{
    CHECK(region == &damage_region);
    return damage_box_count;
}
void DamageEmpty(DamagePtr damage)
{
    CHECK(damage == &the_damage && the_damage.created);
    damage_box_count = 0;
    the_damage.empty = TRUE;
}
static Bool refuse_wrap;
Bool poulsback_exa_wrap_front(ScreenPtr screen, PixmapPtr pixmap,
                              const struct poulsback_front *front, int width, int height)
{
    (void)screen;
    CHECK(pixmap != NULL && front != NULL && front->handle != 0);
    pixmap->drawable.width = (unsigned short)width;
    pixmap->drawable.height = (unsigned short)height;
    return !refuse_wrap;
}
static int settles;
Bool poulsback_present_settle(struct poulsback *pb)
{
    CHECK(pb == &model_pb);
    settles++;
    return TRUE;
}
/* Mode sets and CRTCs turned off Present heard of (an unflip waiting for the front). */
static int present_changes;
void poulsback_present_display_change(struct poulsback *pb)
{
    CHECK(pb == &model_pb);
    present_changes++;
}
/* Mode sets and DPMS offs the Xv overlay heard of (poulsback_video_display_change). */
static int display_changes;
void poulsback_video_display_change(struct poulsback *pb)
{
    CHECK(pb == &model_pb);
    display_changes++;
}
void xf86CrtcConfigInit(ScrnInfoPtr scrn, const xf86CrtcConfigFuncsRec *funcs)
{
    CHECK(preinit && scrn == &model_scrn && funcs == &config_funcs);
}
xf86CrtcPtr xf86CrtcCreate(ScrnInfoPtr scrn, const xf86CrtcFuncsRec *funcs)
{
    xf86CrtcPtr crtc = calloc(1, sizeof(*crtc));
    CHECK(preinit && crtc != NULL && config.num_crtc < 2);
    crtc->scrn = scrn;
    crtc->funcs = funcs;
    config.crtc[config.num_crtc++] = crtc;
    return crtc;
}
/* Matches xorg-server's xf86Rotate.c (xf86CrtcRotate + xf86RotateDestroy + xf86RotatePrepare). */
Bool xf86CrtcRotate(xf86CrtcPtr crtc)
{
    if (crtc->rotation == RR_Rotate_0 ||
        (crtc->driverIsPerformingTransform & XF86DriverTransformOutput)) {
        if (crtc->rotatedPixmap || crtc->rotatedData) {
            crtc_shadow_destroy(crtc, crtc->rotatedPixmap, crtc->rotatedData);
            crtc->rotatedPixmap = NULL;
            crtc->rotatedData = NULL;
        }
        return TRUE;
    }
    int width = crtc->mode.HDisplay, height = crtc->mode.VDisplay;
    int old_width = crtc->rotatedPixmap ? crtc->rotatedPixmap->drawable.width : 0;
    int old_height = crtc->rotatedPixmap ? crtc->rotatedPixmap->drawable.height : 0;
    if (old_width != width || old_height != height) {
        if (crtc->rotatedPixmap || crtc->rotatedData) {
            crtc_shadow_destroy(crtc, crtc->rotatedPixmap, crtc->rotatedData);
            crtc->rotatedPixmap = NULL;
            crtc->rotatedData = NULL;
        }
        void *data = crtc_shadow_allocate(crtc, width, height);
        if (!data)
            return FALSE;
        crtc->rotatedData = data;
        crtc->rotatedPixmap = crtc_shadow_create(crtc, data, width, height);
        if (!crtc->rotatedPixmap)
            return FALSE;
        undrawn = TRUE;
    }
    return TRUE;
}
Bool xf86CrtcScreenInit(ScreenPtr screen)
{
    unreached(__func__);
}
void xf86CrtcSetScreenSubpixelOrder(ScreenPtr screen)
{
    CHECK(screen == &model_screen);
}
void xf86CrtcSetSizeRange(ScrnInfoPtr scrn, int minWidth, int minHeight, int maxWidth,
                          int maxHeight)
{
    /* The 2D core's 32-bit surface (16,256-byte rows, 4,095 rows) within the kernel's 4096. */
    CHECK(preinit && maxWidth == 4064 && maxHeight == 4095);
}
void xf86_cursors_fini(ScreenPtr screen)
{
    CHECK(screen == &model_screen);
}
Bool xf86_cursors_init(ScreenPtr screen, int max_width, int max_height, int flags)
{
    unreached(__func__);
}
Bool xf86DPMSInit(ScreenPtr screen, void (*set)(ScrnInfoPtr, int, int), int flags)
{
    unreached(__func__);
}
void xf86DPMSSet(ScrnInfoPtr scrn, int mode, int flags)
{
    unreached(__func__);
}
Bool xf86HandleColormaps(ScreenPtr screen, int maxColors, int sigRGBbits, void *loadPalette,
                         void *setOverscan, unsigned int flags)
{
    unreached(__func__);
}
void xf86_hide_cursors(ScrnInfoPtr scrn)
{
    CHECK(scrn == &model_scrn);
}
/* The server's initial configuration as far as PreInit sees it: the outputs detect reports
 * connected whose preferred mode mode_valid takes, each on the first free CRTC it can use, all at
 * 0,0 in clone (PreferCloneMode) and side by side otherwise; the screen grows to cover them, and an
 * option array is left behind. It returns TRUE when it may grow the screen, lit or not, as
 * xf86Crtc.c does (no output: a fallback screen size). */
/* The server's probe of every output, its status kept (as RandR's first answers read it). */
static int output_probes;
void xf86ProbeOutputModes(ScrnInfoPtr scrn, int maxX, int maxY)
{
    CHECK(scrn == &model_scrn && !maxX && !maxY);
    output_probes++;
    for (int o = 0; o < config.num_output; o++)
        config.output[o]->status = config.output[o]->funcs->detect(config.output[o]);
}
Bool xf86InitialConfiguration(ScrnInfoPtr scrn, Bool canGrow)
{
    int x = 0, width = 0, height = 0;
    uint32_t used = 0;
    CHECK(preinit && scrn == &model_scrn && canGrow && !config.options);
    CHECK(initial_calls < (int)ARRAY_SIZE(initial_virtual_x));
    initial_virtual_x[initial_calls] = scrn->virtualX;
    initial_clone_asked[initial_calls++] = scrn->preferClone;
    config.options = malloc(1);
    for (int c = 0; c < config.num_crtc; c++)
        config.crtc[c]->enabled = FALSE;
    for (int o = 0; o < config.num_output; o++) {
        xf86OutputPtr output = config.output[o];
        struct output_private *op = output->driver_private;
        output->crtc = NULL;
        if ((output->status = output->funcs->detect(output)) != XF86OutputStatusConnected)
            continue;
        for (int c = 0; c < config.num_crtc && !output->crtc; c++) {
            xf86CrtcPtr crtc = config.crtc[c];
            DisplayModeRec mode;
            if (!(output->possible_crtcs & (1u << c)) || (used & (1u << c)))
                continue;
            mode_from_kernel(scrn, &op->connector->modes[0], &mode);
            if (output->funcs->mode_valid(output, &mode) != MODE_OK) {
                free(mode.name);
                break;
            }
            used |= 1u << c;
            crtc->desiredMode = mode;
            crtc->desiredX = scrn->preferClone ? 0 : x;
            crtc->desiredY = 0;
            crtc->enabled = TRUE;
            output->crtc = crtc;
            x += crtc->desiredMode.HDisplay;
            width = max(width, crtc->desiredX + crtc->desiredMode.HDisplay);
            height = max(height, crtc->desiredMode.VDisplay);
        }
    }
    scrn->virtualX = max(scrn->virtualX, width);
    scrn->virtualY = max(scrn->virtualY, height);
    return TRUE;
}
xf86MonPtr xf86InterpretEDID(int scrnIndex, unsigned char *block)
{
    unreached(__func__);
}
DisplayModePtr xf86ModesAdd(DisplayModePtr modes, DisplayModePtr add)
{
    unreached(__func__);
}
xf86OutputPtr xf86OutputCreate(ScrnInfoPtr scrn, const xf86OutputFuncsRec *funcs, const char *name)
{
    xf86OutputPtr output = calloc(1, sizeof(*output));
    CHECK(preinit && output != NULL && config.num_output < 2 && name != NULL);
    output->scrn = scrn;
    output->funcs = funcs;
    config.output[config.num_output++] = output;
    return output;
}
void xf86OutputSetEDID(xf86OutputPtr output, xf86MonPtr edid)
{
    unreached(__func__);
}
Bool xf86RandR12SetRotations(ScreenPtr screen, Rotation rotations)
{
    unreached(__func__);
}
Bool xf86RandR12SetTransformSupport(ScreenPtr screen, Bool support)
{
    unreached(__func__);
}
ScrnInfoPtr xf86ScreenToScrn(ScreenPtr screen)
{
    CHECK(screen == &model_screen);
    return &model_scrn;
}
ScreenPtr xf86ScrnToScreen(ScrnInfoPtr scrn)
{
    CHECK(scrn == &model_scrn);
    return &model_screen;
}
void xf86SetModeCrtc(DisplayModePtr mode, int adjustFlags)
{
    CHECK(preinit && mode != NULL);
}
void *xnfalloc(size_t size)
{
    unreached(__func__);
}

/* Existing coverage: crtc_shadow_allocate reuse, resize replacement, and shown refusal. */
static void test_allocate_reuse_and_resize(void)
{
    struct poulsback_front *shadow;
    uint32_t kept;
    reset_model(1024, 768);
    shadow = crtc_shadow_allocate(&model_crtc, 1024, 768);
    CHECK(shadow == &private_crtc.rotated && shadow->pitch == 4096 && created == 2);
    /* Kept by a refused shadow_destroy: at the same size it is reused as it is. */
    kept = shadow->handle;
    CHECK(crtc_shadow_allocate(&model_crtc, 1024, 768) == shadow && shadow->handle == kept);
    CHECK(created == 2 && !released && !errors);
    /* The screen grows; the CRTC shows the new front, not the kept shadow. */
    screen_size(1280, 800);
    show_on(&private_crtc, &model_pb.front);
    shadow = crtc_shadow_allocate(&model_crtc, 1280, 800);
    CHECK(shadow == &private_crtc.rotated && shadow->handle != kept);
    CHECK(shadow->pitch == 5120 && shadow->size >= (size_t)5120 * 800);
    CHECK(released == 1 && !errors);
    /* A kept shadow the CRTC still shows stays, and the rotation at the new size is refused. */
    show_on(&private_crtc, shadow);
    kept = shadow->handle;
    screen_size(1024, 768);
    CHECK(!crtc_shadow_allocate(&model_crtc, 1024, 768));
    CHECK(private_crtc.rotated.handle == kept && released == 1 && errors == 1);
    /* Not the screen's size: refused, the kept shadow untouched. */
    CHECK(!crtc_shadow_allocate(&model_crtc, 800, 600) && private_crtc.rotated.handle == kept);
}

/* A console framebuffer the typed ones cannot replace: the mode set shows X's 32-bit carrier
 * first and the front over it; console_back puts the console's framebuffer and mode back, and the
 * carrier goes. */
static void test_carrier_under_16bit_console(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    uint32_t carrier;
    reset_model(1280, 800);
    hw_fb = INITIAL_FB;
    hw_mode = private_crtc.initial_mode;
    private_crtc.shown = private_crtc.front = 0;
    private_crtc.console_xrgb = FALSE;
    console_16 = TRUE;
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    carrier = private_crtc.carrier.fb;
    CHECK(carrier && private_crtc.home == carrier && dumbs == 1);
    CHECK(hw_fb == model_pb.front.fb[0] && private_crtc.front == model_pb.front.fb[0]);
    /* The same mode again keeps the carrier. */
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    CHECK(private_crtc.carrier.fb == carrier && dumbs == 1);
    /* LeaveVT: typed back to the carrier (the owner's), then the console's in its mode. */
    poulsback_display_leave_vt(&model_scrn);
    CHECK(hw_fb == INITIAL_FB && same_timings(&hw_mode, &private_crtc.initial_mode));
    CHECK(private_crtc.home == 0 && owner_legacy == 0 && private_crtc.front == 0);
    /* EnterVT's mode set reuses the carrier; CloseScreen gives the console back and frees it. */
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    CHECK(private_crtc.carrier.fb == carrier && hw_fb == model_pb.front.fb[0] &&
          owner_legacy == carrier);
    poulsback_display_close_screen(&model_screen, &model_pb);
    CHECK(hw_fb == INITIAL_FB && !fb_alive(carrier) && dumbs == 0 && !errors);
    console_16 = FALSE;
    private_crtc.console_xrgb = TRUE;
}

/* A CRTC the console left unlit (no console framebuffer): X shows its front over its own carrier,
 * and X leaving turns the CRTC off again; CloseScreen frees the carrier. */
static void test_unlit_crtc_goes_off(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    uint32_t carrier;
    reset_model(1280, 800);
    private_crtc.initial_fb = 0;
    hw_fb = 0;
    hw_mode_valid = FALSE;
    owner_legacy = 0;
    private_crtc.shown = private_crtc.front = 0;
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    carrier = private_crtc.carrier.fb;
    CHECK(carrier && hw_fb == model_pb.front.fb[0] && owner_legacy == carrier && dumbs == 1);
    retire_busy = 2;
    poulsback_display_leave_vt(&model_scrn);
    CHECK(retire_busy == 0);
    CHECK(hw_fb == 0 && !hw_mode_valid && owner_legacy == 0 && private_crtc.home == 0);
    poulsback_display_close_screen(&model_screen, &model_pb);
    CHECK(hw_fb == 0 && !fb_alive(carrier) && dumbs == 0 && !errors);
    /* A retirement that outlasts the retries: the shown carrier stays for X's file to free. */
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    carrier = private_crtc.carrier.fb;
    retire_busy = 100;
    poulsback_display_close_screen(&model_screen, &model_pb);
    CHECK(hw_fb == carrier && fb_alive(carrier));
    retire_busy = 0;
    private_crtc.carrier = (struct poulsback_carrier){0};
    private_crtc.initial_fb = INITIAL_FB;
}

/* Case 1: 180-degree shadow at 1024x768, screen resizes to 1280x800, unrotated mode set.
 * crtc_shadow_destroy cannot switch to the 1280x800 front on the 1024x768 mode (-EINVAL), so the
 * shadow is kept; show_front then changes mode through initial_fb and shows the 1280x800 front.
 * The kept shadow's BO must be released before CloseScreen. */
static void test_resize_unrotate_releases_shadow(void)
{
    DisplayModeRec m1024 = make_mode("1024x768", 1024, 768);
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    uint32_t shadow_fb;
    reset_model(1024, 768);
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
    CHECK(private_crtc.rotated.handle != 0 && private_crtc.rotated.fb[0] != 0);
    CHECK(model_crtc.rotatedData == &private_crtc.rotated && model_crtc.rotatedPixmap != NULL);
    shadow_fb = private_crtc.rotated.fb[0];
    CHECK(hw_fb == shadow_fb && private_crtc.front == shadow_fb);

    /* config_resize replaces pb->front while the CRTC still shows the 1024x768 shadow. */
    screen_size(1280, 800);
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    CHECK(model_crtc.rotatedData == NULL && model_crtc.rotatedPixmap == NULL);
    CHECK(hw_fb == model_pb.front.fb[0] && private_crtc.front == model_pb.front.fb[0]);
    CHECK(private_crtc.rotated.handle == 0 && private_crtc.rotated.fb[0] == 0);
    CHECK(!fb_alive(shadow_fb) && released == 1 && !errors);
}

/* Case 2: same-size unrotate where crtc_shadow_destroy's set_crtc fails transiently (EBUSY),
 * keeping the shadow with fb != 0, and show_front then succeeds without drop_scanouts. */
static void test_same_size_unrotate_releases_kept_shadow(void)
{
    DisplayModeRec m1024 = make_mode("1024x768", 1024, 768);
    uint32_t shadow_fb;
    reset_model(1024, 768);
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
    shadow_fb = private_crtc.rotated.fb[0];
    CHECK(private_crtc.rotated.handle != 0 && hw_fb == shadow_fb);

    /* set_crtc retries 15 times on EBUSY: fail all 15 in crtc_shadow_destroy so the shadow is
     * kept, then let show_front's set_crtc succeed at the same mode. */
    fail_set_crtc_count = 15;
    fail_set_crtc_errno = EBUSY;
    paused_ns = 0;
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
    /* 14 pauses between the 15 tries, each its whole 20 ms though a signal cut it short */
    CHECK(paused_ns == 14 * 20000000LL);
    CHECK(model_crtc.rotatedData == NULL && model_crtc.rotatedPixmap == NULL);
    CHECK(hw_fb == model_pb.front.fb[0] && private_crtc.front == model_pb.front.fb[0]);
    CHECK(private_crtc.rotated.handle == 0 && private_crtc.rotated.fb[0] == 0);
    CHECK(!fb_alive(shadow_fb) && released == 1 && !errors);
}

/* Case 3: first unrotated mode set fails completely (CRTC still shows the kept shadow, so it
 * must stay alive); a later unrotated mode set succeeds and releases it. */
static void test_failed_unrotate_then_later_unrotate(void)
{
    DisplayModeRec m1024 = make_mode("1024x768", 1024, 768);
    uint32_t shadow_handle, shadow_fb;
    reset_model(1024, 768);
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
    shadow_handle = private_crtc.rotated.handle;
    shadow_fb = private_crtc.rotated.fb[0];

    /* Fail both crtc_shadow_destroy and show_front (EIO does not retry). */
    fail_set_crtc_count = 2;
    fail_set_crtc_errno = EIO;
    CHECK(!crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
    CHECK(model_crtc.rotatedData == NULL && model_crtc.rotatedPixmap == NULL);
    CHECK(hw_fb == shadow_fb && private_crtc.front == shadow_fb);
    CHECK(private_crtc.rotated.handle == shadow_handle && private_crtc.rotated.fb[0] == shadow_fb);
    CHECK(fb_alive(shadow_fb) && released == 0 && errors == 1);

    /* Later unrotated mode set succeeds: now the kept shadow must be released. */
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
    CHECK(hw_fb == model_pb.front.fb[0] && private_crtc.front == model_pb.front.fb[0]);
    CHECK(private_crtc.rotated.handle == 0 && private_crtc.rotated.fb[0] == 0);
    CHECK(!fb_alive(shadow_fb) && released == 1);
}

/* Case 4 (independent drop_scanouts proof): mode-changing unrotate fails in set_mode right
 * after drop_scanouts (so crtc_set_mode_major returns FALSE without reaching its tail release).
 * drop_scanouts itself must have released the unused kept shadow. */
static void test_drop_scanouts_releases_kept_shadow_on_failed_mode_change(void)
{
    DisplayModeRec m1024 = make_mode("1024x768", 1024, 768);
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    uint32_t shadow_fb;
    reset_model(1024, 768);
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
    shadow_fb = private_crtc.rotated.fb[0];
    CHECK(private_crtc.rotated.handle != 0 && hw_fb == shadow_fb);

    screen_size(1280, 800);
    /* Fail set_crtc for the new 1280x800 mode on initial_fb (after drop_scanouts has run). */
    fail_set_crtc_mode_w = 1280;
    CHECK(!crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    CHECK(hw_fb == INITIAL_FB && private_crtc.front == 0);
    CHECK(private_crtc.rotated.handle == 0 && private_crtc.rotated.fb[0] == 0);
    CHECK(!fb_alive(shadow_fb) && released == 1 && errors == 1);
}

/* Active rotated shadow across a mode change (drop_scanouts runs while rotatedData != NULL): the
 * shadow BO must stay alive, its old FB dropped by drop_scanouts, and a fresh FB added by
 * show_front on the new mode (the same size in other timings). */
static void test_active_shadow_survives_mode_change(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800), m1280b = m1280;
    uint32_t shadow_handle, shadow_fb;
    m1280b.Clock += 1000;
    reset_model(1024, 768);
    screen_size(1280, 800);
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_180, 0, 0));
    shadow_handle = private_crtc.rotated.handle;
    shadow_fb = private_crtc.rotated.fb[0];
    CHECK(shadow_handle != 0 && shadow_fb != 0 && add_fb_calls == 1);
    CHECK(model_crtc.rotatedData == &private_crtc.rotated && model_crtc.rotatedPixmap != NULL);
    CHECK(hw_fb == shadow_fb && private_crtc.front == shadow_fb);
    CHECK(crtc_set_mode_major(&model_crtc, &m1280b, RR_Rotate_180, 0, 0));
    CHECK(private_crtc.rotated.handle == shadow_handle && add_fb_calls == 2);
    CHECK(!fb_alive(shadow_fb) && fb_alive(private_crtc.rotated.fb[0]));
    CHECK(hw_fb == private_crtc.rotated.fb[0] && private_crtc.front == hw_fb);
    CHECK(released == 0 && !errors);
    /* Clean up the active shadow pixmap. */
    crtc_shadow_destroy(&model_crtc, model_crtc.rotatedPixmap, model_crtc.rotatedData);
    model_crtc.rotatedPixmap = NULL;
    model_crtc.rotatedData = NULL;
}

/* Hardware plane turn (RR_Rotate_180 with rotation_prop) shows pb->front without rotatedData:
 * defensively releases any kept shadow; when plane_turn(..., TRUE) fails, fallback clears
 * rotation_prop, allocates and shows the software shadow, and keeps it alive. */
static void test_plane_turn_and_fallback(void)
{
    DisplayModeRec m1024 = make_mode("1024x768", 1024, 768);
    uint32_t shadow_fb;
    reset_model(1024, 768);
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
    shadow_fb = private_crtc.rotated.fb[0];

    /* Force kept shadow on failed unrotate. */
    fail_set_crtc_count = 2;
    fail_set_crtc_errno = EIO;
    CHECK(!crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
    CHECK(private_crtc.rotated.handle != 0);

    /* Defensive check: hardware plane turn shows pb->front and releases a kept shadow. */
    private_crtc.plane = PLANE0_ID;
    private_crtc.rotation_prop = ROT_PROP_ID;
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
    CHECK(hw_plane_rotation == DRM_MODE_ROTATE_180);
    CHECK(model_crtc.rotatedData == NULL && hw_fb == model_pb.front.fb[0]);
    CHECK(private_crtc.rotated.handle == 0 && private_crtc.rotated.fb[0] == 0);
    CHECK(!fb_alive(shadow_fb) && released == 1);

    /* Plane-turn failure falls back to the software shadow and must not release it. */
    reset_model(1024, 768);
    private_crtc.plane = PLANE0_ID;
    private_crtc.rotation_prop = ROT_PROP_ID;
    fail_plane_turn = TRUE;
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
    CHECK(private_crtc.rotation_prop == 0);
    CHECK(model_crtc.rotatedData == &private_crtc.rotated && model_crtc.rotatedPixmap != NULL);
    CHECK(private_crtc.rotated.handle != 0 && hw_fb == private_crtc.rotated.fb[0]);
    CHECK(fb_alive(private_crtc.rotated.fb[0]) && released == 0 && !errors);
    crtc_shadow_destroy(&model_crtc, model_crtc.rotatedPixmap, model_crtc.rotatedData);
    model_crtc.rotatedPixmap = NULL;
    model_crtc.rotatedData = NULL;
}

/* Still-shown guard, rotatedPixmap-only (xf86CrtcRotate bail2->bail1) guard + CloseScreen hand-off,
 * and rotatedData-only (ScreenInit pre-root) guard. */
static void test_guards_keep_shown_or_wrapped_shadow(void)
{
    DisplayModeRec m1024 = make_mode("1024x768", 1024, 768);
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    uint32_t shadow_handle, shadow_fb;
    PixmapPtr pixmap;
    reset_model(1024, 768);
    config.num_crtc = 2;
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
    shadow_handle = private_crtc.rotated.handle;
    shadow_fb = private_crtc.rotated.fb[0];

    /* Force kept shadow on CRTC 0, then mark CRTC 1 as still showing shadow_fb. */
    fail_set_crtc_count = 2;
    fail_set_crtc_errno = EIO;
    CHECK(!crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
    private_crtc2.front = shadow_fb;
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
    CHECK(private_crtc.rotated.handle == shadow_handle && fb_alive(shadow_fb) && released == 0);

    /* Once CRTC 1 stops showing it, the next unrotated mode set releases it. */
    private_crtc2.front = 0;
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
    CHECK(private_crtc.rotated.handle == 0 && !fb_alive(shadow_fb) && released == 1);

    /* xf86CrtcRotate bail2->bail1 can leave rotatedPixmap != NULL with rotatedData == NULL:
     * drop_scanouts must remove the FB but keep the BO while the pixmap still wraps it. */
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
    shadow_handle = private_crtc.rotated.handle;
    shadow_fb = private_crtc.rotated.fb[0];
    model_crtc.rotatedData = NULL;
    CHECK(model_crtc.rotatedPixmap != NULL);
    hw_fb = INITIAL_FB;
    drop_scanouts(&model_scrn, 0);
    CHECK(private_crtc.rotated.handle == shadow_handle && private_crtc.rotated.fb[0] == 0 &&
          !fb_alive(shadow_fb) && released == 1);
    /* An unrotated mode set runs xf86RotateDestroy(pixmap, NULL): crtc_shadow_destroy frees the
     * pixmap and releases c->rotated (via pixmap != NULL). */
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
    CHECK(model_crtc.rotatedPixmap == NULL && private_crtc.rotated.handle == 0 && released == 2);
    CHECK(!freed_wrapped && !records); /* X still has the pixmap's record: it goes through EXA */

    /* CloseScreen hand-off when rotatedPixmap != NULL && rotatedData == NULL (at initial_mode,
     * without drop_scanouts): poulsback_display_close_screen restores initial_fb and leaves
     * c->rotated for xf86RotateCloseScreen -> crtc_shadow_destroy(crtc, pixmap, NULL), which frees
     * c->shadow and releases c->rotated. */
    reset_model(1280, 800);
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_180, 0, 0));
    shadow_handle = private_crtc.rotated.handle;
    shadow_fb = private_crtc.rotated.fb[0];
    model_crtc.rotatedData = NULL;
    CHECK(model_crtc.rotatedPixmap != NULL);
    model_screen.root = NULL;
    privates_gone = TRUE;
    model_pb.closing = TRUE;
    poulsback_display_close_screen(&model_screen, &model_pb);
    CHECK(hw_fb == INITIAL_FB && private_crtc.rotated.handle == shadow_handle &&
          fb_alive(shadow_fb) && released == 0);
    pixmap = model_crtc.rotatedPixmap;
    crtc_shadow_destroy(&model_crtc, pixmap, NULL);
    model_crtc.rotatedPixmap = NULL;
    free(pixmap);
    CHECK(freed_wrapped == 1 && !records && private_crtc.rotated.handle == 0 &&
          private_crtc.rotated.fb[0] == 0 && !fb_alive(shadow_fb) && released == 1);

    /* rotatedData != NULL && rotatedPixmap == NULL (ScreenInit pre-root state): both drop_scanouts
     * and poulsback_display_close_screen keep the BO alive for xf86Rotate. */
    reset_model(1280, 800);
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_180, 0, 0));
    shadow_handle = private_crtc.rotated.handle;
    shadow_fb = private_crtc.rotated.fb[0];
    dixDestroyPixmap(model_crtc.rotatedPixmap, 0);
    model_crtc.rotatedPixmap = NULL;
    private_crtc.shadow = NULL;
    CHECK(model_crtc.rotatedData == &private_crtc.rotated);
    poulsback_display_close_screen(&model_screen, &model_pb);
    CHECK(hw_fb == INITIAL_FB && private_crtc.rotated.handle == shadow_handle &&
          fb_alive(shadow_fb) && released == 0);
    drop_scanouts(&model_scrn, 0);
    CHECK(private_crtc.rotated.handle == shadow_handle && private_crtc.rotated.fb[0] == 0 &&
          !fb_alive(shadow_fb) && released == 0);
    crtc_shadow_destroy(&model_crtc, NULL, model_crtc.rotatedData);
    model_crtc.rotatedData = NULL;
    CHECK(private_crtc.rotated.handle == 0 && released == 1);
}

/* XLibre's order at the end: X frees EXA's privates, RandR's close hook gives the shadow back while
 * the CRTC shows it, and only then the driver's CloseScreen runs. EXA is not asked for the pixmap;
 * the CRTC goes to the front, the shadow's record, framebuffer and BO go, and the console returns. */
static void test_shadow_destroyed_before_close_screen(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    reset_model(1280, 800);
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_180, 0, 0));
    const uint32_t shadow_fb = private_crtc.rotated.fb[0];
    PixmapPtr pixmap = model_crtc.rotatedPixmap;
    CHECK(pixmap && model_crtc.rotatedData && hw_fb == shadow_fb && records == 1);
    model_screen.root = NULL;
    privates_gone = TRUE;
    CHECK(!model_pb.closing);
    crtc_shadow_destroy(&model_crtc, pixmap, model_crtc.rotatedData);
    model_crtc.rotatedPixmap = NULL;
    model_crtc.rotatedData = NULL;
    CHECK(!destroyed_pixmaps && freed_wrapped == 1 && !records && !private_crtc.shadow);
    CHECK(!released_before_record);
    CHECK(hw_fb == model_pb.front.fb[0] && !fb_alive(shadow_fb) && released == 1);
    CHECK(!private_crtc.rotated.handle && !private_crtc.rotated.fb[0] && !errors);
    free(pixmap);
    model_pb.closing = TRUE;
    poulsback_display_close_screen(&model_screen, &model_pb);
    CHECK(hw_fb == INITIAL_FB && released == 1 && freed_wrapped == 1);
}

/* A shadow's pixmap that cannot take its BO goes again with its record, and the BO stays. */
static void test_refused_shadow_pixmap(void)
{
    const struct poulsback_front front = {.handle = 7};
    struct poulsback_pixmap *priv = NULL;
    reset_model(1280, 800);
    refuse_wrap = TRUE;
    CHECK(!poulsback_shadow_pixmap(&model_crtc, &front, 1280, 800, &priv) && !priv);
    refuse_wrap = FALSE;
    CHECK(destroyed_pixmaps == 1 && !released);
}

/* CloseScreen: a kept shadow is released when !pb->keep_front (at initial_mode too, where
 * drop_scanouts does not run, preventing leaks across X regeneration when xf86RotateCloseScreen
 * sees rotatedData == NULL), and kept when keep_front is set (regeneration after GPU loss). */
static void test_close_screen_kept_shadow(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    uint32_t shadow_handle, shadow_fb;
    reset_model(1280, 800);
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_180, 0, 0));
    shadow_handle = private_crtc.rotated.handle;
    shadow_fb = private_crtc.rotated.fb[0];
    fail_set_crtc_count = 2;
    fail_set_crtc_errno = EIO;
    CHECK(!crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    CHECK(private_crtc.rotated.handle == shadow_handle);

    /* keep_front == TRUE: regeneration after GPU loss leaves the kept shadow untouched. */
    model_pb.keep_front = TRUE;
    model_pb.uevents = TRUE;
    model_pb.uevent_fd = UEVENT_FD;
    removed_fds = 0;
    poulsback_display_close_screen(&model_screen, &model_pb);
    CHECK(private_crtc.rotated.handle == shadow_handle && fb_alive(shadow_fb) && released == 0);
    /* The uevent socket goes at every CloseScreen, a regeneration's too. */
    CHECK(!model_pb.uevents && removed_fds == 1);
    model_pb.uevents = TRUE;

    /* keep_front == FALSE: normal CloseScreen at initial_mode restores initial_fb without
     * drop_scanouts and releases the kept shadow. */
    model_pb.keep_front = FALSE;
    poulsback_display_close_screen(&model_screen, &model_pb);
    CHECK(hw_fb == INITIAL_FB && private_crtc.front == 0);
    CHECK(private_crtc.rotated.handle == 0 && private_crtc.rotated.fb[0] == 0);
    CHECK(!fb_alive(shadow_fb) && released == 1);
    CHECK(!model_pb.uevents && removed_fds == 2);
}

/* Pipe B lit by the console (INITIAL_FB2, 1280x800, 32-bit XRGB) beside pipe A, each CRTC with its
 * own output; then X's mode sets show the screen's front on A and B, in MODE. */
static void both_show_front(const DisplayModeRec *mode)
{
    DisplayModeRec init_mode = make_mode("1280x800", 1280, 800);
    reset_model(mode->HDisplay, mode->VDisplay);
    config.num_crtc = 2;
    config.num_output = 2;
    model_output2.crtc = &model_crtc2;
    private_crtc2.initial_fb = INITIAL_FB2;
    private_crtc2.initial_width = 1280;
    private_crtc2.initial_height = 800;
    private_crtc2.initial_pitch = 5120;
    private_crtc2.console_xrgb = TRUE;
    mode_to_kernel(&init_mode, &private_crtc2.initial_mode);
    register_fb(INITIAL_FB2, 1280, 800, FALSE);
    pipes[1].fb = INITIAL_FB2;
    pipes[1].mode = private_crtc2.initial_mode;
    pipes[1].mode_valid = TRUE;
    CHECK(crtc_set_mode_major(&model_crtc, (DisplayModePtr)mode, RR_Rotate_0, 0, 0));
    pipes[0].set_crtcs = 0;
    CHECK(crtc_set_mode_major(&model_crtc2, (DisplayModePtr)mode, RR_Rotate_0, 0, 0));
    CHECK(!pipes[0].set_crtcs && pipes[1].set_crtcs);
    pipes[1].set_crtcs = 0;
    add_fb_calls = 0;
}

/* Both CRTCs show the screen's one front through one framebuffer id each (the kernel maps an id
 * into one pipe only); the same mode again keeps both; LeaveVT gives both pipes back to the
 * console and forgets what they show. */
static void test_both_pipes_show_one_front(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    uint32_t a, b;
    both_show_front(&m1280);
    a = model_pb.front.fb[0];
    b = model_pb.front.fb[1];
    CHECK(a && b && a != b && fb_alive(a) && fb_alive(b));
    CHECK(pipes[0].fb == a && pipes[1].fb == b);
    CHECK(private_crtc.shown == a && private_crtc.front == a);
    CHECK(private_crtc2.shown == b && private_crtc2.front == b);
    CHECK(front_shown(&model_scrn, &model_pb.front));
    /* Pipe A's id on pipe B: the kernel refuses it. */
    CHECK(drmModeSetCrtc(-1, CRTC1_ID, a, 0, 0, &private_output2.id, 1, &pipes[1].mode) == -1 &&
          errno == EXDEV && pipes[1].fb == b);
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    CHECK(pipes[0].fb == a && pipes[1].fb == b && !add_fb_calls);
    poulsback_display_leave_vt(&model_scrn);
    CHECK(pipes[0].fb == INITIAL_FB && pipes[1].fb == INITIAL_FB2);
    CHECK(!private_crtc.shown && !private_crtc2.shown && !rmfb_shown && !errors);
}

/* A resize while both pipes show the old front keeps it (pb->kept). A mode change on pipe A drops
 * only pipe A's ids, and the kept front stays while pipe B shows it; pipe B's mode change, after
 * which neither pipe shows it, releases it. */
static void test_kept_front_until_neither_pipe_shows_it(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    DisplayModeRec m1024 = make_mode("1024x768", 1024, 768);
    uint32_t kept_a, kept_b;
    both_show_front(&m1280);
    model_pb.kept = model_pb.front;
    kept_a = model_pb.kept.fb[0];
    kept_b = model_pb.kept.fb[1];
    screen_size(1024, 768);
    CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
    CHECK(pipes[0].fb == model_pb.front.fb[0] && !pipes[1].set_crtcs && pipes[1].fb == kept_b);
    CHECK(model_pb.kept.handle && !model_pb.kept.fb[0] && model_pb.kept.fb[1] == kept_b);
    CHECK(!fb_alive(kept_a) && fb_alive(kept_b) && private_crtc2.shown == kept_b && !released);
    CHECK(crtc_set_mode_major(&model_crtc2, &m1024, RR_Rotate_0, 0, 0));
    CHECK(!model_pb.kept.handle && !fb_alive(kept_b) && released == 1);
    CHECK(pipes[0].fb == model_pb.front.fb[0] && pipes[1].fb == model_pb.front.fb[1]);
    CHECK(model_pb.front.fb[0] != model_pb.front.fb[1] && !rmfb_shown && !errors);
}

/* A mode change on pipe A while pipe B shows a typed image (a pixmap Present flipped there): pipe B
 * is never set and keeps its framebuffers, the front's and the pixmap's; pipe A's ids of both go,
 * and the pixmap stays listed for its pipe B id. No shown framebuffer is removed. */
static void test_mode_change_leaves_other_pipe(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800), m1280b = m1280;
    struct poulsback_pixmap pixmap = {.fd = -1};
    uint32_t front_a, front_b, pix_a, pix_b;
    m1280b.Clock += 1000;
    both_show_front(&m1280);
    front_a = model_pb.front.fb[0];
    front_b = model_pb.front.fb[1];
    pix_a = pixmap.fb[0] = next_id++;
    pix_b = pixmap.fb[1] = next_id++;
    register_fb(pix_a, 1280, 800, TRUE);
    register_fb(pix_b, 1280, 800, TRUE);
    find_fb(pix_a)->pipe = 0;
    find_fb(pix_b)->pipe = 1;
    xorg_list_add(&pixmap.scanout, &model_pb.scanouts);
    pipes[1].fb = private_crtc2.shown = pix_b;
    CHECK(crtc_set_mode_major(&model_crtc, &m1280b, RR_Rotate_0, 0, 0));
    CHECK(!pipes[1].set_crtcs && pipes[1].fb == pix_b && private_crtc2.shown == pix_b);
    CHECK(private_crtc2.front == front_b && model_pb.front.fb[1] == front_b);
    CHECK(fb_alive(front_b) && fb_alive(pix_b) && pixmap.fb[1] == pix_b);
    CHECK(!pixmap.fb[0] && !fb_alive(pix_a) && model_pb.scanouts.next == &pixmap.scanout);
    CHECK(!fb_alive(front_a) && pipes[0].fb == model_pb.front.fb[0] && pipes[0].fb != front_a);
    CHECK(private_crtc.shown == pipes[0].fb && pipes[0].mode.clock == (uint32_t)m1280b.Clock);
    CHECK(!rmfb_shown && !errors);
    xorg_list_del(&pixmap.scanout);
}

/* RandR turns CRTC B off: once a flip in flight has ended, pipe B goes back to the console's
 * framebuffer and its ids go; pipe A keeps the front. */
static void test_crtc_off_drops_its_pipe(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    uint32_t front_a, front_b;
    both_show_front(&m1280);
    front_a = model_pb.front.fb[0];
    front_b = model_pb.front.fb[1];
    settles = display_changes = present_changes = 0;
    crtc_dpms(&model_crtc2, DPMSModeOff);
    CHECK(display_changes == 1); /* the overlay drops a retained VA surface */
    CHECK(present_changes == 1); /* a waiting unflip no longer waits for this CRTC */
    CHECK(settles == 1 && !pipes[1].fb && !pipes[1].mode_valid && !model_pb.front.fb[1] &&
          !fb_alive(front_b) && !private_crtc2.home);
    CHECK(!private_crtc2.front && !private_crtc2.shown);
    CHECK(pipes[0].fb == front_a && private_crtc.shown == front_a && fb_alive(front_a));
    CHECK(!rmfb_shown && !errors);
}

/* PreInit with two connected outputs: modes of one size light both CRTCs in clone at 0,0; other
 * sizes fall back to the first output alone, from the screen size PreInit had. An output without a
 * mode X can show is not lit (its front would be over 16 MiB): the other one alone is the clone,
 * and with neither PreInit fails after trying each, though the server's configuration returns
 * TRUE every time. A disconnected VGA still has its output, unlit, with its CRTC (then hotplug). */
static void test_initial_configuration(void)
{
    xf86CrtcPtr made_crtcs[2];
    xf86OutputPtr made_outputs[2];
    xf86CrtcPtr *saved_crtcs = config.crtc;
    xf86OutputPtr *saved_outputs = config.output;
    DispRec display = {0};
    for (int differ = 0; differ < 5; differ++) {
        reset_model(1024, 768);
        preinit = TRUE;
        initial_calls = output_probes = 0;
        connector_off[1] = differ == 4;
        connector_mode[0] = make_mode("1024x768", differ ? 1280 : 1024, differ ? 800 : 768);
        connector_mode[1] = make_mode("1024x768", 1024, 768);
        if (differ == 2 || differ == 3)
            connector_mode[0] = make_mode("2560x1700", 2560, 1700);
        if (differ == 3)
            connector_mode[1] = make_mode("2560x1700", 2560, 1700);
        memset(pipes, 0, sizeof(pipes));
        pipes[0].crtc_id = CRTC0_ID;
        pipes[1].crtc_id = CRTC1_ID;
        /* The clone case starts on a lit console: PreInit reads its framebuffer. */
        pipes[0].fb = differ ? 0 : INITIAL_FB;
        pipes[0].mode_valid = !differ;
        config.crtc = made_crtcs;
        config.output = made_outputs;
        config.num_crtc = config.num_output = 0;
        config.options = NULL;
        model_scrn.display = &display;
        model_scrn.virtualX = model_scrn.virtualY = 0;
        model_scrn.preferClone = FALSE;
        CHECK(poulsback_display_pre_init(&model_scrn, &model_pb) == (differ != 3));
        /* The console framebuffer's handle is closed again: nothing pins its memory. */
        CHECK(console_handles == 0);
        if (!differ)
            CHECK(((struct poulsback_crtc *)made_crtcs[0]->driver_private)->initial_fb ==
                      INITIAL_FB &&
                  ((struct poulsback_crtc *)made_crtcs[0]->driver_private)->console_xrgb);
        CHECK(config.num_crtc == 2 && config.num_output == 2 && !model_pb.initial_output);
        CHECK(initial_calls == (differ == 3 ? 3 : 1 + (differ == 1)) && initial_clone_asked[0]);
        /* After the first output alone, the others' status is probed again: RandR's first
         * answers show the monitor connected. */
        CHECK(output_probes == (differ == 1 || differ == 3));
        CHECK(made_outputs[1]->status ==
              (differ == 4 ? XF86OutputStatusDisconnected : XF86OutputStatusConnected));
        if (differ == 4) {
            /* The disconnected VGA has its output; the panel alone is the clone. */
            CHECK(made_crtcs[0]->enabled && !made_crtcs[1]->enabled);
            CHECK(made_outputs[0]->crtc == made_crtcs[0] && !made_outputs[1]->crtc);
            CHECK(made_outputs[1]->possible_crtcs == 2u);
            test_hotplug(made_outputs);
        } else if (differ == 3) {
            CHECK(!made_crtcs[0]->enabled && !made_crtcs[1]->enabled);
        } else if (differ == 2) {
            CHECK(!made_crtcs[0]->enabled && made_crtcs[1]->enabled);
            CHECK(!made_outputs[0]->crtc && made_outputs[1]->crtc == made_crtcs[1]);
            CHECK(model_scrn.virtualX == 1024 && model_scrn.virtualY == 768);
        } else if (!differ) {
            /* Clone: both CRTCs at 0,0 in the one size, each output on its own pipe. */
            CHECK(made_crtcs[0]->enabled && made_crtcs[1]->enabled);
            CHECK(made_outputs[0]->crtc == made_crtcs[0] && made_outputs[1]->crtc == made_crtcs[1]);
            CHECK(!made_crtcs[1]->desiredX && made_crtcs[1]->desiredMode.HDisplay == 1024);
            CHECK(model_scrn.virtualX == 1024 && model_scrn.virtualY == 768);
        } else {
            /* The first output alone, the screen sized from PreInit's again (not the clone try's). */
            CHECK(initial_virtual_x[1] == 0);
            CHECK(made_crtcs[0]->enabled && !made_crtcs[1]->enabled);
            CHECK(made_outputs[0]->crtc == made_crtcs[0] && !made_outputs[1]->crtc);
            CHECK(model_scrn.virtualX == 1280 && model_scrn.virtualY == 800);
        }
        for (int i = 0; i < 2; i++) {
            output_destroy(made_outputs[i]);
            free(made_outputs[i]);
            free(made_crtcs[i]->driver_private);
            free(made_crtcs[i]);
        }
        free(config.options);
        config.options = NULL;
        preinit = FALSE;
    }
    config.crtc = saved_crtcs;
    config.output = saved_outputs;
    model_scrn.display = NULL;
}

/* The uevent socket and the events queued on it: each one's bytes and its sender's port. */
#define CARD_MAJOR 226
#define CARD_MINOR 0
struct uevent {
    const char *msg;
    size_t len;
    uint32_t pid;
};
static struct uevent uevents[4];
static int uevent_count, sockets, notify_fds, got_info, told;
static NotifyFdProcPtr uevent_notify;
static xf86OutputStatus probed[2];
static int mock_socket(int domain, int type, int protocol)
{
    CHECK(domain == AF_NETLINK && protocol == NETLINK_KOBJECT_UEVENT);
    CHECK((type & SOCK_DGRAM) && (type & SOCK_CLOEXEC) && (type & SOCK_NONBLOCK));
    sockets++;
    return UEVENT_FD;
}
static int mock_bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    const struct sockaddr_nl *nl = (const struct sockaddr_nl *)(const void *)addr;
    CHECK(fd == UEVENT_FD && len == sizeof(*nl) && nl->nl_family == AF_NETLINK);
    CHECK(nl->nl_groups == 1 && !nl->nl_pid);
    return 0;
}
static ssize_t mock_recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *from,
                             socklen_t *from_len)
{
    struct sockaddr_nl *nl = (struct sockaddr_nl *)(void *)from;
    CHECK(fd == UEVENT_FD && (flags & MSG_DONTWAIT) && *from_len == sizeof(*nl));
    if (!uevent_count) {
        errno = EAGAIN;
        return -1;
    }
    if (!uevents[0].msg) {
        /* The queue overflowed: reported once. */
        memmove(&uevents[0], &uevents[1], sizeof(uevents[0]) * 3);
        uevent_count--;
        errno = ENOBUFS;
        return -1;
    }
    const size_t n = min(len, uevents[0].len);
    memcpy(buf, uevents[0].msg, n);
    *nl = (struct sockaddr_nl){.nl_family = AF_NETLINK, .nl_pid = uevents[0].pid};
    memmove(&uevents[0], &uevents[1], sizeof(uevents[0]) * 3);
    uevent_count--;
    return (ssize_t)n;
}
static int mock_fstat(int fd, struct stat *st)
{
    CHECK(fd == model_pb.fd);
    memset(st, 0, sizeof(*st));
    st->st_rdev = makedev(CARD_MAJOR, CARD_MINOR);
    return 0;
}
Bool SetNotifyFd(int fd, NotifyFdProcPtr notify, int mask, void *data)
{
    CHECK(fd == UEVENT_FD && mask == X_NOTIFY_READ && data == &model_scrn);
    uevent_notify = notify;
    notify_fds++;
    return TRUE;
}
void RemoveNotifyFd(int fd)
{
    CHECK(fd == UEVENT_FD);
    removed_fds++;
}
/* The server's probe: every output's detect, as xf86ProbeOutputModes asks it. */
Bool RRGetInfo(ScreenPtr screen, Bool force_query)
{
    CHECK(screen == &model_screen && force_query);
    /* xf86RandR12GetInfo12 probes nothing off the VT. */
    for (int o = 0; model_scrn.vtSema && o < config.num_output; o++)
        probed[o] = config.output[o]->funcs->detect(config.output[o]);
    got_info++;
    return TRUE;
}
void RRTellChanged(ScreenPtr screen)
{
    CHECK(screen == &model_screen && got_info == told + 1);
    told++;
}
#define UEVENT_FROM(pid, text) {text, sizeof(text) - 1, pid}
#define UEVENT(text) UEVENT_FROM(0, text)

/* A disconnected connector still has its output at PreInit, which the initial configuration
 * leaves unlit. A hotplug uevent of this card probes the outputs again and tells RandR; the
 * monitor is not lit (the desktop decides). Other uevents are ignored: another header, action
 * or subsystem, no HOTPLUG, another major or minor (the render node), or a sender that is not the
 * kernel. The socket goes at CloseScreen. */
static void test_hotplug(xf86OutputPtr *made)
{
    const int set_before = pipes[0].set_crtcs + pipes[1].set_crtcs;
    removed_fds = 0;
    CHECK(made[1]->funcs->detect(made[1]) == XF86OutputStatusDisconnected);
    CHECK(!made[1]->crtc && made[0]->crtc);
    poulsback_hotplug_start(&model_scrn, &model_pb);
    CHECK(sockets == 1 && notify_fds == 1 && model_pb.uevents && uevent_notify);
    /* Ignored: each has one fault. */
#define CARD0 "@/devices/pci0000:00/0000:00:02.0/drm/card0\0"
    static const struct uevent ignored[] = {
        UEVENT("add" CARD0 "ACTION=change\0SUBSYSTEM=drm\0HOTPLUG=1\0MAJOR=226\0MINOR=0"),
        UEVENT("change@/devices/platform/x\0ACTION=change\0SUBSYSTEM=drm\0HOTPLUG=1\0"
               "MAJOR=226\0MINOR=0"),
        UEVENT("change" CARD0 "ACTION=add\0SUBSYSTEM=drm\0HOTPLUG=1\0MAJOR=226\0MINOR=0"),
        UEVENT("change" CARD0 "ACTION=change\0SUBSYSTEM=power_supply\0HOTPLUG=1\0MAJOR=226\0"
               "MINOR=0"),
        UEVENT("change" CARD0 "ACTION=change\0SUBSYSTEM=drm\0MAJOR=226\0MINOR=0"),
        UEVENT("change" CARD0 "ACTION=change\0SUBSYSTEM=drm\0HOTPLUG=1\0MAJOR=29\0MINOR=0"),
        UEVENT("change" CARD0 "ACTION=change\0SUBSYSTEM=drm\0HOTPLUG=1\0MAJOR=226\0MINOR=128"),
        UEVENT_FROM(4242, "change" CARD0 "ACTION=change\0SUBSYSTEM=drm\0HOTPLUG=1\0MAJOR=226\0"
                          "MINOR=0"),
    };
#undef CARD0
    for (unsigned i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        uevents[uevent_count++] = ignored[i];
        uevent_notify(UEVENT_FD, X_NOTIFY_READ, &model_scrn);
        CHECK(!uevent_count && !got_info && !told && !model_pb.hotplugs);
    }
    /* The monitor comes: one probe and one notice for two events in one read. */
    connector_off[1] = FALSE;
    uevents[uevent_count++] = (struct uevent)UEVENT(
        "change@/devices/pci0000:00/0000:00:02.0/drm/card0\0ACTION=change\0"
        "DEVPATH=/devices/pci0000:00/0000:00:02.0/drm/card0\0SUBSYSTEM=drm\0HOTPLUG=1\0"
        "DEVNAME=dri/card0\0DEVTYPE=drm_minor\0SEQNUM=2917\0MAJOR=226\0MINOR=0");
    uevents[uevent_count++] = uevents[0];
    uevent_notify(UEVENT_FD, X_NOTIFY_READ, &model_scrn);
    CHECK(got_info == 1 && told == 1 && model_pb.hotplugs == 1);
    CHECK(probed[0] == XF86OutputStatusConnected && probed[1] == XF86OutputStatusConnected);
    CHECK(!made[1]->crtc && pipes[0].set_crtcs + pipes[1].set_crtcs == set_before);
    /* And goes. */
    connector_off[1] = TRUE;
    uevents[uevent_count++] = (struct uevent)UEVENT(
        "change@/devices/pci0000:00/0000:00:02.0/drm/card0\0ACTION=change\0SUBSYSTEM=drm\0"
        "HOTPLUG=1\0MAJOR=226\0MINOR=0");
    uevent_notify(UEVENT_FD, X_NOTIFY_READ, &model_scrn);
    CHECK(got_info == 2 && told == 2 && probed[1] == XF86OutputStatusDisconnected);
    /* An overflowed queue may have lost one: probed again, then the event after it read. */
    uevents[uevent_count++] = (struct uevent){NULL, 0, 0};
    uevents[uevent_count++] = ignored[1];
    uevent_notify(UEVENT_FD, X_NOTIFY_READ, &model_scrn);
    CHECK(got_info == 3 && told == 3 && model_pb.hotplugs == 3 && !uevent_count);
    /* Off the VT RandR's probe finds nothing new; the server's EnterVT wrapper (xf86RandR12EnterVT:
     * the driver's EnterVT, then RRGetInfo, which tells RandR's clients) probes the monitor. */
    model_scrn.vtSema = FALSE;
    connector_off[1] = FALSE;
    uevents[uevent_count++] = (struct uevent)UEVENT(
        "change@/devices/pci0000:00/0000:00:02.0/drm/card0\0ACTION=change\0SUBSYSTEM=drm\0"
        "HOTPLUG=1\0MAJOR=226\0MINOR=0");
    uevent_notify(UEVENT_FD, X_NOTIFY_READ, &model_scrn);
    CHECK(got_info == 4 && told == 4 && probed[1] == XF86OutputStatusDisconnected);
    model_scrn.vtSema = TRUE;
    poulsback_display_enter_vt(&model_scrn);
    CHECK(got_info == 4);
    RRGetInfo(&model_screen, TRUE);
    RRTellChanged(&model_screen);
    CHECK(probed[1] == XF86OutputStatusConnected);
    connector_off[1] = TRUE;
    /* DPMS off on the VGA output without a CRTC: nothing while the kernel routes it nowhere; once
     * lit (routed) since its last probe, its record still without an encoder, it is switched. */
    struct output_private *vga = made[1]->driver_private;
    CHECK(!made[1]->crtc && vga->connector && !vga->connector->encoder_id);
    vga->dpms = DPMS_PROP_ID;
    vga_unrouted = TRUE;
    made[1]->funcs->dpms(made[1], DPMSModeOff);
    CHECK(!dpms_sets);
    vga_unrouted = FALSE;
    made[1]->funcs->dpms(made[1], DPMSModeOff);
    CHECK(dpms_sets == 1 && dpms_connector == CONNECTOR2_ID && dpms_value == DPMSModeOff);
    vga->dpms = 0;
    dpms_sets = 0;
    poulsback_hotplug_stop(&model_scrn, &model_pb);
    CHECK(removed_fds == 1 && !model_pb.uevents);
    poulsback_hotplug_stop(&model_scrn, &model_pb);
    CHECK(removed_fds == 1);
}

/* CRTC C's copy I: from the screen at SX,SY, W x H, into C's shadow at DX,DY. */
static Bool copied(int i, const struct poulsback_crtc *c, int sx, int sy, int w, int h, int dx,
                   int dy)
{
    const struct copy *k = &copies[i];
    return i < copy_count && k->dst == c->ext.pixmap && k->sx == sx && k->sy == sy && k->w == w &&
           k->h == h && k->dx == dx && k->dy == dy;
}

/* A shadow C shows: its framebuffer for C's pipe, of the shadow's (its mode's) size, on the pipe. */
/* C shows an alias of WIDTH x HEIGHT: a typed framebuffer over the screen's front itself, in its
 * pitch, and no shadow. */
static Bool shows_alias(const struct poulsback_crtc *c, int width, int height)
{
    const uint32_t fb = c->alias.fb[c->index];
    const struct mock_fb *f = find_fb(fb);
    return fb && f && f->alive && f->typed && f->width == width && f->height == height &&
           f->handle == model_pb.front.handle && f->pitch == model_pb.front.pitch &&
           c->alias.handle == model_pb.front.handle && pipes[c->index].fb == fb && c->shown == fb &&
           c->front == fb && !c->ext.front.handle && !c->ext.pixmap;
}

static Bool shows_shadow(const struct poulsback_crtc *c, int width, int height)
{
    const uint32_t fb = c->ext.front.fb[c->index];
    const struct mock_fb *f = find_fb(fb);
    return fb && f && f->alive && f->typed && f->width == width && f->height == height &&
           pipes[c->index].fb == fb && c->shown == fb && c->front == fb && c->ext.width == width &&
           c->ext.height == height && c->ext.pixmap && c->ext.pixmap->drawable.width == width &&
           c->ext.pixmap->drawable.height == height;
}

/* both_show_front's two pipes in 1280x800, then RandR's extended layout: the screen resized to
 * 3200x1080 (both CRTCs set again there, at 0,0 in 1280x800: extended), and pipe B set at 1280,0
 * in 1920x1080, as xrandr --output VGA-1 --auto --right-of LVDS-1 asks. */
static void extend(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    DisplayModeRec m1920 = make_mode("1920x1080", 1920, 1080);
    uint32_t made;
    both_show_front(&m1280);
    model_crtc.enabled = model_crtc2.enabled = TRUE;
    made = created;
    CHECK(config_resize(&model_scrn, 3200, 1080) && set_fronts == 1);
    CHECK(model_pb.width == 3200 && model_scrn.virtualX == 3200 && created == made + 3);
    CHECK(shows_shadow(&private_crtc, 1280, 800) && shows_shadow(&private_crtc2, 1280, 800));
    CHECK(!model_pb.kept.handle && copy_count == 2 &&
          copied(1, &private_crtc2, 0, 0, 1280, 800, 0, 0));
    copy_count = flushes = destroyed_pixmaps = 0;
    CHECK(crtc_set_mode_major(&model_crtc2, &m1920, RR_Rotate_0, 1280, 0));
    CHECK(destroyed_pixmaps == 1);
    destroyed_pixmaps = 0;
}

/* The extended layout: each CRTC shows its own shadow of its mode's size, filled from its part of
 * the screen before the show (B's 1280x800 one replaced by a 1920x1080 one); the old front goes
 * once neither pipe shows it, the new one is shown by none. Present's home framebuffer is the
 * shadow's. */
static void test_extended_mode_set(void)
{
    display_changes = present_changes = 0;
    extend();
    CHECK(display_changes >= 2); /* each mode set tells the overlay */
    CHECK(present_changes >= 2); /* and, once shown, Present */
    CHECK(shows_shadow(&private_crtc, 1280, 800) && shows_shadow(&private_crtc2, 1920, 1080));
    CHECK(private_crtc.ext.front.pitch == 5120 && private_crtc2.ext.front.pitch == 7680);
    CHECK(copy_count == 1 && copied(0, &private_crtc2, 1280, 0, 1920, 1080, 0, 0));
    CHECK(flushes == 1 && !scratch_gcs);
    CHECK(damages_made == 1 && the_damage.drawable == &screen_pixmap.drawable);
    CHECK(!model_pb.kept.handle && !front_shown(&model_scrn, &model_pb.front));
    CHECK(poulsback_display_home_fb(&model_crtc2) == private_crtc2.ext.front.fb[1]);
    /* 180 degrees on an extended CRTC: refused, nothing made or changed. */
    {
        DisplayModeRec m1920 = make_mode("1920x1080", 1920, 1080);
        const uint32_t made = created, fb = pipes[1].fb;
        CHECK(!crtc_set_mode_major(&model_crtc2, &m1920, RR_Rotate_180, 1280, 0));
        CHECK(created == made && pipes[1].fb == fb && !model_crtc2.rotatedData);
    }
    CHECK(!rmfb_shown && !errors);
}

/* RandR moves lit extended pipe B without changing its size (1280,0 to 1000,0) and the kernel
 * refuses: the shadow B shows is not refilled with the new crop before the refusal; it keeps its
 * pixels, B keeps showing it, and only the prepared shadow goes. Accepted, B shows a new shadow of
 * the new crop and the old one goes; set again at the same place, B's shadow is reused. */
static void test_extended_modeset_refusal_preserves_scanout(void)
{
    DisplayModeRec m1920 = make_mode("1920x1080", 1920, 1080);
    extend();
    struct poulsback_shadow live = private_crtc2.ext;
    const uint32_t live_fb = live.front.fb[1];
    CHECK(shows_shadow(&private_crtc2, 1920, 1080) && live.x == 1280 && !live.y);
    copy_count = 0;
    fail_set_crtc_pipe = 2;
    const uint32_t made = created, gone = released, logged = errors;
    CHECK(!crtc_set_mode_major(&model_crtc2, &m1920, RR_Rotate_0, 1000, 0));
    fail_set_crtc_pipe = 0;
    CHECK(model_crtc2.x == 1280 && pipes[1].fb == live_fb && private_crtc2.shown == live_fb);
    CHECK(private_crtc2.ext.pixmap == live.pixmap &&
          private_crtc2.ext.front.handle == live.front.handle);
    CHECK(private_crtc2.ext.x == 1280 && fb_alive(live_fb));
    for (int i = 0; i < copy_count; i++)
        CHECK(copies[i].dst != live.pixmap);            /* the live shadow's pixels stay */
    CHECK(created == made + 1 && released == gone + 1); /* the prepared shadow came and went */
    CHECK(errors == logged + 1);                        /* the refusal, logged */
    /* Accepted: a new shadow of the new crop. */
    copy_count = 0;
    CHECK(crtc_set_mode_major(&model_crtc2, &m1920, RR_Rotate_0, 1000, 0));
    CHECK(shows_shadow(&private_crtc2, 1920, 1080) && private_crtc2.ext.x == 1000);
    CHECK(private_crtc2.ext.pixmap != live.pixmap && !fb_alive(live_fb));
    CHECK(copy_count == 1 && copied(0, &private_crtc2, 1000, 0, 1920, 1080, 0, 0));
    /* The same place again: the mapped shadow is reused. */
    struct poulsback_shadow moved = private_crtc2.ext;
    const uint32_t before = created;
    CHECK(crtc_set_mode_major(&model_crtc2, &m1920, RR_Rotate_0, 1000, 0));
    CHECK(private_crtc2.ext.pixmap == moved.pixmap && created == before);
    CHECK(shows_shadow(&private_crtc2, 1920, 1080));
    CHECK(!rmfb_shown && errors == logged + 1);
}

/* Before X sleeps: the damaged boxes that meet a CRTC, clipped to it and moved to its origin; one
 * outside both (below the panel, left of the monitor) copies nothing; the damage is emptied. */
static void test_extended_damage_copies(void)
{
    extend();
    copy_count = 0;
    damage_boxes[0] = (BoxRec){1300, 10, 1400, 50};   /* inside B */
    damage_boxes[1] = (BoxRec){100, 900, 200, 950};   /* outside both */
    damage_boxes[2] = (BoxRec){1200, 100, 1400, 200}; /* across A and B */
    damage_box_count = 3;
    poulsback_display_copy_extended(&model_screen);
    CHECK(copy_count == 3 && copied(0, &private_crtc, 1200, 100, 80, 100, 1200, 100));
    CHECK(copied(1, &private_crtc2, 1300, 10, 100, 40, 20, 10) &&
          copied(2, &private_crtc2, 1280, 100, 120, 100, 0, 100));
    CHECK(the_damage.empty && !damage_box_count && !scratch_gcs && damages_made == 1);
    /* Only the box outside both: no copy, no scratch GC. */
    copy_count = 0;
    damage_boxes[0] = (BoxRec){100, 900, 200, 950};
    damage_box_count = 1;
    poulsback_display_copy_extended(&model_screen);
    CHECK(!copy_count && !scratch_gcs);
    CHECK(!rmfb_shown && !errors);
}

/* LeaveVT gives both pipes back to the console: the shadows' framebuffers go, their BOs, pixmaps
 * and the damage stay; EnterVT's mode sets show them again, filled again. */
static void test_extended_vt_switch(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    DisplayModeRec m1920 = make_mode("1920x1080", 1920, 1080);
    uint32_t a, b, made;
    PixmapPtr pa, pb;
    extend();
    a = private_crtc.ext.front.handle;
    b = private_crtc2.ext.front.handle;
    pa = private_crtc.ext.pixmap;
    pb = private_crtc2.ext.pixmap;
    made = created;
    poulsback_display_leave_vt(&model_scrn);
    CHECK(pipes[0].fb == INITIAL_FB && pipes[1].fb == INITIAL_FB2);
    CHECK(!private_crtc.ext.front.fb[0] && !private_crtc2.ext.front.fb[1]);
    CHECK(private_crtc.ext.front.handle == a && private_crtc2.ext.front.handle == b);
    CHECK(the_damage.created && !destroyed_pixmaps);
    copy_count = 0;
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    CHECK(crtc_set_mode_major(&model_crtc2, &m1920, RR_Rotate_0, 1280, 0));
    CHECK(created == made && private_crtc.ext.front.handle == a &&
          private_crtc2.ext.front.handle == b);
    CHECK(private_crtc.ext.pixmap == pa && private_crtc2.ext.pixmap == pb);
    CHECK(shows_shadow(&private_crtc, 1280, 800) && shows_shadow(&private_crtc2, 1920, 1080));
    CHECK(copy_count == 2 && copied(1, &private_crtc2, 1280, 0, 1920, 1080, 0, 0));
    CHECK(damages_made == 1 && !rmfb_shown && !errors);
}

/* B turned off (a monitor unplugged and dropped from the layout): back to its legacy framebuffer,
 * then off in the kernel, its shadow released, its carrier kept; A's stays and the damage copies
 * only into it. B lit again later is an unlit CRTC's mode set. The screen back at 1280x800 and A
 * in clone (0,0 in the screen's size): A shows the front, its shadow goes; with no extended CRTC
 * left the damage goes. */
static void test_extended_release(void)
{
    uint32_t shadow_a, shadow_b, carrier;
    extend();
    shadow_a = private_crtc.ext.front.fb[0];
    shadow_b = private_crtc2.ext.front.fb[1];
    carrier = private_crtc2.carrier.fb;
    model_crtc2.enabled = FALSE;
    crtc_dpms(&model_crtc2, DPMSModeOff);
    CHECK(!pipes[1].fb && !pipes[1].mode_valid && fb_alive(carrier) && !private_crtc2.home);
    CHECK(!private_crtc2.front && !private_crtc2.ext.front.handle);
    CHECK(!private_crtc2.ext.pixmap && !fb_alive(shadow_b) && destroyed_pixmaps == 1);
    {
        DisplayModeRec m1920 = make_mode("1920x1080", 1920, 1080);
        CHECK(crtc_set_mode_major(&model_crtc2, &m1920, RR_Rotate_0, 1280, 0));
        CHECK(shows_shadow(&private_crtc2, 1920, 1080) && private_crtc2.carrier.fb == carrier);
        model_crtc2.enabled = FALSE;
        crtc_dpms(&model_crtc2, DPMSModeOff);
        CHECK(!pipes[1].fb && !private_crtc2.ext.front.handle && destroyed_pixmaps == 2);
        destroyed_pixmaps = 1;
    }
    copy_count = 0;
    damage_boxes[0] = (BoxRec){1200, 100, 1400, 200};
    damage_box_count = 1;
    poulsback_display_copy_extended(&model_screen);
    CHECK(copy_count == 1 && copied(0, &private_crtc, 1200, 100, 80, 100, 1200, 100));
    /* The resize sets A again: at 0,0 in the screen's size it shows the front. */
    CHECK(config_resize(&model_scrn, 1280, 800) && model_pb.width == 1280 && !model_pb.kept.handle);
    CHECK(pipes[0].fb == model_pb.front.fb[0] && private_crtc.shown == model_pb.front.fb[0]);
    CHECK(!private_crtc.ext.front.handle && !private_crtc.ext.pixmap && !fb_alive(shadow_a));
    CHECK(destroyed_pixmaps == 2 && the_damage.created);
    poulsback_display_copy_extended(&model_screen);
    CHECK(!the_damage.created && !the_damage.drawable && damages_destroyed == 1);
    CHECK(!rmfb_shown && !errors);
}

/* A resize whose front would be over 16 MiB is refused, whatever RandR's range allows: 4064 x 1100
 * (16,256-byte rows, 17,881,600 bytes) is refused, 4064 x 1032 (16,776,192 bytes) is not. */
static void test_resize_limit(void)
{
    uint32_t made;
    reset_model(1024, 768);
    made = created;
    CHECK(!config_resize(&model_scrn, 4064, 1100));
    CHECK(model_pb.width == 1024 && created == made && !set_fronts);
    CHECK(config_resize(&model_scrn, 4064, 1032) && model_pb.width == 4064 && set_fronts == 1);
    CHECK(model_pb.front.size == (size_t)16256 * 1032 && model_pb.kept.handle);
}

/* A resize that would make an enabled rotated CRTC extended is refused, as its mode set refuses
 * rotating an extended CRTC: a plane-turned CRTC keeps the front it shows (it would otherwise stay
 * on the old one), and a shadow-rotated one likewise. Upright, the same resize extends it. */
static void test_rotated_resize(void)
{
    DisplayModeRec m1024 = make_mode("1024x768", 1024, 768);
    for (int plane = 1; plane >= 0; plane--) {
        uint32_t made;
        reset_model(1024, 768);
        private_crtc.plane = plane ? PLANE0_ID : 0;
        private_crtc.rotation_prop = plane ? ROT_PROP_ID : 0;
        CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_180, 0, 0));
        CHECK(plane ? hw_plane_rotation == DRM_MODE_ROTATE_180 && hw_fb == model_pb.front.fb[0]
                    : model_crtc.rotatedData == &private_crtc.rotated);
        model_crtc.enabled = TRUE;
        made = created;
        CHECK(!config_resize(&model_scrn, 2304, 768));
        CHECK(model_pb.width == 1024 && created == made && !set_fronts && !model_pb.kept.handle);
        CHECK(pipes[0].fb == (plane ? model_pb.front.fb[0] : private_crtc.rotated.fb[0]));
        CHECK(model_crtc.rotation == RR_Rotate_180 && !private_crtc.ext.front.handle);
        CHECK(crtc_set_mode_major(&model_crtc, &m1024, RR_Rotate_0, 0, 0));
        CHECK(config_resize(&model_scrn, 2304, 768) && model_pb.width == 2304);
        CHECK(shows_shadow(&private_crtc, 1024, 768) && !errors);
        model_crtc.enabled = FALSE;
    }
}

/* A resize whose CRTC the kernel refuses to set again is undone: on a grow to 3200x1080 pipe B's
 * set fails after A's took a shadow of the new screen; the old front is the screen's again, A is
 * set on it again (its shadow released), B keeps it, the new front goes and RandR's request
 * fails. */
static void test_resize_undone(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    both_show_front(&m1280);
    model_crtc.enabled = model_crtc2.enabled = TRUE;
    const struct poulsback_front old = model_pb.front;
    const uint32_t gone = released, made = created;
    errors = 0;
    fail_set_crtc_pipe = 2;
    CHECK(!config_resize(&model_scrn, 3200, 1080));
    fail_set_crtc_pipe = 0;
    CHECK(model_pb.width == 1280 && model_pb.height == 800 && model_scrn.virtualX == 1280 &&
          model_scrn.virtualY == 800 && model_scrn.displayWidth == (int)(old.pitch / 4));
    CHECK(model_pb.front.handle == old.handle && set_fronts == 2 && !model_pb.kept.handle);
    CHECK(pipes[0].fb == model_pb.front.fb[0] && pipes[1].fb == model_pb.front.fb[1]);
    CHECK(private_crtc.shown == model_pb.front.fb[0] &&
          private_crtc2.shown == model_pb.front.fb[1]);
    CHECK(!private_crtc.ext.front.handle && !private_crtc2.ext.front.handle);
    /* Made and gone: the new front, A's shadow and B's, never shown. */
    CHECK(created == made + 3 && released == gone + 3 && errors == 1 && !rmfb_shown);
}

/* Framebuffers alive that nothing shows or holds: no pipe, front, kept front or shadow. */
static int stray_fbs(void)
{
    const struct poulsback_crtc *ours[2] = {&private_crtc, &private_crtc2};
    int stray = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(mock_fbs); i++) {
        const uint32_t id = mock_fbs[i].id;
        Bool held = !mock_fbs[i].alive || id == INITIAL_FB || id == INITIAL_FB2;
        for (unsigned p = 0; p < 2 && !held; p++) {
            held = pipes[p].fb == id || pipes[p].owner == id || model_pb.front.fb[p] == id ||
                   model_pb.kept.fb[p] == id;
            for (unsigned c = 0; c < 2 && !held; c++)
                held = ours[c]->ext.front.fb[p] == id || ours[c]->rotated.fb[p] == id ||
                       ours[c]->carrier.fb == id;
        }
        stray += !held;
    }
    return stray;
}

/* CRTC B still on an older front (pb->kept): a grow to 3200x1080 that the kernel refused on B, whose
 * old front could not be the screen's again, left B on it and A extended on the new front. No
 * resize until B leaves it: a shrink back that the kernel refuses on B again, and on A's way back,
 * would have to keep the front A shows too, and released the one B shows. */
static void test_resize_refused_while_kept_shown(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    both_show_front(&m1280);
    model_crtc.enabled = model_crtc2.enabled = TRUE;
    const uint32_t old_b = model_pb.front.fb[1];
    set_fronts = 0;
    fail_set_crtc_pipe = 2;
    fail_set_front = 2;
    CHECK(config_resize(&model_scrn, 3200, 1080));
    fail_set_front = 0;
    CHECK(pipes[1].fb == old_b && model_pb.kept.fb[1] == old_b);
    CHECK(shows_shadow(&private_crtc, 1280, 800));
    const uint32_t front = model_pb.front.handle, made = created;
    errors = 0;
    fail_pipe_a_at = 2; /* A's set on the new front taken, its way back refused */
    CHECK(!config_resize(&model_scrn, 1280, 800));
    CHECK(fail_pipe_a_at == 2 && created == made && model_pb.front.handle == front);
    CHECK(pipes[1].fb == old_b && fb_alive(old_b) && !rmfb_shown && errors == 0);
    fail_pipe_a_at = fail_set_crtc_pipe = 0;
    /* B leaves it: the kept front goes, and the resize is taken. */
    CHECK(crtc_set_mode_major(&model_crtc2, &m1280, RR_Rotate_0, 0, 0));
    CHECK(!model_pb.kept.handle && !fb_alive(old_b) && config_resize(&model_scrn, 1280, 800));
    CHECK(model_pb.width == 1280 && !rmfb_shown);
}

/* Off the VT no CRTC is set: a resize keeps the front the CRTCs last showed (pb->kept), and a second
 * one is taken too, its intermediate front released. */
static void test_resizes_off_vt(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    both_show_front(&m1280);
    model_crtc.enabled = model_crtc2.enabled = TRUE;
    const struct poulsback_front first = model_pb.front;
    poulsback_display_leave_vt(&model_scrn);
    model_scrn.vtSema = FALSE;
    CHECK(config_resize(&model_scrn, 1600, 1000));
    CHECK(model_pb.kept.handle == first.handle);
    const uint32_t gone = released;
    CHECK(config_resize(&model_scrn, 1920, 1200));
    CHECK(model_pb.width == 1920 && model_pb.height == 1200 && released == gone + 1);
    CHECK(model_pb.kept.handle == first.handle && !rmfb_shown);
    model_scrn.vtSema = TRUE;
}

/* Both CRTCs extended on 3200x1080, each on its 1280x800 shadow; the shrink back to 1280x800 sets
 * A on the new front (its framebuffer made) and the kernel refuses B: undone, A back on a shadow,
 * and the new front goes with A's framebuffer of it. */
static void test_resize_undone_shrink_releases_new_fbs(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    both_show_front(&m1280);
    model_crtc.enabled = model_crtc2.enabled = TRUE;
    CHECK(config_resize(&model_scrn, 3200, 1080));
    CHECK(shows_shadow(&private_crtc, 1280, 800) && shows_shadow(&private_crtc2, 1280, 800));
    const uint32_t front = model_pb.front.handle;
    CHECK(!stray_fbs());
    errors = 0;
    fail_set_crtc_pipe = 2;
    CHECK(!config_resize(&model_scrn, 1280, 800));
    fail_set_crtc_pipe = 0;
    CHECK(model_pb.width == 3200 && model_scrn.virtualX == 3200 && model_pb.front.handle == front);
    CHECK(shows_shadow(&private_crtc, 1280, 800) && shows_shadow(&private_crtc2, 1280, 800));
    CHECK(!stray_fbs() && errors == 1 && !rmfb_shown);
}

/* An undo whose old front cannot be the screen's again, on a shrink: the new one stays the
 * screen's (its pixmap maps it) at the new size and the resize stands, so RandR's screen matches
 * the pixmap; A shows the new front; B, refused, keeps its shadow of the old front, which stays
 * kept with it. */
static void test_resize_undo_keeps_new_front(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    both_show_front(&m1280);
    model_crtc.enabled = model_crtc2.enabled = TRUE;
    CHECK(config_resize(&model_scrn, 3200, 1080));
    const struct poulsback_front old = model_pb.front;
    const uint32_t shadow_b = private_crtc2.ext.front.fb[1];
    errors = 0;
    set_fronts = 0;
    fail_set_crtc_pipe = 2;
    fail_set_front = 2;
    CHECK(config_resize(&model_scrn, 1280, 800));
    fail_set_crtc_pipe = fail_set_front = 0;
    CHECK(set_fronts == 2 && model_pb.width == 1280 && model_pb.height == 800 &&
          model_scrn.virtualX == 1280 && model_scrn.virtualY == 800);
    CHECK(model_pb.front.handle != old.handle && model_pb.front.handle &&
          model_scrn.displayWidth == (int)(model_pb.front.pitch / 4));
    CHECK(pipes[0].fb == model_pb.front.fb[0] && fb_alive(pipes[0].fb));
    CHECK(pipes[1].fb == shadow_b && fb_alive(shadow_b));
    CHECK(!stray_fbs() && errors == 2 && !rmfb_shown);
}

/* A shrink back to 1280x800 that would put the extended A on the front (releasing its shadow),
 * refused by the kernel: undone, A still shows its shadow, which the damage keeps filling. */
static void test_resize_undone_keeps_shadow(void)
{
    uint32_t shadow_a;
    extend();
    shadow_a = private_crtc.ext.front.fb[0];
    model_crtc2.enabled = FALSE;
    crtc_dpms(&model_crtc2, DPMSModeOff);
    const uint32_t front = model_pb.front.handle;
    errors = 0;
    fail_set_crtc_pipe = 1;
    CHECK(!config_resize(&model_scrn, 1280, 800));
    fail_set_crtc_pipe = 0;
    CHECK(model_pb.width == 3200 && model_pb.front.handle == front && !model_pb.kept.handle);
    CHECK(shows_shadow(&private_crtc, 1280, 800) && fb_alive(shadow_a) && the_damage.created);
    copy_count = 0;
    damage_boxes[0] = (BoxRec){1200, 100, 1400, 200};
    damage_box_count = 1;
    poulsback_display_copy_extended(&model_screen);
    CHECK(copy_count == 1 && copied(0, &private_crtc, 1200, 100, 80, 100, 1200, 100));
    CHECK(errors == 1 && !rmfb_shown);
}

/* A CRTC RandR turned off, off in the kernel: the console's restore over a VT switch lights its
 * pipe again; EnterVT turns it off again, and so does a DPMS Off. One the kernel shows unlit is
 * not named, nor one RandR never turned off; a mode set ends it. */
static void test_off_crtc_after_vt_switch(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    both_show_front(&m1280);
    model_crtc2.enabled = FALSE;
    crtc_dpms(&model_crtc2, DPMSModeOff);
    CHECK(!pipes[1].fb && !pipes[1].mode_valid && private_crtc2.turned_off);
    poulsback_display_leave_vt(&model_scrn);
    model_scrn.vtSema = FALSE;
    pipes[1].fb = INITIAL_FB2; /* the console's restore */
    pipes[1].mode_valid = TRUE;
    crtc_dpms(&model_crtc2, DPMSModeOff); /* switched away: not X's to touch */
    CHECK(pipes[1].fb == INITIAL_FB2);
    model_scrn.vtSema = TRUE;
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    int sets = pipes[1].set_crtcs;
    poulsback_display_enter_vt(&model_scrn);
    CHECK(!pipes[1].fb && !pipes[1].mode_valid && pipes[1].set_crtcs == sets + 1);
    poulsback_display_enter_vt(&model_scrn);
    crtc_dpms(&model_crtc2, DPMSModeOff);
    CHECK(pipes[1].set_crtcs == sets + 1);
    pipes[1].fb = INITIAL_FB2;
    pipes[1].mode_valid = TRUE;
    crtc_dpms(&model_crtc2, DPMSModeOff);
    CHECK(!pipes[1].fb && pipes[1].set_crtcs == sets + 2);
    /* Lit by RandR again: no longer X's off one. */
    model_crtc2.enabled = TRUE;
    CHECK(crtc_set_mode_major(&model_crtc2, &m1280, RR_Rotate_0, 0, 0));
    CHECK(!private_crtc2.turned_off && pipes[1].fb == model_pb.front.fb[1]);
    model_crtc2.enabled = FALSE;
    private_crtc2.turned_off = FALSE;
    sets = pipes[1].set_crtcs;
    poulsback_display_enter_vt(&model_scrn);
    CHECK(pipes[1].set_crtcs == sets && !errors && !rmfb_shown);
}

/* CloseScreen gives the console back and releases each shadow (its pixmap's record only: X has
 * freed EXA's privates) and the damage. A regeneration that keeps the front keeps the shown
 * shadows too, without their pixmaps; the next generation's mode set in ScreenInit (no screen
 * pixmap yet) reuses them, and its first BlockHandler makes their pixmaps and fills them whole. */
static void test_extended_close(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    DisplayModeRec m1920 = make_mode("1920x1080", 1920, 1080);
    PixmapPtr pa, pb;
    uint32_t a, b, made;
    int carriers;
    extend();
    carriers = dumbs;
    pa = private_crtc.ext.pixmap;
    pb = private_crtc2.ext.pixmap;
    model_pb.closing = TRUE;
    poulsback_display_close_screen(&model_screen, &model_pb);
    free(pa);
    free(pb);
    CHECK(pipes[0].fb == INITIAL_FB && pipes[1].fb == INITIAL_FB2 && freed_wrapped == 2);
    CHECK(!private_crtc.ext.front.handle && !private_crtc2.ext.front.handle && !destroyed_pixmaps);
    CHECK(damages_destroyed == 1 && !the_damage.created && dumbs == carriers - 1);
    model_pb.closing = FALSE;

    extend();
    a = private_crtc.ext.front.handle;
    b = private_crtc2.ext.front.handle;
    pa = private_crtc.ext.pixmap;
    pb = private_crtc2.ext.pixmap;
    model_pb.closing = model_pb.keep_front = TRUE;
    freed_wrapped = 0;
    poulsback_display_close_screen(&model_screen, &model_pb);
    free(pa);
    free(pb);
    CHECK(freed_wrapped == 2 && private_crtc.ext.front.handle == a &&
          private_crtc2.ext.front.handle == b);
    CHECK(!private_crtc.ext.pixmap && !private_crtc2.ext.pixmap && damages_destroyed == 1);
    CHECK(fb_alive(pipes[1].fb) && pipes[1].fb == private_crtc2.ext.front.fb[1]);
    model_pb.closing = model_pb.keep_front = FALSE;
    no_screen_pixmap = TRUE;
    made = created;
    copy_count = 0;
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    CHECK(crtc_set_mode_major(&model_crtc2, &m1920, RR_Rotate_0, 1280, 0));
    CHECK(created == made && !copy_count && !private_crtc2.ext.pixmap);
    CHECK(pipes[1].fb == private_crtc2.ext.front.fb[1] && private_crtc2.shown == pipes[1].fb);
    no_screen_pixmap = FALSE;
    poulsback_display_copy_extended(&model_screen);
    CHECK(damages_made == 2 && the_damage.drawable == &screen_pixmap.drawable);
    CHECK(shows_shadow(&private_crtc, 1280, 800) && shows_shadow(&private_crtc2, 1920, 1080));
    CHECK(copy_count == 2 && copied(0, &private_crtc, 0, 0, 1280, 800, 0, 0) &&
          copied(1, &private_crtc2, 1280, 0, 1920, 1080, 0, 0));
    CHECK(!rmfb_shown && !errors);
}

/* X leaving a mode that is not the console's removes every typed framebuffer. A pixmap without one
 * leaves the list at a VT switch, since its next flip lists it again, and stays listed at
 * CloseScreen, which still releases its BO. */
static void test_console_back_lists_pixmaps(void)
{
    DisplayModeRec m1024 = make_mode("1024x768", 1024, 768);
    for (int closing = 0; closing < 2; closing++) {
        struct poulsback_pixmap pixmap = {.fd = -1};
        uint32_t a, b;
        both_show_front(&m1024);
        a = pixmap.fb[0] = next_id++;
        b = pixmap.fb[1] = next_id++;
        register_fb(a, 1024, 768, TRUE);
        register_fb(b, 1024, 768, TRUE);
        find_fb(a)->pipe = 0;
        find_fb(b)->pipe = 1;
        xorg_list_add(&pixmap.scanout, &model_pb.scanouts);
        model_pb.closing = closing;
        if (closing)
            poulsback_display_close_screen(&model_screen, &model_pb);
        else
            poulsback_display_leave_vt(&model_scrn);
        CHECK(pipes[0].fb == INITIAL_FB && pipes[1].fb == INITIAL_FB2);
        CHECK(!pixmap.fb[0] && !pixmap.fb[1] && !fb_alive(a) && !fb_alive(b));
        CHECK(model_pb.scanouts.next == (closing ? &pixmap.scanout : &model_pb.scanouts));
        CHECK(!rmfb_shown && !errors);
        model_pb.closing = FALSE;
        xorg_list_init(&model_pb.scanouts);
    }
}

/* A cursor image of colour V, as xf86 hands each CRTC its own turned one. */
static CARD32 *cursor_of(CARD32 v)
{
    static CARD32 image[POULSBACK_CURSOR_SIZE * POULSBACK_CURSOR_SIZE];
    for (int i = 0; i < POULSBACK_CURSOR_SIZE * POULSBACK_CURSOR_SIZE; i++)
        image[i] = v + (CARD32)(i == POULSBACK_CURSOR_SIZE * POULSBACK_CURSOR_SIZE - 1);
    return image;
}
/* PIPE shows the image of colour V: what SetCursor copied (Poulsbo) and what its named buffer
 * holds now (Oak Trail's direct scan-out). */
static Bool cursor_shows(int pipe, CARD32 v)
{
    const uint32_t *now = cursor_pipe[pipe].handle ? cursor_buffer(cursor_pipe[pipe].handle) : NULL;
    return now && cursor_pipe[pipe].copied[0] == v && cursor_pipe[pipe].copied[1] == v + 1 &&
           now[0] == v && now[POULSBACK_CURSOR_SIZE * POULSBACK_CURSOR_SIZE - 1] == v + 1;
}

/* Two heads in clone with different rotations get differently turned cursor images: each CRTC
 * keeps its own buffer, so an immediate load on one never changes the other's (Oak Trail scans the
 * buffer), and a hidden or DPMS-off head's deferred image is the one it shows at its show or DPMS
 * on. A move uploads nothing. */
static void test_deferred_cursor_uses_pipe_image(void)
{
    struct output_private dpms_output = {.id = CONNECTOR2_ID, .dpms = DPMS_PROP_ID};
    xf86OutputRec output2 = {
        .scrn = &model_scrn, .crtc = &model_crtc2, .driver_private = &dpms_output};
    reset_model(1280, 800);
    memset(cursor_pipe, 0, sizeof(cursor_pipe));
    private_crtc.cursor = cursor_image[0];
    private_crtc.cursor_handle = 901;
    private_crtc2.cursor = cursor_image[1];
    private_crtc2.cursor_handle = 902;
    CHECK(crtc_show_cursor_check(&model_crtc) && crtc_show_cursor_check(&model_crtc2));
    /* Immediate loads, one image per CRTC. */
    CHECK(crtc_load_cursor_argb_check(&model_crtc, cursor_of(0xa0)));
    CHECK(crtc_load_cursor_argb_check(&model_crtc2, cursor_of(0xb0)));
    CHECK(cursor_shows(0, 0xa0) && cursor_shows(1, 0xb0));
    /* B DPMS off: its load waits; A's load after it does not reach B; DPMS on shows B's own. */
    dpms_sets = 0;
    output_dpms(&output2, DPMSModeOff);
    const int sets_b = cursor_pipe[1].sets;
    CHECK(crtc_load_cursor_argb_check(&model_crtc2, cursor_of(0xb2)));
    CHECK(crtc_load_cursor_argb_check(&model_crtc, cursor_of(0xa2)));
    CHECK(cursor_pipe[1].sets == sets_b && cursor_shows(0, 0xa2));
    output_dpms(&output2, DPMSModeOn);
    CHECK(cursor_pipe[1].sets == sets_b + 1 && cursor_shows(1, 0xb2) && cursor_shows(0, 0xa2));
    CHECK(cursor_pipe[1].moves == 1 && dpms_sets == 2);
    /* The restore's move ran under the input thread's lock, released again. */
    CHECK(locked_moves == 1 && !input_depth);
    /* B hidden: its load waits for the show, A's does not replace it. */
    crtc_hide_cursor(&model_crtc2);
    CHECK(!cursor_pipe[1].handle);
    CHECK(crtc_load_cursor_argb_check(&model_crtc2, cursor_of(0xb4)));
    CHECK(crtc_load_cursor_argb_check(&model_crtc, cursor_of(0xa4)));
    CHECK(crtc_show_cursor_check(&model_crtc2) && cursor_shows(1, 0xb4) && cursor_shows(0, 0xa4));
    /* Moves upload nothing. */
    const int sets_a = cursor_pipe[0].sets;
    crtc_set_cursor_position(&model_crtc, 10, 20);
    crtc_set_cursor_position(&model_crtc2, 30, 40);
    CHECK(cursor_pipe[0].sets == sets_a && cursor_pipe[0].moves == 1);
    /* One head: the same bytes as before, at the load. */
    CHECK(crtc_load_cursor_argb_check(&model_crtc, cursor_of(0xa6)) && cursor_shows(0, 0xa6));
    CHECK(cursor_pipe[0].sets == sets_a + 1);
    private_crtc.cursor = private_crtc2.cursor = NULL;
    private_crtc.cursor_handle = private_crtc2.cursor_handle = 0;
    CHECK(!crtc_load_cursor_argb_check(&model_crtc, cursor_of(0xa8)));
    dpms_sets = 0;
}

Atom MakeAtom(const char *name, unsigned len, Bool create)
{
    CHECK(create && strlen(name) == len);
    for (int i = 0; i < atom_count; i++)
        if (!strcmp(atom_names[i], name))
            return (Atom)(i + 1);
    CHECK(atom_count < (int)ARRAY_SIZE(atom_names));
    atom_names[atom_count++] = strdup(name);
    return (Atom)atom_count;
}
static Atom atom(const char *name)
{
    return MakeAtom(name, (unsigned)strlen(name), TRUE);
}
int RRConfigureOutputProperty(RROutputPtr output, Atom property, Bool pending, Bool range,
                              Bool immutable, int num_values, const INT32 *values)
{
    CHECK(output == (RROutputPtr)&model_screen && property == atom("scaling mode"));
    CHECK(!pending && !range && !immutable && num_values <= (int)ARRAY_SIZE(configured));
    configures++;
    configured_count = num_values;
    memcpy(configured, values, sizeof(*values) * (size_t)num_values);
    return Success;
}
int RRChangeOutputProperty(RROutputPtr output, Atom property, Atom type, int format, int mode,
                           unsigned long len, const void *value, Bool sendevent, Bool pending)
{
    CHECK(output == (RROutputPtr)&model_screen && property == atom("scaling mode"));
    CHECK(type == XA_ATOM && format == 32 && mode == PropModeReplace && len == 1);
    CHECK(!sendevent && !pending);
    changes++;
    changed = *(const Atom *)value;
    return Success;
}

/* The scaling mode property (output_create_resources, output_set_property, output_get_property)
 * on CONNECTOR_ID; CONNECTOR2_ID has none. The kernel's names arrive as drmModeGetProperty
 * makes them (their atoms keep the block's names: each test atom names them again first). */
static void test_scaling_mode_property(void)
{
    struct output_private panel = {.id = CONNECTOR_ID}, vga = {.id = CONNECTOR2_ID};
    xf86OutputRec out = {.scrn = &model_scrn,
                         .funcs = &output_funcs,
                         .driver_private = &panel,
                         .randr_output = (RROutputPtr)&model_screen};
    xf86OutputRec out2 = out;
    const Atom full = atom("Full"), center = atom("Center"), aspect = atom("Full aspect");
    const Atom none = atom("None"), other = atom("Backlight");
    CARD32 data;
    RRPropertyValueRec v = {.type = XA_ATOM, .format = 32, .size = 1, .data = &data};
    out2.driver_private = &vga;
    scaling_listed = TRUE;
    scaling_kernel = DRM_MODE_SCALE_FULLSCREEN;
    /* All four kernel names: three offered, in the kernel's order; the kernel's value shown. */
    output_funcs.create_resources(&out);
    CHECK(panel.scaling == SCALE_PROP_ID && configures == 1 && changes == 1 && changed == full);
    CHECK(configured_count == 3 && configured[0] == (INT32)full && configured[1] == (INT32)center &&
          configured[2] == (INT32)aspect);
    /* A set reaches the kernel as the name's value. */
    data = aspect;
    CHECK(output_funcs.set_property(&out, atom("scaling mode"), &v) && scaling_sets == 1);
    CHECK(scaling_kernel == DRM_MODE_SCALE_ASPECT);
    /* The kernel's refusal is RandR's BadValue; the kernel's value stays. */
    scaling_refused = 1u << DRM_MODE_SCALE_CENTER;
    data = center;
    CHECK(!output_funcs.set_property(&out, atom("scaling mode"), &v) && scaling_sets == 2);
    CHECK(scaling_kernel == DRM_MODE_SCALE_ASPECT);
    /* Not offered, or not one atom: refused without a kernel call. */
    data = none;
    CHECK(!output_funcs.set_property(&out, atom("scaling mode"), &v));
    data = aspect;
    v.format = 8;
    CHECK(!output_funcs.set_property(&out, atom("scaling mode"), &v));
    v.format = 32;
    v.type = 19; /* XA_INTEGER */
    CHECK(!output_funcs.set_property(&out, atom("scaling mode"), &v) && scaling_sets == 2);
    v.type = XA_ATOM;
    /* Another property is RandR's own. */
    CHECK(output_funcs.set_property(&out, other, &v) && output_funcs.get_property(&out, other));
    CHECK(scaling_sets == 2 && changes == 1);
    /* A read shows the kernel's value now (a reset since: Full). */
    scaling_kernel = DRM_MODE_SCALE_FULLSCREEN;
    CHECK(output_funcs.get_property(&out, atom("scaling mode")) && changes == 2 && changed == full);
    /* A connector without the property gets none; its sets are RandR's. */
    output_funcs.create_resources(&out2);
    CHECK(!vga.scaling && configures == 1 && changes == 2);
    CHECK(output_funcs.set_property(&out2, atom("scaling mode"), &v) && scaling_sets == 2);
    /* Poulsbo's enum (Full, Full aspect): both offered. */
    scaling_poulsbo = TRUE;
    scaling_kernel = DRM_MODE_SCALE_ASPECT;
    panel = (struct output_private){.id = CONNECTOR_ID};
    output_funcs.create_resources(&out);
    CHECK(panel.scaling == SCALE_PROP_ID && configures == 2 && changed == aspect);
    CHECK(configured_count == 2 && configured[0] == (INT32)full && configured[1] == (INT32)aspect);
    /* A kernel value the output does not offer (None): no property. */
    scaling_poulsbo = FALSE;
    scaling_kernel = DRM_MODE_SCALE_NONE;
    panel = (struct output_private){.id = CONNECTOR_ID};
    output_funcs.create_resources(&out);
    CHECK(!panel.scaling && configures == 2 && changes == 3);
    scaling_listed = FALSE;
}

/* The server's compat output (xf86Crtc.h) and its single-mode set (xf86Crtc.c xf86SetSingleMode):
 * each enabled CRTC with an output gets the mode at 0,0 through its set_mode_major. Each output has
 * the one mode asked for here (no closest-mode search). */
xf86OutputPtr xf86CompatOutput(ScrnInfoPtr scrn)
{
    xf86CrtcConfigPtr c = XF86_CRTC_CONFIG_PTR(scrn);
    return c->compat_output < 0 ? NULL : c->output[c->compat_output];
}
Bool xf86SetSingleMode(ScrnInfoPtr scrn, DisplayModePtr desired, Rotation rotation)
{
    xf86CrtcConfigPtr c = XF86_CRTC_CONFIG_PTR(scrn);
    Bool ok = TRUE;
    for (int i = 0; i < c->num_crtc; i++) {
        xf86CrtcPtr crtc = c->crtc[i];
        Bool lit = FALSE;
        for (int o = 0; o < c->num_output; o++)
            lit |= c->output[o]->crtc == crtc;
        if (crtc->enabled && lit)
            ok &= crtc->funcs->set_mode_major(crtc, desired, rotation, 0, 0);
    }
    return ok;
}

/* VidMode (an SDL 1.2 game going fullscreen at 640x480 on a 1280x800 panel): SwitchMode sets the
 * smaller mode without a resize, so the CRTC is extended. At 0,0 the front's pitch is the
 * console's (5120), so the CRTC shows an alias: a 640x480 framebuffer over the front itself, its
 * top left, with no shadow BO, copy or damage. AdjustFrame at the CRTC's own position sets
 * nothing; a new viewport sets the CRTC once there, which then shows a 640x480 shadow of that crop
 * (the kernel shows a typed image at offset 0 only) and the alias goes; back at 0,0 the alias
 * again, and the shadow goes. A VT switch drops the alias's framebuffer and EnterVT's mode set
 * makes another. A resize keeps the CRTC on an alias, over the new front, and the old front goes.
 * Back at the screen's mode the CRTC shows the front and the alias goes. */
static void test_vidmode_switch(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    DisplayModeRec m640 = make_mode("640x480", 640, 480);
    uint32_t alias, made, old_front;
    int sets, damages;
    reset_model(1280, 800);
    model_crtc.funcs = &crtc_funcs;
    model_crtc.enabled = TRUE;
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    CHECK(pipes[0].fb == model_pb.front.fb[0] && !private_crtc.ext.front.handle &&
          !private_crtc.alias.handle);
    copy_count = 0;
    damages = damages_made;
    made = created;
    CHECK(poulsback_display_switch_mode(&model_scrn, &m640));
    CHECK(model_pb.width == 1280 && model_pb.height == 800 && !model_crtc.x && !model_crtc.y);
    CHECK(model_crtc.mode.HDisplay == 640 && shows_alias(&private_crtc, 640, 480));
    CHECK(!copy_count && created == made && damages_made == damages);
    CHECK(poulsback_display_home_fb(&model_crtc) == private_crtc.alias.fb[0]);
    poulsback_display_copy_extended(&model_screen);
    CHECK(!copy_count && damages_made == damages);
    alias = private_crtc.alias.fb[0];
    sets = pipes[0].set_crtcs;
    poulsback_display_adjust_frame(&model_scrn, 0, 0);
    CHECK(pipes[0].set_crtcs == sets && private_crtc.alias.fb[0] == alias);
    poulsback_display_adjust_frame(&model_scrn, 320, 160);
    CHECK(pipes[0].set_crtcs == sets + 1 && model_crtc.x == 320 && model_crtc.y == 160);
    CHECK(shows_shadow(&private_crtc, 640, 480) && private_crtc.ext.x == 320 &&
          private_crtc.ext.y == 160);
    CHECK(!private_crtc.alias.handle && !fb_alive(alias));
    CHECK(copy_count == 1 && copied(0, &private_crtc, 320, 160, 640, 480, 0, 0));
    poulsback_display_adjust_frame(&model_scrn, 0, 0);
    CHECK(shows_alias(&private_crtc, 640, 480));
    /* The VT: the alias's framebuffer goes with the pipe's; EnterVT's mode set makes another. */
    alias = private_crtc.alias.fb[0];
    poulsback_display_leave_vt(&model_scrn);
    CHECK(pipes[0].fb == INITIAL_FB && !private_crtc.alias.fb[0] && !fb_alive(alias));
    CHECK(crtc_set_mode_major(&model_crtc, &m640, RR_Rotate_0, 0, 0));
    CHECK(shows_alias(&private_crtc, 640, 480));
    /* A resize: the CRTC is set again on an alias over the new front; the old front goes. */
    alias = private_crtc.alias.fb[0];
    old_front = model_pb.front.handle;
    CHECK(config_resize(&model_scrn, 1280, 1024));
    CHECK(model_pb.front.handle != old_front && shows_alias(&private_crtc, 640, 480));
    CHECK(!fb_alive(alias) && !model_pb.kept.handle);
    CHECK(config_resize(&model_scrn, 1280, 800));
    CHECK(shows_alias(&private_crtc, 640, 480) && !model_pb.kept.handle);
    alias = private_crtc.alias.fb[0];
    CHECK(poulsback_display_switch_mode(&model_scrn, &m1280));
    CHECK(!model_crtc.x && !model_crtc.y && pipes[0].fb == model_pb.front.fb[0]);
    CHECK(private_crtc.shown == model_pb.front.fb[0] && !private_crtc.ext.front.handle &&
          !private_crtc.ext.pixmap && !private_crtc.alias.handle && !fb_alive(alias));
    CHECK(!rmfb_shown && !errors);
}

/* A console whose rows are padded past the front's (5376 against 5120): the kernel takes neither
 * pitch for a 640x480 typed image, so the VidMode CRTC shows a shadow at 0,0 too, filled from the
 * screen; a mode of the screen's width (1280x600) takes the front's pitch as its aligned row and
 * shows an alias again. */
static void test_vidmode_console_pitch(void)
{
    DisplayModeRec m1280 = make_mode("1280x800", 1280, 800);
    DisplayModeRec m640 = make_mode("640x480", 640, 480);
    DisplayModeRec m600 = make_mode("1280x600", 1280, 600);
    reset_model(1280, 800);
    model_crtc.funcs = &crtc_funcs;
    model_crtc.enabled = TRUE;
    private_crtc.initial_pitch = find_fb(INITIAL_FB)->pitch = 5376;
    CHECK(crtc_set_mode_major(&model_crtc, &m1280, RR_Rotate_0, 0, 0));
    copy_count = 0;
    CHECK(poulsback_display_switch_mode(&model_scrn, &m640));
    CHECK(shows_shadow(&private_crtc, 640, 480) && !private_crtc.alias.handle);
    CHECK(copy_count == 1 && copied(0, &private_crtc, 0, 0, 640, 480, 0, 0));
    CHECK(poulsback_display_switch_mode(&model_scrn, &m600));
    CHECK(shows_alias(&private_crtc, 1280, 600));
    CHECK(poulsback_display_switch_mode(&model_scrn, &m1280));
    CHECK(pipes[0].fb == model_pb.front.fb[0] && !private_crtc.alias.handle);
    CHECK(!rmfb_shown && !errors);
}

int main(void)
{
    test_allocate_reuse_and_resize();
    test_resize_unrotate_releases_shadow();
    test_same_size_unrotate_releases_kept_shadow();
    test_failed_unrotate_then_later_unrotate();
    test_drop_scanouts_releases_kept_shadow_on_failed_mode_change();
    test_active_shadow_survives_mode_change();
    test_plane_turn_and_fallback();
    test_guards_keep_shown_or_wrapped_shadow();
    test_shadow_destroyed_before_close_screen();
    test_refused_shadow_pixmap();
    test_close_screen_kept_shadow();
    test_carrier_under_16bit_console();
    test_unlit_crtc_goes_off();
    test_both_pipes_show_one_front();
    test_kept_front_until_neither_pipe_shows_it();
    test_mode_change_leaves_other_pipe();
    test_crtc_off_drops_its_pipe();
    test_initial_configuration();
    test_extended_mode_set();
    test_extended_damage_copies();
    test_extended_vt_switch();
    test_extended_release();
    test_resize_limit();
    test_rotated_resize();
    test_resize_undone();
    test_resize_undone_keeps_shadow();
    test_resize_undone_shrink_releases_new_fbs();
    test_resize_refused_while_kept_shown();
    test_resizes_off_vt();
    test_resize_undo_keeps_new_front();
    test_off_crtc_after_vt_switch();
    test_extended_close();
    test_console_back_lists_pixmaps();
    CHECK(!rmfb_shown);
    test_deferred_cursor_uses_pipe_image();
    test_extended_modeset_refusal_preserves_scanout();
    test_vidmode_switch();
    test_vidmode_console_pitch();
    test_scaling_mode_property();
    printf("PASS: DDX rotation shadow reuse, unrotate release, two pipes, clone PreInit, "
           "extended shadows, VidMode switch, alias and the scaling mode property (%lu checks)\n",
           checks);
    return 0;
}
