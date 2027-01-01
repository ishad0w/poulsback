// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The Xv overlay adaptor (src/xorg/poulsback_xv_overlay.c) on X server stand-ins (xorg-mocks) and
 * a KMS model of the overlay plane: buffer objects mapped in host memory, typed YUV framebuffers
 * the kernel refuses to remove while the plane shows them, SetPlane with its last arguments, and
 * the plane's COLORKEY, BRIGHTNESS, CONTRAST and SATURATION properties. Two CRTCs side by side
 * (an extended screen: 1280x800 at 0,0, 1920x1080 at 1280,0). The textured adaptor's hidden port
 * is a recorder.
 * - A frame on one CRTC goes to the next of three ring buffers and onto the plane there, the
 *   destination in that CRTC's coordinates; the key is painted after the plane shows it, once per
 *   clip. The ring is reused while the geometry stays; a new geometry turns the plane off before
 *   the shown framebuffer goes.
 * - A frame the plane cannot show (across the CRTCs, offscreen, a redirected window) is placed
 *   first, so it is never copied into the ring; the plane goes off before the textured draw, no
 *   key is painted, and NV12 reaches the textured port as it is.
 * - ReputImage moves the last frame, or reads it back for the textured port once when it no
 *   longer fits, and does nothing more until the next frame.
 * - EIO or ENODEV from SetPlane latch the textured route; EINVAL does not.
 * - XV_PIPE takes -1 to the last CRTC; a pinned CRTC shows its part of a straddling window.
 * - A redirected depth-24 window takes the plane, its key painted into its pixmap; a depth-32 one
 *   (which the server refuses before PutImage) does not.
 * - PBS1: a surface pixmap's NV12 framebuffer, made once per pixmap and layout, on the plane with
 *   no copy; each refusal's answer (BadValue, BadMatch never, BadAlloc not now), the plane off and
 *   nothing drawn textured; the framebuffer kept while the plane shows it after its pixmap goes,
 *   removed at the next frame or plane off; all of them at the port's stop and the close.
 * - A regeneration makes the atoms and the attribute list again from the plane it finds.
 * CPU only. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static void *mock_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
static int mock_munmap(void *addr, size_t length);
#define mmap mock_mmap
#define munmap mock_munmap
#include "poulsback_xv_overlay.c"
#undef mmap
#undef munmap

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#define UNREACHED() (fprintf(stderr, "FAIL: %s called\n", __func__), exit(1))
#define FOURCC(a, b, c, d)                                                                         \
    ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

#define FD 9
#define PLANE_ID 40u
#define CRTC0_ID 30u
#define CRTC1_ID 31u
#define PROP_COLORKEY 50u
#define PROP_BRIGHTNESS 51u
#define PROP_CONTRAST 52u
#define PROP_SATURATION 53u
#define PROP_ENCODING 54u
/* The kernel's COLOR_ENCODING values (enum drm_color_encoding). */
#define ENC_BT601 0u
#define ENC_BT709 1u
#define PROP_RANGE 55u
/* The kernel's COLOR_RANGE values (enum drm_color_range). */
#define RANGE_LIMITED 0u
#define RANGE_FULL 1u

/* The order of the calls that matter, for ordering checks. */
enum event {
    EV_SET_PLANE,
    EV_PLANE_OFF,
    EV_RMFB,
    EV_KEY,
    EV_TEXTURED,
    EV_KEY_OFF,
    EV_BT601,
    EV_BT709
};
static enum event events[64];
static int event_count;
static void note(enum event e)
{
    CHECK(event_count < 64);
    events[event_count++] = e;
}

/* Buffer objects and framebuffers. */
struct mock_bo {
    uint32_t handle;
    size_t size;
    void *map;
    Bool open;
};
static struct mock_bo bos[16];
static int bo_count, bo_closed;
struct mock_fb {
    uint32_t id, handle, fourcc, width, height, pitch[2], offset[2];
    Bool alive;
};
static struct mock_fb fbs[16];
static int fb_count, fb_refuse, fb_calls;

/* The plane: what it shows and where, its refusal (errno, 0: none), its properties. */
static struct {
    uint32_t crtc, fb;
    int32_t dst_x, dst_y;
    uint32_t dst_w, dst_h, src_x, src_y, src_w, src_h;
    int refuse, sets;
    Bool has_saturation;
    uint64_t colorkey, brightness, contrast, saturation;
    int contrast_sets;
    /* COLOR_ENCODING: 0 none, 1 BT.601 only, 2 BT.601 and BT.709; its value and writes. */
    int encodings;
    uint64_t encoding;
    int encoding_sets;
    /* COLOR_RANGE: listed or not, its value and writes; the kernel refuses a shown frame in full
     * range (-EINVAL). */
    Bool has_range;
    uint64_t range;
    int range_sets;
    int refuse_props; /* errno for every property write (EACCES off the VT, EIO held) */
    Bool no_colorkey; /* a plane without COLORKEY */
    int colorkey_sets;
} plane;
static Bool rmfb_shown;
/* The plane going off hands its surface back: VA may write it at once (set: scribble on it). */
static unsigned char *scribble;
static size_t scribble_size;

/* The screen, its two CRTCs, the window's pixmap and the textured port's calls. */
static struct poulsback model_pb = {.fd = FD};
static ScreenRec model_screen;
static ScrnInfoRec model_scrn = {.driverPrivate = &model_pb, .pScreen = &model_screen};
static struct poulsback_crtc private_crtc[2] = {{.id = CRTC0_ID, .index = 0},
                                                {.id = CRTC1_ID, .index = 1}};
static xf86CrtcRec model_crtc[2];
static xf86CrtcPtr crtcs[2] = {&model_crtc[0], &model_crtc[1]};
static xf86CrtcConfigRec config = {.num_crtc = 2, .crtc = crtcs};
static PixmapRec screen_pixmap, window_pixmap;
static WindowRec window = {.drawable = {.type = DRAWABLE_WINDOW, .pScreen = &model_screen}};
/* A second window, and a top level for a child to sit in. */
static WindowRec window2 = {.drawable = {.type = DRAWABLE_WINDOW, .pScreen = &model_screen}};
static WindowRec frame_window = {.drawable = {.type = DRAWABLE_WINDOW, .pScreen = &model_screen}};
/* The window's pixmap is not the screen's (a Present flip, or a compositor's). */
static Bool redirect;
static int keys;
static DrawablePtr key_draw;
static CARD32 painted_key = KEY_DEFAULT; /* the key colour the next paint must have */
static RegionRec key_clip;
#define BLACK_PIXEL 0x010203u /* a black the key never equals */
static struct {
    int calls, image;
    Bool bt709;
    short width, height;
    unsigned char *buf;
    unsigned char first;
    struct poulsback_video_put put;
} tex;
/* An NV12 frame the textured port got, copied at the call (a read-back buffer is freed after). */
static unsigned char tex_nv12[1920 * 1088 * 3 / 2];
static Atom generation_base = 100;

static uint32_t fourcc_ids[] = {FOURCC_YV12, FOURCC_I420, FOURCC_YUY2, FOURCC_UYVY, FOURCC_NV12};

static void *mock_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    CHECK(!addr && fd == FD && offset > 0 && (size_t)offset <= 16);
    struct mock_bo *b = &bos[offset - 1];
    CHECK(b->size == length && !b->map);
    b->map = calloc(1, length);
    return b->map;
}
static int mock_munmap(void *addr, size_t length)
{
    for (int i = 0; i < bo_count; i++)
        if (bos[i].map == addr) {
            CHECK(bos[i].size == length);
            free(addr);
            bos[i].map = NULL;
            return 0;
        }
    UNREACHED();
}

int drmIoctl(int fd, unsigned long request, void *arg)
{
    CHECK(fd == FD);
    if (request == DRM_IOCTL_PB_BO_CREATE) {
        struct poulsback_bo_create *c = arg;
        CHECK(c->abi == POULSBACK_BO_ABI && c->flags == POULSBACK_BO_CPU_WC && bo_count < 16);
        CHECK(c->size && !(c->size & 4095));
        bos[bo_count] = (struct mock_bo){
            .handle = 200u + (uint32_t)bo_count, .size = (size_t)c->size, .open = TRUE};
        c->handle = bos[bo_count].handle;
        c->mmap_offset = (uint64_t)bo_count + 1;
        bo_count++;
        return 0;
    }
    CHECK(request == DRM_IOCTL_GEM_CLOSE);
    struct drm_gem_close *g = arg;
    for (int i = 0; i < bo_count; i++)
        if (bos[i].handle == g->handle && bos[i].open) {
            bos[i].open = FALSE;
            bo_closed++;
            return 0;
        }
    UNREACHED();
}

int drmModeAddFB2(int fd, uint32_t width, uint32_t height, uint32_t fourcc,
                  const uint32_t handles[4], const uint32_t pitches[4], const uint32_t offsets[4],
                  uint32_t *id, uint32_t flags)
{
    CHECK(fd == FD && fb_count < 16 && !flags && handles[0] && pitches[0] && !(pitches[0] & 63));
    fb_calls++;
    if (fb_refuse) {
        errno = fb_refuse;
        return -1;
    }
    fbs[fb_count] = (struct mock_fb){.id = 500u + (uint32_t)fb_count,
                                     .handle = handles[0],
                                     .fourcc = fourcc,
                                     .width = width,
                                     .height = height,
                                     .pitch = {pitches[0], pitches[1]},
                                     .offset = {offsets[0], offsets[1]},
                                     .alive = TRUE};
    *id = fbs[fb_count++].id;
    return 0;
}
static struct mock_fb *fb_of(uint32_t id)
{
    for (int i = 0; i < fb_count; i++)
        if (fbs[i].id == id)
            return &fbs[i];
    return NULL;
}
int drmModeRmFB(int fd, uint32_t id)
{
    struct mock_fb *f = fb_of(id);
    CHECK(fd == FD && f && f->alive);
    if (plane.fb == id) {
        rmfb_shown = TRUE;
        errno = EBUSY;
        return -1;
    }
    f->alive = FALSE;
    note(EV_RMFB);
    return 0;
}

int drmModeSetPlane(int fd, uint32_t plane_id, uint32_t crtc_id, uint32_t fb_id, uint32_t flags,
                    int32_t crtc_x, int32_t crtc_y, uint32_t crtc_w, uint32_t crtc_h,
                    uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h)
{
    CHECK(fd == FD && plane_id == PLANE_ID && !flags);
    if (!fb_id) {
        CHECK(!crtc_id);
        if (scribble)
            memset(scribble, 0xee, scribble_size);
        plane.fb = plane.crtc = 0;
        note(EV_PLANE_OFF);
        return 0;
    }
    CHECK(fb_of(fb_id) && fb_of(fb_id)->alive && (crtc_id == CRTC0_ID || crtc_id == CRTC1_ID));
    plane.sets++;
    if (plane.refuse || plane.range == RANGE_FULL) {
        errno = plane.refuse ? plane.refuse : EINVAL;
        return -1;
    }
    plane.crtc = crtc_id;
    plane.fb = fb_id;
    plane.dst_x = crtc_x;
    plane.dst_y = crtc_y;
    plane.dst_w = crtc_w;
    plane.dst_h = crtc_h;
    plane.src_x = src_x;
    plane.src_y = src_y;
    plane.src_w = src_w;
    plane.src_h = src_h;
    note(EV_SET_PLANE);
    return 0;
}

int drmModeObjectSetProperty(int fd, uint32_t object_id, uint32_t object_type, uint32_t property_id,
                             uint64_t value)
{
    CHECK(fd == FD && object_id == PLANE_ID && object_type == DRM_MODE_OBJECT_PLANE);
    if (plane.refuse_props) {
        errno = plane.refuse_props;
        return -errno;
    }
    /* The kernel checks the plane's state with the new value: a framebuffer in full range is
     * refused, unless this write makes it limited. */
    if (plane.fb && plane.range == RANGE_FULL &&
        (property_id != PROP_RANGE || value != RANGE_LIMITED)) {
        errno = EINVAL;
        return -errno;
    }
    if (property_id == PROP_COLORKEY) {
        CHECK(!plane.no_colorkey);
        plane.colorkey = value;
        plane.colorkey_sets++;
        if (!value)
            note(EV_KEY_OFF);
    } else if (property_id == PROP_BRIGHTNESS)
        plane.brightness = value;
    else if (property_id == PROP_CONTRAST) {
        plane.contrast = value;
        plane.contrast_sets++;
    } else if (property_id == PROP_SATURATION && plane.has_saturation)
        plane.saturation = value;
    else if (property_id == PROP_ENCODING && plane.encodings) {
        CHECK(value == ENC_BT601 || (value == ENC_BT709 && plane.encodings == 2));
        plane.encoding = value;
        plane.encoding_sets++;
        note(value == ENC_BT709 ? EV_BT709 : EV_BT601);
    } else if (property_id == PROP_RANGE && plane.has_range) {
        CHECK(value == RANGE_LIMITED || value == RANGE_FULL);
        plane.range = value;
        plane.range_sets++;
    } else
        UNREACHED();
    return 0;
}

/* The plane resources: a primary plane without NV12, then the overlay plane. */
static uint32_t plane_ids[2] = {39, PLANE_ID};
static drmModePlaneRes plane_res = {.count_planes = 2, .planes = plane_ids};
drmModePlaneResPtr drmModeGetPlaneResources(int fd)
{
    CHECK(fd == FD);
    return &plane_res;
}
void drmModeFreePlaneResources(drmModePlaneResPtr res)
{
    CHECK(res == &plane_res);
}
drmModePlanePtr drmModeGetPlane(int fd, uint32_t id)
{
    static uint32_t primary_formats[] = {0x34325258}, overlay_formats[] = {FOURCC_NV12};
    drmModePlanePtr p = calloc(1, sizeof(*p));
    CHECK(fd == FD && p && (id == 39 || id == PLANE_ID));
    p->plane_id = id;
    p->possible_crtcs = 3;
    p->count_formats = 1;
    p->formats = id == PLANE_ID ? overlay_formats : primary_formats;
    if (id == PLANE_ID) {
        p->fb_id = plane.fb;
        p->crtc_id = plane.crtc;
    }
    return p;
}
void drmModeFreePlane(drmModePlanePtr p)
{
    free(p);
}

/* COLORKEY, BRIGHTNESS -128..127 at 0 (a signed range, as the kernel's), CONTRAST 0..255 at 64,
 * SATURATION 0..1023 at 128 and COLOR_ENCODING (when the plane has them). */
drmModeObjectPropertiesPtr drmModeObjectGetProperties(int fd, uint32_t id, uint32_t type)
{
    drmModeObjectPropertiesPtr props = calloc(1, sizeof(*props));
    CHECK(fd == FD && id == PLANE_ID && type == DRM_MODE_OBJECT_PLANE && props);
    props->props = calloc(6, sizeof(uint32_t));
    props->prop_values = calloc(6, sizeof(uint64_t));
    const uint32_t ids[6] = {PROP_COLORKEY,   PROP_BRIGHTNESS, PROP_CONTRAST,
                             PROP_SATURATION, PROP_ENCODING,   PROP_RANGE};
    const uint64_t values[6] = {0, 0, 64, 128, plane.encoding, plane.range};
    for (unsigned i = 0; i < 6; i++)
        if ((ids[i] != PROP_SATURATION || plane.has_saturation) &&
            (ids[i] != PROP_COLORKEY || !plane.no_colorkey) &&
            (ids[i] != PROP_ENCODING || plane.encodings) &&
            (ids[i] != PROP_RANGE || plane.has_range)) {
            props->props[props->count_props] = ids[i];
            props->prop_values[props->count_props++] = values[i];
        }
    return props;
}
void drmModeFreeObjectProperties(drmModeObjectPropertiesPtr props)
{
    if (!props)
        return;
    free(props->props);
    free(props->prop_values);
    free(props);
}
drmModePropertyPtr drmModeGetProperty(int fd, uint32_t id)
{
    static const char *const names[] = {"COLORKEY",   "BRIGHTNESS",     "CONTRAST",
                                        "SATURATION", "COLOR_ENCODING", "COLOR_RANGE"};
    drmModePropertyPtr p = calloc(1, sizeof(*p));
    CHECK(fd == FD && p && id >= PROP_COLORKEY && id <= PROP_RANGE);
    p->prop_id = id;
    snprintf(p->name, sizeof(p->name), "%s", names[id - PROP_COLORKEY]);
    if (id == PROP_RANGE) { /* the kernel's enum: its names, full range listed first here */
        p->flags = DRM_MODE_PROP_ENUM;
        p->count_enums = 2;
        p->enums = calloc(2, sizeof(*p->enums));
        CHECK(p->enums);
        p->enums[0] =
            (struct drm_mode_property_enum){.value = RANGE_FULL, .name = "YCbCr full range"};
        p->enums[1] =
            (struct drm_mode_property_enum){.value = RANGE_LIMITED, .name = "YCbCr limited range"};
        return p;
    }
    if (id == PROP_ENCODING) { /* the kernel's enum: its names, BT.709 listed first here */
        p->flags = DRM_MODE_PROP_ENUM;
        p->count_enums = plane.encodings;
        p->enums = calloc(2, sizeof(*p->enums));
        CHECK(p->enums);
        const int first = plane.encodings == 2;
        p->enums[first] =
            (struct drm_mode_property_enum){.value = ENC_BT601, .name = "ITU-R BT.601 YCbCr"};
        if (first)
            p->enums[0] =
                (struct drm_mode_property_enum){.value = ENC_BT709, .name = "ITU-R BT.709 YCbCr"};
        return p;
    }
    p->flags = id == PROP_BRIGHTNESS ? DRM_MODE_PROP_SIGNED_RANGE : DRM_MODE_PROP_RANGE;
    p->count_values = 2;
    p->values = calloc(2, sizeof(uint64_t));
    p->values[0] = id == PROP_BRIGHTNESS ? (uint64_t)(int64_t)-128 : 0;
    p->values[1] = id == PROP_SATURATION   ? 1023
                   : id == PROP_COLORKEY   ? 0x1ffffff
                   : id == PROP_BRIGHTNESS ? 127
                                           : 255;
    return p;
}
void drmModeFreeProperty(drmModePropertyPtr p)
{
    if (!p)
        return;
    free(p->values);
    free(p->enums);
    free(p);
}

/* X: atoms of this generation, the screen, the window's pixmap, regions of one box. */
Atom MakeAtom(const char *name, unsigned len, Bool create)
{
    static const char *const known[] = {"XV_COLORKEY",   "XV_AUTOPAINT_COLORKEY", "XV_PIPE",
                                        "XV_BRIGHTNESS", "XV_CONTRAST",           "XV_SATURATION",
                                        "XV_ITURBT_709"};
    CHECK(create && strlen(name) == len);
    for (unsigned i = 0; i < 7; i++)
        if (!strcmp(name, known[i]))
            return generation_base + i;
    UNREACHED();
}
xf86CrtcConfigPtr XF86_CRTC_CONFIG_PTR(ScrnInfoPtr s)
{
    CHECK(s == &model_scrn);
    return &config;
}
ScrnInfoPtr xf86ScreenToScrn(ScreenPtr screen)
{
    CHECK(screen == &model_screen);
    return &model_scrn;
}
static PixmapPtr get_window_pixmap(WindowPtr w)
{
    CHECK(w == &window || w == &window2);
    return redirect ? &window_pixmap : &screen_pixmap;
}
static PixmapPtr get_screen_pixmap(ScreenPtr screen)
{
    CHECK(screen == &model_screen);
    return &screen_pixmap;
}
static ScreenRec model_screen = {.blackPixel = BLACK_PIXEL,
                                 .GetWindowPixmap = get_window_pixmap,
                                 .GetScreenPixmap = get_screen_pixmap};

/* PBS1 surfaces: DRI3 pixmaps by XID (two on this screen, one on another), their records over
 * 2048-pitch NV12 BOs of 1920x1080 in host memory. */
#define SURFACE_PITCH 2048u
#define SURFACE_CHROMA (2048u * 1088u)
#define SURFACE_SIZE (SURFACE_CHROMA * 3u / 2u)
static ScreenRec other_screen;
static PixmapRec surface_pixmap[3];
static struct poulsback_pixmap surface_priv[3];
static int lookups;
ClientPtr serverClient;
int dixLookupResourceByType(void **result, XID id, RESTYPE rtype, ClientPtr client, Mask access)
{
    CHECK(rtype == RT_PIXMAP && client == serverClient && access == DixReadAccess);
    lookups++;
    if (id < 0x400001 || id > 0x400003) {
        *result = NULL;
        return BadValue;
    }
    *result = &surface_pixmap[id - 0x400001];
    return Success;
}
void *exaGetPixmapDriverPrivate(PixmapPtr pixmap)
{
    return pixmap->exa_driver_priv;
}
void RegionNull(RegionPtr region)
{
    memset(region, 0, sizeof(*region));
}
void RegionEmpty(RegionPtr region)
{
    memset(region, 0, sizeof(*region));
}
void RegionUninit(RegionPtr region)
{
    memset(region, 0, sizeof(*region));
}
Bool RegionEqual(RegionPtr a, RegionPtr b)
{
    return !memcmp(&a->extents, &b->extents, sizeof(a->extents));
}
BoxPtr RegionExtents(RegionPtr region)
{
    return &region->extents;
}
Bool RegionCopy(RegionPtr dst, RegionPtr src)
{
    *dst = *src;
    return TRUE;
}
void RegionInit(RegionPtr region, BoxPtr box, int size)
{
    CHECK(size == 1);
    *region = (RegionRec){.extents = *box};
}
/* Of extents: exact for the one-box regions these suites use. */
Bool RegionIntersect(RegionPtr dst, RegionPtr a, RegionPtr b)
{
    BoxRec e = {a->extents.x1 > b->extents.x1 ? a->extents.x1 : b->extents.x1,
                a->extents.y1 > b->extents.y1 ? a->extents.y1 : b->extents.y1,
                a->extents.x2 < b->extents.x2 ? a->extents.x2 : b->extents.x2,
                a->extents.y2 < b->extents.y2 ? a->extents.y2 : b->extents.y2};
    if (e.x2 < e.x1 || e.y2 < e.y1)
        e = (BoxRec){0};
    *dst = (RegionRec){.extents = e};
    return TRUE;
}
/* The black under a strip the plane leaves (its last clip), counted apart from the key. */
static unsigned blacks;
static RegionRec black_clip;
void xf86XVFillKeyHelperDrawable(DrawablePtr drawable, CARD32 key, RegionPtr clip)
{
    CHECK((drawable == &window.drawable || drawable == &window2.drawable) && plane.fb);
    if (key == BLACK_PIXEL && key != painted_key) {
        blacks++;
        black_clip = *clip;
        return;
    }
    CHECK(key == painted_key);
    keys++;
    key_draw = drawable;
    key_clip = *clip;
    note(EV_KEY);
}
int poulsback_video_fallback_put(ScrnInfoPtr scrn, const struct poulsback_video_put *p, int image,
                                 unsigned char *buf, short width, short height, Bool bt709,
                                 RegionPtr clip, DrawablePtr draw)
{
    CHECK(scrn == &model_scrn && (draw == &window.drawable || draw == &window2.drawable) && clip);
    tex.calls++;
    tex.image = image;
    tex.bt709 = bt709;
    tex.width = width;
    tex.height = height;
    tex.buf = buf;
    tex.first = buf[0];
    tex.put = *p;
    if (image == FOURCC_NV12)
        memcpy(tex_nv12, buf, (size_t)width * (size_t)height * 3 / 2);
    note(EV_TEXTURED);
    return Success;
}
void poulsback_video_query_best_size(ScrnInfoPtr scrn, Bool motion, short vid_w, short vid_h,
                                     short drw_w, short drw_h, unsigned int *p_w, unsigned int *p_h,
                                     void *data)
{
    UNREACHED();
}
static int warnings;
void xf86DrvMsg(int index, MessageType type, const char *text, ...)
{
    (void)index;
    (void)text;
    warnings += type == X_WARNING;
}
static char logged[512];
void xf86Msg(MessageType type, const char *text, ...)
{
    va_list args;
    (void)type;
    va_start(args, text);
    vsnprintf(logged, sizeof(logged), text, args);
    va_end(args);
}

/* The adaptor of one generation, its port and a client's frame. */
static XF86VideoAdaptorRec adaptor;
static struct poulsback_xv_overlay *ov;
static unsigned char frame[1920 * 1088 * 2];

/* An extended screen of 3200x1080: CRTC 0 1280x800 at 0,0, CRTC 1 1920x1080 at 1280,0, both
 * on; a fresh plane and adaptor. */
static void reset(Bool saturation)
{
    for (int i = 0; i < bo_count; i++)
        free(bos[i].map);
    memset(bos, 0, sizeof(bos));
    memset(fbs, 0, sizeof(fbs));
    memset(&plane, 0, sizeof(plane));
    plane.encodings = 2;
    plane.has_range = TRUE;
    model_scrn.vtSema = TRUE;
    memset(&tex, 0, sizeof(tex));
    bo_count = bo_closed = fb_count = event_count = keys = 0;
    rmfb_shown = redirect = FALSE;
    fb_refuse = lookups = fb_calls = warnings = 0;
    window.drawable.depth = window2.drawable.depth = 24;
    window.redirectDraw = window2.redirectDraw = frame_window.redirectDraw = 0;
    window.parent = window2.parent = NULL;
    key_draw = NULL;
    for (int i = 0; i < 3; i++) {
        free(surface_priv[i].map);
        surface_priv[i] = (struct poulsback_pixmap){.handle = 900u + (uint32_t)i,
                                                    .flags = POULSBACK_BO_CPU_WC,
                                                    .shared = TRUE,
                                                    .listed = TRUE,
                                                    .size = SURFACE_SIZE,
                                                    .map = malloc(SURFACE_SIZE)};
        CHECK(surface_priv[i].map);
        for (size_t k = 0; k < SURFACE_SIZE; k++)
            ((unsigned char *)surface_priv[i].map)[k] = (unsigned char)(k * 13 + 5 + (size_t)i);
        surface_pixmap[i] =
            (PixmapRec){.drawable = {.type = DRAWABLE_PIXMAP,
                                     .pScreen = i == 2 ? &other_screen : &model_screen},
                        .exa_driver_priv = &surface_priv[i]};
    }
    plane.has_saturation = saturation;
    for (int i = 0; i < 2; i++) {
        model_crtc[i] = (xf86CrtcRec){.scrn = &model_scrn,
                                      .enabled = TRUE,
                                      .rotation = RR_Rotate_0,
                                      .driver_private = &private_crtc[i]};
        private_crtc[i].off = FALSE;
    }
    model_crtc[0].mode.HDisplay = 1280;
    model_crtc[0].mode.VDisplay = 800;
    model_crtc[1].x = 1280;
    model_crtc[1].mode.HDisplay = 1920;
    model_crtc[1].mode.VDisplay = 1080;
    for (size_t i = 0; i < sizeof(frame); i++)
        frame[i] = (unsigned char)(i * 7 + 3);
    ov = poulsback_xv_overlay_init(&model_screen, &model_pb, &adaptor);
    CHECK(ov != NULL && adaptor.nPorts == 1 && adaptor.pPortPrivates[0].ptr == ov);
}

static RegionRec clip_of(int x, int y, int w, int h)
{
    return (RegionRec){.extents = {(short)x, (short)y, (short)(x + w), (short)(y + h)}};
}

/* PutImage of a WIDTH x HEIGHT FOURCC frame, whole, to W x H at X,Y. */
static int put(int fourcc, short width, short height, int x, int y, int w, int h)
{
    RegionRec clip = clip_of(x, y, w, h);
    return adaptor.PutImage(&model_scrn, 0, 0, (short)x, (short)y, width, height, (short)w,
                            (short)h, fourcc, frame, width, height, FALSE, &clip, ov,
                            &window.drawable);
}
static int reput(short width, short height, int x, int y, int w, int h)
{
    RegionRec clip = clip_of(x, y, w, h);
    return adaptor.ReputImage(&model_scrn, 0, 0, (short)x, (short)y, width, height, (short)w,
                              (short)h, &clip, ov, &window.drawable);
}

/* The ring buffer a framebuffer is on. */
static struct mock_bo *bo_of_fb(uint32_t fb)
{
    for (int i = 0; i < bo_count; i++)
        if (bos[i].handle == fb_of(fb)->handle)
            return &bos[i];
    return NULL;
}

/* Three buffers in turn on CRTC 0, the key painted once per clip after the plane shows the frame;
 * the fourth frame reuses the first buffer; a new geometry turns the plane off before the shown
 * framebuffer goes. */
static void test_ring(void)
{
    uint32_t shown[4];
    reset(TRUE);
    for (int i = 0; i < 4; i++) {
        CHECK(put(FOURCC_I420, 720, 480, 100, 50, 720, 480) == Success);
        shown[i] = plane.fb;
        CHECK(plane.crtc == CRTC0_ID && plane.dst_x == 100 && plane.dst_y == 50);
        CHECK(plane.dst_w == 720 && plane.src_w == 720u << 16 && plane.src_h == 480u << 16);
        /* The client's luma rows went to the buffer the plane shows. */
        CHECK(!memcmp(bo_of_fb(plane.fb)->map, frame, 720));
    }
    CHECK(bo_count == 3 && fb_count == 3 && shown[3] == shown[0] && shown[1] != shown[0]);
    CHECK(shown[2] != shown[1] && keys == 1 && events[0] == EV_SET_PLANE && events[1] == EV_KEY);
    CHECK(plane.colorkey == (KEY_ON | KEY_DEFAULT) && ov->shown == 4);
    /* A new clip is painted again. */
    CHECK(put(FOURCC_I420, 720, 480, 100, 60, 720, 480) == Success && keys == 2);
    CHECK(key_clip.extents.y1 == 60);
    /* A new geometry: the plane lets go first, then the three framebuffers and BOs go. */
    event_count = 0;
    CHECK(put(FOURCC_YUY2, 640, 360, 100, 60, 640, 360) == Success);
    CHECK(!rmfb_shown && events[0] == EV_PLANE_OFF && events[1] == EV_RMFB);
    CHECK(bo_closed == 3 && bo_count == 6 && fb_of(plane.fb)->fourcc == fbs[3].fourcc);
    CHECK(fbs[3].fourcc == FOURCC('Y', 'U', 'Y', 'V') && fb_of(plane.fb)->width == 640);
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(!plane.fb && bo_closed == 6 && strstr(logged, " 6 shown (0 PBS1") != NULL);
}

/* A window at odd edges: the plane takes its even inside (HW-OVL-003), the key is painted
 * there only and the strip of the clip outside it black, once per clip and placement; an even
 * window paints no black. */
static void test_odd_window(void)
{
    reset(TRUE);
    blacks = 0;
    CHECK(put(FOURCC_I420, 720, 480, 101, 51, 721, 481) == Success && plane.fb && !tex.calls);
    CHECK(plane.dst_x == 102 && plane.dst_y == 52 && plane.dst_w == 720 && plane.dst_h == 480);
    CHECK(plane.src_x == (uint32_t)(((int64_t)720 << 16) / 721) &&
          plane.src_y == (uint32_t)(((int64_t)480 << 16) / 481));
    CHECK(keys == 1 && blacks == 1 && black_clip.extents.x1 == 101 && black_clip.extents.x2 == 822);
    CHECK(key_clip.extents.x1 == 102 && key_clip.extents.y1 == 52 && key_clip.extents.x2 == 822 &&
          key_clip.extents.y2 == 532);
    CHECK(put(FOURCC_I420, 720, 480, 101, 51, 721, 481) == Success && keys == 1 && blacks == 1);
    CHECK(put(FOURCC_I420, 720, 480, 100, 50, 720, 480) == Success && keys == 2 && blacks == 1);
    CHECK(key_clip.extents.x1 == 100 && key_clip.extents.x2 == 820);
}

/* The second CRTC at 1280,0: a window inside it shows there, in its coordinates; one across both
 * goes textured without a ring copy, the plane off first and no key painted; NV12 reaches the
 * textured port as it is. Offscreen and redirected windows go textured too. */
static void test_placement(void)
{
    reset(TRUE);
    CHECK(put(FOURCC_NV12, 1280, 720, 1500, 100, 960, 540) == Success);
    CHECK(plane.crtc == CRTC1_ID && plane.dst_x == 220 && plane.dst_y == 100 && keys == 1);
    CHECK(fb_of(plane.fb)->fourcc == (uint32_t)FOURCC_NV12);
    /* Across both CRTCs (x 960..1600). */
    event_count = 0;
    CHECK(put(FOURCC_NV12, 1280, 720, 960, 100, 640, 360) == Success);
    CHECK(tex.calls == 1 && tex.image == FOURCC_NV12 && tex.buf == frame);
    CHECK(tex.width == 1280 && tex.height == 720 && tex.put.drw_x == 960);
    CHECK(events[0] == EV_PLANE_OFF && events[1] == EV_TEXTURED && event_count == 2);
    CHECK(!plane.fb && keys == 1 && ov->fallback[POULSBACK_OVERLAY_STRADDLE] == 1);
    poulsback_xv_overlay_close(&model_pb, ov);
    /* A fresh adaptor whose first frame straddles: no buffer is made for it. */
    reset(TRUE);
    CHECK(put(FOURCC_I420, 720, 480, 960, 100, 720, 480) == Success);
    CHECK(tex.calls == 1 && tex.image == FOURCC_I420 && !bo_count && !plane.sets && !keys);
    CHECK(put(FOURCC_I420, 720, 480, 3300, 100, 720, 480) == Success && tex.calls == 2);
    CHECK(ov->fallback[POULSBACK_OVERLAY_OFFSCREEN] == 1 && !bo_count);
    window.redirectDraw = 1; /* an ARGB window: blended by the compositor */
    window.drawable.depth = 32;
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && tex.calls == 3);
    CHECK(!bo_count && !plane.sets);
    window.redirectDraw = 0;
    window.drawable.depth = 24;
    /* A CRTC that is off or rotated is not used. */
    private_crtc[0].off = TRUE;
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && tex.calls == 4);
    private_crtc[0].off = FALSE;
    model_crtc[0].rotation = RR_Rotate_180;
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && tex.calls == 5);
    CHECK(ov->fallback[POULSBACK_OVERLAY_UNUSABLE] == 2 && !bo_count);
    model_crtc[0].rotation = RR_Rotate_0;
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* Beside an SGX545 a frame shrunk to exactly half goes on the plane, one a little smaller to the
 * textured port, each copied once: the textured one not into the ring first, and without a call to
 * the kernel. An SGX535 shows them all. */
static void test_downscale(void)
{
    static const struct {
        short width, height;
        int w, h;
        Bool half; /* within the SGX545's */
    } of[] = {{1280, 720, 640, 360, TRUE},
              {1280, 720, 638, 360, FALSE},
              {1920, 1080, 960, 540, TRUE},
              {1920, 1080, 640, 360, FALSE}};
    for (int limited = 0; limited < 2; limited++)
        for (size_t i = 0; i < sizeof(of) / sizeof(of[0]); i++) {
            const Bool shown = of[i].half || !limited;
            model_pb.core = limited ? SGX_USE_SGX545 : SGX_USE_SGX535;
            reset(TRUE);
            CHECK(put(FOURCC_NV12, of[i].width, of[i].height, 100, 40, of[i].w, of[i].h) ==
                  Success);
            CHECK(plane.sets == shown && tex.calls == !shown && !ov->refused);
            /* without a ring nothing was copied into it, and the port gets the client's image */
            CHECK((bo_count != 0) == shown && ov->shown == (unsigned long)shown);
            CHECK(shown || tex.buf == frame);
            CHECK(ov->fallback[POULSBACK_OVERLAY_SCALE] == (unsigned long)!shown);
            poulsback_xv_overlay_close(&model_pb, ov);
        }
    model_pb.core = SGX_USE_SGX535;
}

/* The panel's CRTC turned off by RandR with the external one at 0,0 (`xrandr --output LVDS-1 --off
 * --output HDMI-1 --auto`): a full-screen window shows on the external CRTC's plane, whatever mode
 * the disabled CRTC still holds. */
static void test_panel_off(void)
{
    reset(TRUE);
    model_crtc[0].enabled = FALSE; /* its 1280x800 at 0,0 kept */
    model_crtc[1].x = 0;
    CHECK(put(FOURCC_I420, 1920, 1080, 0, 0, 1920, 1080) == Success);
    CHECK(!tex.calls && plane.crtc == CRTC1_ID && plane.dst_x == 0 && plane.dst_w == 1920);
    CHECK(plane.dst_h == 1080 && !ov->fallback[POULSBACK_OVERLAY_STRADDLE] && keys == 1);
    /* XV_PIPE pinned to the disabled CRTC: it reaches nothing. */
    CHECK(adaptor.SetPortAttribute(&model_scrn, generation_base + 2, 0, ov) == Success);
    CHECK(put(FOURCC_I420, 1920, 1080, 0, 0, 1920, 1080) == Success && tex.calls == 1);
    CHECK(ov->fallback[POULSBACK_OVERLAY_OFFSCREEN] == 1);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* The server stops the port when the video area is covered while the window stays partly visible
 * (xf86XVReputImage's clipped-away case; a window covered whole loses its port instead) and reputs
 * it when the area is uncovered, at an unchanged clip: the kept frame shows again and its key is
 * painted again. A new frame drawn textured meanwhile is not replaced by it. */
static void test_stop_reput(void)
{
    reset(TRUE);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    const uint32_t fb = plane.fb;
    adaptor.StopVideo(&model_scrn, ov, FALSE);
    CHECK(!plane.fb && keys == 1);
    CHECK(reput(720, 480, 100, 100, 720, 480) == Success);
    CHECK(plane.fb == fb && keys == 2 && !tex.calls);
    /* Stopped, then a frame across both CRTCs (textured): a reput does not bring the old one back. */
    adaptor.StopVideo(&model_scrn, ov, FALSE);
    CHECK(put(FOURCC_I420, 720, 480, 960, 100, 720, 480) == Success && tex.calls == 1);
    CHECK(reput(720, 480, 100, 100, 720, 480) == Success && !plane.fb && tex.calls == 1);
    /* Stopped for good: nothing to show. */
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(reput(720, 480, 100, 100, 720, 480) == Success && !plane.fb);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* ReputImage: the last frame at the new place on the plane; where it no longer fits, read back
 * from the ring for the textured port once, then nothing until the next frame. */
static void test_reput(void)
{
    reset(TRUE);
    CHECK(put(FOURCC_YV12, 720, 480, 100, 100, 720, 480) == Success);
    const uint32_t fb = plane.fb;
    CHECK(reput(720, 480, 200, 150, 720, 480) == Success);
    CHECK(plane.fb == fb && plane.dst_x == 200 && plane.dst_y == 150 && !tex.calls && keys == 2);
    /* Across both CRTCs: the frame read back, in the client's layout, the plane off first. */
    event_count = 0;
    CHECK(reput(720, 480, 960, 150, 720, 480) == Success);
    CHECK(events[0] == EV_PLANE_OFF && events[1] == EV_TEXTURED && !plane.fb);
    CHECK(tex.calls == 1 && tex.image == FOURCC_YV12 && tex.width == 720 && tex.height == 480);
    CHECK(tex.buf != frame && tex.first == frame[0] && ov->read_back == 1);
    CHECK(tex.put.drw_x == 960 && tex.put.src_w == 720);
    /* The plane is off: a later move waits for the next frame. */
    CHECK(reput(720, 480, 970, 150, 720, 480) == Success && tex.calls == 1 && !plane.fb);
    CHECK(ov->read_back == 1);
    /* A compositor redirects the shown window at depth 32: textured from the ring, too. */
    CHECK(put(FOURCC_YV12, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    window.redirectDraw = 1;
    window.drawable.depth = 32;
    CHECK(reput(720, 480, 100, 100, 720, 480) == Success && tex.calls == 2 && !plane.fb);
    window.redirectDraw = 0;
    window.drawable.depth = 24;
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(strstr(logged, " 2 read back") != NULL);
}

/* EIO or ENODEV from SetPlane: textured for the rest of the server's life, no more SetPlane;
 * EINVAL is that frame's alone. Neither paints the key. */
static void test_broken(void)
{
    const int errs[3] = {EINVAL, EIO, ENODEV};
    for (int i = 0; i < 3; i++) {
        reset(TRUE);
        plane.refuse = errs[i];
        CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
        CHECK(tex.calls == 1 && plane.sets == 1 && !keys && ov->refused == 1);
        CHECK(ov->broken == (errs[i] != EINVAL));
        plane.refuse = 0;
        CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
        CHECK(plane.sets == (i ? 1 : 2) && tex.calls == (i ? 2 : 1) && keys == (i ? 0 : 1));
        poulsback_xv_overlay_close(&model_pb, ov);
    }
}

/* XV_PIPE takes -1 to the last CRTC only; a pinned CRTC shows its part of a window across both,
 * the source cut in proportion. */
static void test_pipe(void)
{
    Atom pipe = generation_base + 2;
    INT32 value = 7;
    reset(TRUE);
    CHECK(adaptor.SetPortAttribute(&model_scrn, pipe, 2, ov) == BadValue);
    CHECK(adaptor.SetPortAttribute(&model_scrn, pipe, -2, ov) == BadValue);
    CHECK(adaptor.GetPortAttribute(&model_scrn, pipe, &value, ov) == Success && value == -1);
    CHECK(adaptor.SetPortAttribute(&model_scrn, pipe, 1, ov) == Success);
    CHECK(adaptor.pAttributes[2].min_value == -1 && adaptor.pAttributes[2].max_value == 1);
    /* 960..1600 at 1:1: CRTC 1 shows 1280..1600, the source from 320. */
    CHECK(put(FOURCC_I420, 640, 360, 960, 100, 640, 360) == Success && !tex.calls);
    CHECK(plane.crtc == CRTC1_ID && plane.dst_x == 0 && plane.dst_w == 320);
    CHECK(plane.src_x == 320u << 16 && plane.src_w == 320u << 16);
    CHECK(adaptor.SetPortAttribute(&model_scrn, pipe, 0, ov) == Success);
    CHECK(put(FOURCC_I420, 640, 360, 960, 100, 640, 360) == Success);
    CHECK(plane.crtc == CRTC0_ID && plane.dst_x == 960 && plane.dst_w == 320 && !plane.src_x);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* A regeneration: the atoms are this generation's, the attribute list the plane's (without
 * SATURATION here), an earlier generation's atom is not matched. */
static void test_regeneration(void)
{
    INT32 value = 0;
    reset(TRUE);
    CHECK(adaptor.nAttributes == 7 && !strcmp(adaptor.pAttributes[5].name, "XV_SATURATION"));
    CHECK(!strcmp(adaptor.pAttributes[6].name, "XV_ITURBT_709"));
    CHECK(adaptor.GetPortAttribute(&model_scrn, 105, &value, ov) == Success && value == 128);
    CHECK(adaptor.SetPortAttribute(&model_scrn, 105, 2000, ov) == Success);
    CHECK(plane.saturation == 1023);
    poulsback_xv_overlay_close(&model_pb, ov);
    generation_base = 300;
    reset(FALSE);
    CHECK(adaptor.nAttributes == 6 && !strcmp(adaptor.pAttributes[4].name, "XV_CONTRAST"));
    CHECK(!strcmp(adaptor.pAttributes[5].name, "XV_ITURBT_709"));
    CHECK(adaptor.GetPortAttribute(&model_scrn, 105, &value, ov) == BadMatch);
    CHECK(adaptor.GetPortAttribute(&model_scrn, 305, &value, ov) == BadMatch);
    /* BRIGHTNESS is a signed range: its negative half reaches the plane, sign-extended. */
    CHECK(adaptor.GetPortAttribute(&model_scrn, 303, &value, ov) == Success && value == 0);
    CHECK(adaptor.pAttributes[3].min_value == -128 && adaptor.pAttributes[3].max_value == 127);
    CHECK(adaptor.SetPortAttribute(&model_scrn, 303, -5, ov) == Success);
    CHECK(plane.brightness == (uint64_t)(int64_t)-5);
    CHECK(adaptor.GetPortAttribute(&model_scrn, 303, &value, ov) == Success && value == -5);
    CHECK(adaptor.SetPortAttribute(&model_scrn, 303, -500, ov) == Success);
    CHECK(plane.brightness == (uint64_t)(int64_t)-128);
    CHECK(adaptor.SetPortAttribute(&model_scrn, 300, 0x123456, ov) == Success);
    CHECK(adaptor.GetPortAttribute(&model_scrn, 300, &value, ov) == Success && value == 0x123456);
    CHECK(adaptor.SetPortAttribute(&model_scrn, 100, 1, ov) == BadMatch);
    poulsback_xv_overlay_close(&model_pb, ov);
    generation_base = 100;
}

/* Key pass-through is PBS1's alone: other images in a redirected window (itself, or a child of a
 * redirected top level) stay textured, as before, at depth 24 too. A window Present flipped (its
 * pixmap not the screen's, nothing redirected) takes the plane and is not counted as keyed. */
static void test_keyed(void)
{
    reset(TRUE);
    window.redirectDraw = 1;
    CHECK(put(FOURCC_YV12, 720, 480, 1400, 100, 720, 480) == Success && tex.calls == 1);
    CHECK(!plane.sets && !keys && !bo_count && ov->fallback[POULSBACK_OVERLAY_SCALE + 1] == 1);
    window.redirectDraw = 0;
    frame_window.redirectDraw = 2;
    window.parent = &frame_window;
    CHECK(put(FOURCC_YV12, 720, 480, 1400, 100, 720, 480) == Success && tex.calls == 2);
    CHECK(!plane.sets && ov->fallback[POULSBACK_OVERLAY_SCALE + 1] == 2);
    frame_window.redirectDraw = 0;
    redirect = TRUE;
    CHECK(put(FOURCC_YV12, 720, 480, 1400, 100, 720, 480) == Success && tex.calls == 2);
    CHECK(plane.crtc == CRTC1_ID && plane.dst_x == 120 && keys == 1 && !ov->keyed);
    redirect = FALSE;
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(strstr(logged, " 1 shown (0 PBS1 surfaces, 0 in redirected windows)") != NULL);
}

/* The 32-byte PBS1 payload of surface pixmap ID. */
static struct poulsback_pbs1 payload;
static void surface(uint32_t id)
{
    payload = (struct poulsback_pbs1){.magic = POULSBACK_PBS1_FOURCC,
                                      .pixmap = id,
                                      .pitch = SURFACE_PITCH,
                                      .chroma_offset = SURFACE_CHROMA};
}
/* PutImage of the payload into WIN: a WIDTH x HEIGHT surface, whole, to W x H at X,Y. */
static int put_pbs1_in(WindowRec *win, short width, short height, int x, int y, int w, int h)
{
    RegionRec clip = clip_of(x, y, w, h);
    return adaptor.PutImage(&model_scrn, 0, 0, (short)x, (short)y, width, height, (short)w,
                            (short)h, (int)POULSBACK_PBS1_FOURCC, (unsigned char *)&payload, width,
                            height, FALSE, &clip, ov, &win->drawable);
}
static int put_pbs1(short width, short height, int x, int y, int w, int h)
{
    return put_pbs1_in(&window, width, height, x, y, w, h);
}

/* PBS1 shown: the surface's BO on the plane as NV12 at its pitch and chroma offset, no ring, no
 * copy; the framebuffer made once per pixmap; the image listed with its attributes answer. */
static void test_pbs1(void)
{
    unsigned short w = 1919, h = 1081;
    int pitches[3] = {0}, offsets[3] = {1};
    reset(TRUE);
    const XF86ImageRec *img = &adaptor.pImages[adaptor.nImages - 1];
    CHECK(adaptor.nImages == 6 && img->id == (int)POULSBACK_PBS1_FOURCC && img->type == XvYUV);
    CHECK(img->num_planes == 1 && img->bits_per_pixel == 12 && !memcmp(img->guid, "PBS1", 4));
    CHECK(adaptor.QueryImageAttributes(&model_scrn, (int)POULSBACK_PBS1_FOURCC, &w, &h, pitches,
                                       offsets) == 32);
    CHECK(w == 1920 && h == 1082 && pitches[0] == 32 && !offsets[0]);
    w = 4096;
    h = 2160;
    CHECK(adaptor.QueryImageAttributes(&model_scrn, (int)POULSBACK_PBS1_FOURCC, &w, &h, NULL,
                                       NULL) == 32);
    CHECK(w == 1920 && h == 1088);
    surface(0x400001);
    payload.flags = POULSBACK_PBS1_BT709;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    CHECK(!tex.calls && !bo_count && fb_count == 1 && plane.crtc == CRTC1_ID && !plane.dst_x);
    const struct mock_fb *f = fb_of(plane.fb);
    CHECK(f->fourcc == (uint32_t)FOURCC_NV12 && f->handle == 900 && f->width == 1920);
    CHECK(f->height == 1080 && f->pitch[0] == SURFACE_PITCH && f->pitch[1] == SURFACE_PITCH);
    CHECK(!f->offset[0] && f->offset[1] == SURFACE_CHROMA && keys == 1);
    CHECK(plane.src_w == 1920u << 16 && plane.src_h == 1080u << 16 && plane.dst_w == 1920);
    CHECK(surface_priv[0].overlay_fb == plane.fb);
    /* Again, and the next surface, then the first again: one framebuffer per pixmap. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && fb_count == 1);
    surface(0x400002);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && fb_count == 2);
    CHECK(fb_of(plane.fb)->handle == 901 && keys == 1);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && fb_count == 2);
    CHECK(plane.fb == surface_priv[0].overlay_fb && ov->shown == 4 && ov->pbs1 == 4);
    /* Letterboxed on the panel: 1920x1080 to 1280x720, downscaled by the plane. */
    CHECK(put_pbs1(1920, 1080, 0, 40, 1280, 720) == Success && plane.crtc == CRTC0_ID);
    CHECK(plane.dst_y == 40 && plane.dst_w == 1280 && plane.src_w == 1920u << 16);
    CHECK(fb_count == 2 && !tex.calls);
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(!plane.fb && !fbs[0].alive && !fbs[1].alive && !surface_priv[0].overlay_fb);
    CHECK(strstr(logged, " 5 shown (5 PBS1 surfaces, 0 in redirected windows)") != NULL);
}

/* One PBS1 refusal after a shown surface: ANSWER, the plane off, nothing textured; NEVER counts
 * it as never, else not now. */
static void refused(int answer, int got)
{
    CHECK(got == answer && !plane.fb && !tex.calls);
}

/* Each refusal and its answer. */
static void test_pbs1_refusals(void)
{
    reset(TRUE);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb);
    /* The source outside the image: BadValue, nothing changed. */
    {
        RegionRec clip = clip_of(1280, 0, 1920, 1080);
        CHECK(adaptor.PutImage(&model_scrn, 8, 0, 1280, 0, 1920, 1080, 1920, 1080,
                               (int)POULSBACK_PBS1_FOURCC, (unsigned char *)&payload, 1920, 1080,
                               FALSE, &clip, ov, &window.drawable) == BadValue);
        CHECK(plane.fb && !ov->never && !ov->not_now);
    }
    /* Never: a wrong or byte-swapped magic, an unknown flag, a reserved word, an unknown pixmap,
     * one of another screen, one that is not a CPU_WC import, a layout the kernel refuses. */
    const uint32_t magic[2] = {0, 0x50425331};
    for (int i = 0; i < 2; i++) {
        surface(0x400001);
        payload.magic = magic[i];
        refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
        CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == BadMatch);
        surface(0x400001);
        CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb);
    }
    surface(0x400001);
    payload.flags = 2;
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    for (int i = 0; i < 3; i++) {
        surface(0x400001);
        payload.reserved[i] = 1;
        refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    }
    const int lookups_before = lookups;
    surface(0x400009);
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    CHECK(lookups == lookups_before + 1);
    surface(0x400003);
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    surface(0x400002);
    surface_priv[1].flags = 0;
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    surface_priv[1].flags = POULSBACK_BO_CPU_WC;
    surface_priv[1].shared = FALSE;
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    surface_priv[1].shared = TRUE;
    void *map = surface_priv[1].map;
    surface_priv[1].map = NULL;
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    surface_priv[1].map = map;
    fb_refuse = EINVAL;
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    CHECK(!surface_priv[1].overlay_fb);
    fb_refuse = 0;
    CHECK(ov->never == 14 && !ov->not_now && fb_count == 1);
    /* A source over the plane's limit: never. */
    surface(0x400002);
    refused(BadMatch, put_pbs1(1936, 1080, 1280, 0, 1920, 1080));
    CHECK(ov->fallback[POULSBACK_OVERLAY_TOO_LARGE] == 1 && ov->never == 15);
    /* Not now: across both CRTCs, an unusable CRTC, a downscale of 4, a redirected depth-32
     * window, an EINVAL from SetPlane; each time the next good frame shows again, key repainted. */
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    int k = keys;
    refused(BadAlloc, put_pbs1(1920, 1080, 960, 0, 1920, 1080));
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && keys == k + 1);
    private_crtc[1].off = TRUE;
    refused(BadAlloc, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    private_crtc[1].off = FALSE;
    refused(BadAlloc, put_pbs1(1920, 1080, 1280, 0, 480, 270));
    window.redirectDraw = 1;
    window.drawable.depth = 32;
    refused(BadAlloc, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    window.drawable.depth = 24;
    window.redirectDraw = 0;
    plane.refuse = EINVAL;
    refused(BadAlloc, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    CHECK(!ov->broken && ov->not_now == 5 && ov->refused == 1);
    CHECK(ov->fallback[POULSBACK_OVERLAY_STRADDLE] == 1);
    CHECK(ov->fallback[POULSBACK_OVERLAY_UNUSABLE] == 1);
    CHECK(ov->fallback[POULSBACK_OVERLAY_SCALE] == 1);
    CHECK(ov->fallback[POULSBACK_OVERLAY_SCALE + 1] == 2);
    /* EIO latches the overlay: never, then never again without a SetPlane. */
    plane.refuse = EIO;
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    plane.refuse = 0;
    const int sets = plane.sets;
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    CHECK(ov->broken && plane.sets == sets && ov->never == 17 && ov->not_now == 5);
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(strstr(logged, "PBS1 5 not now and 17 never") != NULL);
}

/* The framebuffer cache's life: a pixmap that goes takes its framebuffer at once, or after the
 * plane lets go of it; a new layout replaces it; the port's stop keeps the cache, its end drops
 * it; ReputImage shows the same framebuffer or reads the surface back from its BO. */
static void test_pbs1_cache(void)
{
    reset(TRUE);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    surface(0x400002);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    const uint32_t first = surface_priv[0].overlay_fb, second = surface_priv[1].overlay_fb;
    /* The first, not shown, goes: its framebuffer with it. */
    poulsback_xv_overlay_forget(ov, &surface_priv[0]);
    CHECK(!fb_of(first)->alive && !surface_priv[0].overlay_fb && plane.fb == second);
    /* The shown one goes: kept until the next frame shows (on another surface). */
    poulsback_xv_overlay_forget(ov, &surface_priv[1]);
    CHECK(!rmfb_shown && fb_of(second)->alive && plane.fb == second && ov->orphan == second);
    surface(0x400001);
    event_count = 0;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    CHECK(!fb_of(second)->alive && !ov->orphan && events[0] == EV_SET_PLANE);
    CHECK(events[1] == EV_RMFB && !rmfb_shown);
    /* The shown one goes, then the plane goes off: removed after the plane lets go. */
    poulsback_xv_overlay_forget(ov, &surface_priv[0]);
    const uint32_t third = ov->orphan;
    CHECK(third && fb_of(third)->alive);
    event_count = 0;
    surface(0x400002);
    refused(BadAlloc, put_pbs1(1920, 1080, 960, 0, 1920, 1080));
    CHECK(!fb_of(third)->alive && events[0] == EV_PLANE_OFF && events[1] == EV_RMFB && !ov->orphan);
    /* A reput with the surface gone: the plane stays off, nothing drawn. */
    CHECK(reput(1920, 1080, 1280, 0, 1920, 1080) == Success && !plane.fb && !tex.calls);
    /* A new layout for one pixmap: a new framebuffer, the old one gone after the plane moved. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    const uint32_t old = plane.fb;
    payload.chroma_offset = SURFACE_PITCH * 1080u;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb != old);
    CHECK(!fb_of(old)->alive && !rmfb_shown && fb_of(plane.fb)->offset[1] == SURFACE_PITCH * 1080u);
    CHECK(put_pbs1(1280, 720, 1280, 0, 1920, 1080) == Success && fb_of(plane.fb)->width == 1280);
    /* Moved while shown: the same framebuffer at the new place. */
    const uint32_t kept = plane.fb;
    const int made = fb_count;
    CHECK(reput(1280, 720, 1300, 10, 1280, 720) == Success && plane.fb == kept && !tex.calls);
    CHECK(plane.dst_x == 20 && plane.dst_y == 10 && fb_count == made);
    /* Stopped (the area covered): the cache stays, but the surface is VA's again once the plane
     * let go (puts meanwhile may be answered without the driver), so a reput neither shows nor
     * reads it; the plane stays off until the next frame. */
    adaptor.StopVideo(&model_scrn, ov, FALSE);
    CHECK(!plane.fb && fb_of(kept)->alive);
    int sets = plane.sets;
    CHECK(reput(1280, 720, 1300, 10, 1280, 720) == Success && !plane.fb && !tex.calls);
    CHECK(plane.sets == sets && !ov->read_back && !ov->stopped);
    CHECK(reput(1280, 720, 1300, 10, 1280, 720) == Success && !plane.fb && plane.sets == sets);
    CHECK(put_pbs1(1280, 720, 1300, 10, 1280, 720) == Success && plane.fb == kept);
    CHECK(fb_count == made);
    /* Moved across both CRTCs: the surface read back once as NV12 from its BO while the plane
     * still shows it, then the plane off. */
    unsigned char *const bo = surface_priv[1].map;
    unsigned char *const before = malloc(SURFACE_SIZE);
    CHECK(before);
    memcpy(before, bo, SURFACE_SIZE);
    scribble = bo;
    scribble_size = SURFACE_SIZE;
    event_count = 0;
    CHECK(reput(1280, 720, 1000, 10, 1280, 720) == Success && !plane.fb && tex.calls == 1);
    scribble = NULL;
    CHECK(bo[0] == 0xee);
    CHECK(events[0] == EV_PLANE_OFF && events[1] == EV_TEXTURED && ov->read_back == 1);
    CHECK(tex.image == FOURCC_NV12 && tex.width == 1280 && tex.height == 720);
    CHECK(!memcmp(tex_nv12 + 1280u * 719u, before + SURFACE_PITCH * 719u, 1280));
    CHECK(!memcmp(tex_nv12 + 1280u * 720u, before + SURFACE_PITCH * 1080u, 1280));
    CHECK(!memcmp(tex_nv12 + 1280u * 720u + 1280u * 359u,
                  before + SURFACE_PITCH * 1080u + SURFACE_PITCH * 359u, 1280));
    free(before);
    CHECK(reput(1280, 720, 1010, 10, 1280, 720) == Success && tex.calls == 1);
    /* The port's end: every surface framebuffer goes, the plane already off. */
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(!plane.fb && !rmfb_shown && !surface_priv[0].overlay_fb && !surface_priv[1].overlay_fb);
    for (int i = 0; i < fb_count; i++)
        CHECK(!fbs[i].alive);
    CHECK(reput(1920, 1080, 1280, 0, 1920, 1080) == Success && !plane.fb && tex.calls == 1);
    /* Then a new frame makes it again. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && surface_priv[0].overlay_fb);
    /* Stopped with the frame kept, then its pixmap goes: the reput has nothing to show or read. */
    adaptor.StopVideo(&model_scrn, ov, FALSE);
    poulsback_xv_overlay_forget(ov, &surface_priv[0]);
    CHECK(!ov->orphan && !surface_priv[0].overlay_fb);
    const int read = (int)ov->read_back;
    sets = plane.sets;
    CHECK(reput(1920, 1080, 1280, 0, 1920, 1080) == Success && !plane.fb && tex.calls == 1);
    CHECK(plane.sets == sets && (int)ov->read_back == read);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* A PBS1 surface in a redirected depth-24 window, or in a child of a redirected top level: on
 * the plane, keyed. A flipped, unredirected window is not counted as keyed. */
static void test_pbs1_keyed(void)
{
    reset(TRUE);
    window.redirectDraw = 1;
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb && keys == 1);
    CHECK(ov->keyed == 1 && ov->pbs1 == 1 && !tex.calls);
    window.redirectDraw = 0;
    frame_window.redirectDraw = 1;
    window.parent = &frame_window;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && ov->keyed == 2);
    frame_window.redirectDraw = 0;
    redirect = TRUE;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && ov->keyed == 2);
    redirect = FALSE;
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* The key: painted once per clip and window. The port moving to another window at the same
 * place paints it there; a frame over the key in place is not seen (the same clip paints
 * nothing), so the sender stops the port before its own frame, after which the next frame paints
 * it again, as after a refusal. */
static void test_pbs1_key(void)
{
    reset(TRUE);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && keys == 1);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && keys == 1);
    CHECK(put_pbs1_in(&window2, 1920, 1080, 1280, 0, 1920, 1080) == Success && keys == 2);
    CHECK(key_draw == &window2.drawable && plane.fb);
    CHECK(put_pbs1_in(&window, 1920, 1080, 1280, 0, 1920, 1080) == Success && keys == 3);
    CHECK(key_draw == &window.drawable);
    /* Another path's frame over the key, same clip: the sender's XvStopVideo comes first. */
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(!plane.fb);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && keys == 4);
    refused(BadAlloc, put_pbs1(1920, 1080, 960, 0, 1920, 1080));
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && keys == 5);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* A VT switch with a surface shown: LeaveVT stops the port for good (plane off, every surface
 * framebuffer gone), EnterVT's reput of all ports shows nothing, and the sender's next frame
 * makes the framebuffer again and paints the key again. */
static void test_pbs1_vt(void)
{
    reset(TRUE);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && keys == 1);
    surface(0x400002);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && fb_count == 2);
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(!plane.fb && !rmfb_shown && !fbs[0].alive && !fbs[1].alive);
    CHECK(!surface_priv[0].overlay_fb && !surface_priv[1].overlay_fb);
    const int sets = plane.sets;
    CHECK(reput(1920, 1080, 1280, 0, 1920, 1080) == Success && !plane.fb && plane.sets == sets);
    CHECK(!tex.calls);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && fb_count == 3 && keys == 2);
    CHECK(plane.fb == surface_priv[1].overlay_fb && fbs[2].alive);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* The key property goes back to its default (off) when the port stops for good (XvStopVideo, the
 * window's end, LeaveVT) and at CloseScreen, after the plane is off, so the plane's next KMS
 * client is not keyed to X's colour; a stop with the frame kept leaves it, and the next frame
 * turns it on again. */
static void test_key_off(void)
{
    reset(TRUE);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    CHECK(plane.colorkey == (KEY_ON | KEY_DEFAULT));
    adaptor.StopVideo(&model_scrn, ov, FALSE);
    CHECK(!plane.fb && plane.colorkey == (KEY_ON | KEY_DEFAULT));
    event_count = 0;
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(!plane.colorkey && events[0] == EV_KEY_OFF);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    CHECK(plane.colorkey == (KEY_ON | KEY_DEFAULT));
    event_count = 0;
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(events[0] == EV_PLANE_OFF && events[1] == EV_KEY_OFF && !plane.colorkey);
    /* Stopped twice: the property is written once. */
    event_count = 0;
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(!event_count);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.colorkey);
    event_count = 0;
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(events[0] == EV_PLANE_OFF && events[1] == EV_KEY_OFF && !plane.colorkey);
}

/* CloseScreen puts the colour controls a client changed back to the values the plane had at the
 * screen's start (the kernel's defaults), so the plane's next client starts clean; an unchanged
 * one is not written. */
static void test_controls_restored(void)
{
    reset(TRUE);
    plane.brightness = plane.saturation = 7; /* what the mock keeps until written */
    CHECK(adaptor.SetPortAttribute(&model_scrn, generation_base + 3, -5, ov) == Success);
    CHECK(adaptor.SetPortAttribute(&model_scrn, generation_base + 5, 2000, ov) == Success);
    CHECK(plane.brightness == (uint64_t)(int64_t)-5 && plane.saturation == 1023);
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(!plane.brightness && plane.saturation == 128 && !plane.contrast_sets);
    /* The next screen finds the defaults again. */
    reset(TRUE);
    INT32 value = 1;
    CHECK(adaptor.GetPortAttribute(&model_scrn, generation_base + 3, &value, ov) == Success);
    CHECK(!value);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* The screen again on a plane with ENCODINGS (0: no COLOR_ENCODING, 1: BT.601 only, 2: both) at
 * VALUE, as another client left it. */
static void reopen(int encodings, uint64_t value)
{
    poulsback_xv_overlay_close(&model_pb, ov);
    plane.encodings = encodings;
    plane.encoding = value;
    plane.encoding_sets = 0;
    ov = poulsback_xv_overlay_init(&model_screen, &model_pb, &adaptor);
    CHECK(ov);
}

/* COLOR_ENCODING follows the frame: BT.709 for a PBS1 frame with the flag, before the plane
 * shows it; BT.601 for one without, and for Xv images by default; written only when it changes;
 * back to BT.601 when the port stops for good and at CloseScreen, after the plane is off. */
static void test_encoding(void)
{
    reset(TRUE);
    surface(0x400001);
    payload.flags = POULSBACK_PBS1_BT709;
    event_count = 0;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding == ENC_BT709);
    CHECK(events[0] == EV_BT709 && events[1] == EV_SET_PLANE && plane.encoding_sets == 1);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding_sets == 1);
    CHECK(reput(1920, 1080, 1300, 0, 1900, 1080) == Success && plane.fb);
    CHECK(plane.encoding == ENC_BT709 && plane.encoding_sets == 1 && !ov->bt709_on_bt601);
    payload.flags = 0;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding == ENC_BT601);
    CHECK(plane.encoding_sets == 2);
    payload.flags = POULSBACK_PBS1_BT709;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding_sets == 3);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    CHECK(plane.encoding == ENC_BT601 && plane.encoding_sets == 4);
    /* A ring frame's reput after a BT.709 surface stays BT.601. */
    CHECK(reput(720, 480, 120, 100, 720, 480) == Success && plane.encoding_sets == 4);
    /* Stopped with the frame kept: unchanged; for good: BT.601 after the plane is off. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding == ENC_BT709);
    adaptor.StopVideo(&model_scrn, ov, FALSE);
    CHECK(plane.encoding == ENC_BT709);
    event_count = 0;
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(plane.encoding == ENC_BT601 && event_count >= 2);
    CHECK(events[0] == EV_KEY_OFF && events[1] == EV_BT601);
    const int sets = plane.encoding_sets;
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(plane.encoding_sets == sets);
    /* CloseScreen too, after the plane is off. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding == ENC_BT709);
    event_count = 0;
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(events[0] == EV_PLANE_OFF && events[2] == EV_BT601 && plane.encoding == ENC_BT601);
    CHECK(strstr(logged, ", 0 BT.709 shown as BT.601") != NULL);
    ov = poulsback_xv_overlay_init(&model_screen, &model_pb, &adaptor);
    /* BT.709 left by another client: the first BT.601 frame writes it back. */
    reopen(2, ENC_BT709);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    CHECK(plane.encoding == ENC_BT601 && plane.encoding_sets == 1);
    /* A plane without BT.709 (the probe removed it) or without the property: the picture stays
     * BT.601, nothing written, the frame counted. */
    reopen(1, ENC_BT601);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb);
    CHECK(!plane.encoding_sets && ov->bt709_on_bt601 == 1);
    payload.flags = 0;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && ov->bt709_on_bt601 == 1);
    reopen(0, 0);
    payload.flags = POULSBACK_PBS1_BT709;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb);
    CHECK(ov->bt709_on_bt601 == 1);
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(strstr(logged, ", 1 BT.709 shown as BT.601") != NULL && !plane.encoding_sets);
}

/* COLOR_RANGE: full range left by another client (at the screen's start, or by a master that ran
 * while X was away, also with its framebuffer on the plane) is written back to limited before the
 * next frame's key, and the plane shows the frame; a limited plane is not written; a plane
 * without the property shows as before. */
static void test_range(void)
{
    reset(TRUE);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    CHECK(!plane.range_sets);
    poulsback_xv_overlay_close(&model_pb, ov);
    plane.range = RANGE_FULL;
    ov = poulsback_xv_overlay_init(&model_screen, &model_pb, &adaptor);
    CHECK(ov);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    CHECK(plane.range == RANGE_LIMITED && plane.range_sets == 1 && !ov->refused);
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(!plane.fb);
    plane.range = RANGE_FULL;
    poulsback_xv_overlay_enter_vt(ov);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    CHECK(plane.range == RANGE_LIMITED && plane.range_sets == 2 && !ov->refused);
    /* Another master's framebuffer and CRTC left in full range (taken while it showed nothing):
     * the range is written before the key, and the frame shows. */
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    plane.fb = 999;
    plane.crtc = CRTC0_ID;
    plane.range = RANGE_FULL;
    poulsback_xv_overlay_enter_vt(ov);
    const int sets = plane.sets;
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    CHECK(plane.fb != 999 && plane.sets == sets + 1 && plane.range == RANGE_LIMITED &&
          plane.range_sets == 3 && !ov->refused);
    poulsback_xv_overlay_close(&model_pb, ov);
    plane.has_range = FALSE;
    plane.range = RANGE_LIMITED;
    plane.range_sets = 0;
    ov = poulsback_xv_overlay_init(&model_screen, &model_pb, &adaptor);
    CHECK(ov && put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    CHECK(!plane.range_sets);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* An attribute through the adaptor: set, and read back. */
static int set_attr(unsigned index, INT32 value)
{
    return adaptor.SetPortAttribute(&model_scrn, generation_base + index, value, ov);
}
static INT32 get_attr(unsigned index)
{
    INT32 value = 12345;
    CHECK(adaptor.GetPortAttribute(&model_scrn, generation_base + index, &value, ov) == Success);
    return value;
}
/* A player's attributes: no autopaint, its own key, pinned to CRTC 1, brightness -5. */
static void player_attributes(void)
{
    CHECK(set_attr(1, 0) == Success && set_attr(0, 0x123456) == Success);
    CHECK(set_attr(2, 1) == Success && set_attr(3, -5) == Success);
    CHECK(plane.brightness == (uint64_t)(int64_t)-5);
}
/* XV_AUTOPAINT_COLORKEY off does not stop PBS1's key (the DDX paints it). A stop for good turns
 * autopaint back on, so the next player's ring images get a key; the key colour, XV_PIPE and the
 * colour controls stay, since any client may stop the port during another's playback (VA does
 * on each frame it draws itself). */
static void test_attributes(void)
{
    reset(TRUE);
    /* Autopaint off: a ring image paints no key, a PBS1 frame its own, in the client's colour. */
    player_attributes();
    painted_key = 0x123456;
    CHECK(put(FOURCC_I420, 720, 480, 1400, 100, 720, 480) == Success && plane.fb && !keys);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && keys == 1);
    CHECK(plane.colorkey == (KEY_ON | 0x123456));
    /* Moved: the server's reput paints the key in the new clip too. */
    CHECK(reput(1920, 1080, 1290, 0, 1910, 1080) == Success && plane.fb && keys == 2);
    /* Another client's XvStopVideo (VA's before a frame it draws): only autopaint goes back. */
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(get_attr(1) == 1 && get_attr(0) == 0x123456 && get_attr(2) == 1 && get_attr(3) == -5);
    CHECK(plane.brightness == (uint64_t)(int64_t)-5);
    CHECK(put(FOURCC_I420, 720, 480, 1400, 100, 720, 480) == Success && keys == 3);
    /* A stop with the frame kept changes nothing. */
    CHECK(set_attr(1, 0) == Success);
    adaptor.StopVideo(&model_scrn, ov, FALSE);
    CHECK(!get_attr(1));
    painted_key = KEY_DEFAULT;
    CHECK(set_attr(0, (INT32)KEY_DEFAULT) == Success && set_attr(2, -1) == Success);
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* A stop leaves the key in the window: nothing is painted over what the player may have drawn. So the
 * default key is black to the eye, but no grey, black included, which other pixels often are. */
static void test_default_key(void)
{
    reset(TRUE);
    const uint32_t key = (uint32_t)get_attr(0), r = key >> 16 & 255, g = key >> 8 & 255,
                   b = key & 255;
    CHECK(r <= 16 && g <= 16 && b <= 16 && !(r == g && g == b));
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb && keys == 1);
    CHECK(plane.colorkey == (KEY_ON | key));
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(!plane.fb && keys == 1);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* XV_ITURBT_709: Xv images follow it on the plane, in a reput, and drawn textured (at once or read
 * back); a PBS1 frame follows its own flag. It stays over a stop for good, as the VT switch makes
 * one during a film, and starts at 0 with the screen. */
static void test_image_encoding(void)
{
    reset(TRUE);
    CHECK(adaptor.pAttributes[6].min_value == 0 && adaptor.pAttributes[6].max_value == 1);
    CHECK(get_attr(6) == 0 && set_attr(6, 1) == Success && get_attr(6) == 1);
    CHECK(plane.encoding == ENC_BT601); /* nothing is shown yet */
    event_count = 0;
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    CHECK(plane.encoding == ENC_BT709 && events[0] == EV_BT709 && !ov->bt709_on_bt601);
    CHECK(reput(720, 480, 120, 100, 720, 480) == Success && plane.encoding == ENC_BT709);
    /* The next frame's matrix does not change the one shown. */
    CHECK(set_attr(6, 0) == Success);
    CHECK(reput(720, 480, 100, 100, 720, 480) == Success && plane.encoding == ENC_BT709);
    /* Across both CRTCs: read back and drawn as it was shown. */
    CHECK(reput(720, 480, 1000, 100, 720, 480) == Success && !plane.fb);
    CHECK(tex.calls == 1 && tex.bt709);
    CHECK(put(FOURCC_I420, 720, 480, 1000, 100, 720, 480) == Success);
    CHECK(tex.calls == 2 && !tex.bt709);
    CHECK(set_attr(6, 7) == Success && get_attr(6) == 1);
    CHECK(put(FOURCC_YUY2, 720, 480, 1000, 100, 720, 480) == Success);
    CHECK(tex.calls == 3 && tex.bt709);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding == ENC_BT601);
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    CHECK(plane.encoding == ENC_BT601 && get_attr(6) == 1);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    CHECK(plane.encoding == ENC_BT709);
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    /* A plane without BT.709: shown as BT.601 and counted; a new screen starts at 0. */
    reopen(1, ENC_BT601);
    CHECK(get_attr(6) == 0 && set_attr(6, 1) == Success);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    CHECK(!plane.encoding_sets && ov->bt709_on_bt601 == 1);
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* A colour control set off the VT, or refused by a held overlay, is kept and answered Success:
 * written at once on the VT, at EnterVT otherwise. */
static void test_control_off_vt(void)
{
    reset(TRUE);
    model_scrn.vtSema = FALSE;
    CHECK(set_attr(3, 9) == Success && get_attr(3) == 9 && !plane.brightness);
    model_scrn.vtSema = TRUE;
    poulsback_xv_overlay_enter_vt(ov);
    CHECK(plane.brightness == 9);
    plane.refuse_props = EIO;
    CHECK(set_attr(3, 10) == Success && get_attr(3) == 10 && plane.brightness == 9);
    plane.refuse_props = 0;
    poulsback_xv_overlay_enter_vt(ov);
    CHECK(plane.brightness == 10);
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(!plane.brightness);
}

/* Away from the VT, another master's close reset the plane's properties to the kernel's
 * defaults: EnterVT writes the colour controls back at once, and the next frame the key and the
 * encoding, which the cache would otherwise skip as unchanged. */
static void test_enter_vt(void)
{
    reset(TRUE);
    CHECK(set_attr(3, -5) == Success && set_attr(5, 2000) == Success);
    surface(0x400001);
    payload.flags = POULSBACK_PBS1_BT709;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding == ENC_BT709);
    CHECK(plane.colorkey == (KEY_ON | KEY_DEFAULT));
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    /* The other master leaves: its close puts the kernel's defaults back (no key, BT.601). The
     * DDX's caches still say key on and BT.709. */
    plane.brightness = 0;
    plane.saturation = 128;
    plane.encoding = ENC_BT601;
    plane.contrast_sets = 0;
    CHECK(!plane.colorkey);             /* the stop for good turned it off */
    ov->key_set = KEY_ON | KEY_DEFAULT; /* as if the stop had not run */
    ov->encoding = ENC_BT709;
    poulsback_xv_overlay_enter_vt(ov);
    poulsback_xv_overlay_enter_vt(NULL);
    CHECK(plane.brightness == (uint64_t)(int64_t)-5 && plane.saturation == 1023);
    CHECK(plane.contrast_sets == 1 && plane.contrast == 64);
    CHECK(get_attr(3) == -5);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb);
    CHECK(plane.colorkey == (KEY_ON | KEY_DEFAULT) && plane.encoding == ENC_BT709);
    /* Then written only on a change again. */
    const int sets = plane.encoding_sets;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding_sets == sets);
    payload.flags = 0;
    adaptor.StopVideo(&model_scrn, ov, TRUE);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* A client's PBS1 layout the kernel would refuse is answered never before AddFB2, with no log
 * line; a refusal of the kernel itself is logged once, and every one counted at exit. */
static void test_pbs1_layout(void)
{
    reset(TRUE);
    surface(0x400001);
    payload.pitch = 100;
    for (int i = 0; i < 3; i++)
        refused(BadMatch, put_pbs1(64, 64, 1280, 0, 64, 64));
    payload.pitch = 1856; /* under the width */
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    surface(0x400001);
    payload.chroma_offset = SURFACE_PITCH * 1080u - 64u; /* over the luma */
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    surface(0x400001);
    payload.chroma_offset = SURFACE_CHROMA + 32u; /* not on 64 bytes */
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    payload.chroma_offset = SURFACE_SIZE - SURFACE_PITCH * 542u; /* the chroma past the BO */
    refused(BadMatch, put_pbs1(1920, 1086, 1280, 0, 1920, 1080));
    CHECK(!fb_calls && !warnings && ov->never == 7);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1088, 1280, 0, 1920, 1080) == Success && fb_calls == 1);
    /* The kernel refuses anyway: one warning, however often. */
    fb_refuse = EINVAL;
    surface(0x400002);
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    refused(BadMatch, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    surface(0x400001);
    payload.pitch = 4096;
    payload.chroma_offset = 4096u * 544u;
    refused(BadMatch, put_pbs1(1920, 544, 1280, 0, 1920, 1080));
    fb_refuse = 0;
    CHECK(fb_calls == 4 && warnings == 1);
    poulsback_xv_overlay_close(&model_pb, ov);
    CHECK(strstr(logged, "PBS1 0 not now and 10 never (3 framebuffers refused)") != NULL);
}

/* The kernel hides the plane on its own: a mode set the overlay no longer admits turns it off and
 * drops the image, which releases a surface to VA. */
static void kernel_hides(void)
{
    plane.fb = plane.crtc = 0;
}

/* The mode set's reput (xf86XVModeSet) after the kernel hid a PBS1 surface: neither shown again
 * nor read back, wherever the window is; the next frame shows and keys again. A ring frame is the
 * DDX's own and shows again. */
static void test_hidden_reput(void)
{
    reset(TRUE);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && keys == 1);
    kernel_hides();
    int sets = plane.sets;
    CHECK(reput(1920, 1080, 1280, 0, 1920, 1080) == Success && !plane.fb && plane.sets == sets);
    CHECK(!tex.calls && !ov->read_back && !ov->on);
    CHECK(reput(1920, 1080, 1000, 0, 1920, 1080) == Success && !tex.calls && !ov->read_back);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb && keys == 2);
    /* Hidden, then a reput that no longer fits: still not read back. */
    kernel_hides();
    CHECK(reput(1920, 1080, 1000, 0, 1920, 1080) == Success && !tex.calls && !ov->read_back);
    /* The plane shows another framebuffer (another master's, after EnterVT): not ours to move. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    plane.fb = 999;
    sets = plane.sets;
    CHECK(reput(1920, 1080, 1300, 0, 1900, 1080) == Success && plane.sets == sets && !ov->on);
    plane.fb = 0;
    /* Still shown: the reput moves it as before. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    sets = plane.sets;
    CHECK(reput(1920, 1080, 1300, 0, 1900, 1080) == Success && plane.sets == sets + 1);
    CHECK(plane.dst_x == 20);
    /* A ring frame shows again after the kernel hid it. */
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    kernel_hides();
    CHECK(reput(720, 480, 120, 100, 720, 480) == Success && plane.fb && plane.dst_x == 120);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* A retained BT.709 PBS1 frame that ReputImage reads back for the textured port keeps BT.709 (the
 * plane showed it so); a BT.601 surface stays BT.601, and so do the ring's Xv frames while
 * XV_ITURBT_709 is 0. */
static void test_reput_pbs1_preserves_matrix(void)
{
    reset(TRUE);
    surface(0x400001);
    payload.flags = POULSBACK_PBS1_BT709;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding == ENC_BT709);
    /* Across both CRTCs: read back, drawn textured as BT.709. */
    CHECK(reput(1920, 1080, 960, 0, 1920, 1080) == Success && !plane.fb);
    CHECK(tex.calls == 1 && tex.image == FOURCC_NV12 && tex.bt709 && ov->read_back == 1);
    payload.flags = 0;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.encoding == ENC_BT601);
    CHECK(reput(1920, 1080, 960, 0, 1920, 1080) == Success && tex.calls == 2 && !tex.bt709);
    /* A BT.709 surface, then a ring frame: its read-back is BT.601. */
    payload.flags = POULSBACK_PBS1_BT709;
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    CHECK(put(FOURCC_NV12, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    CHECK(reput(720, 480, 960, 100, 720, 480) == Success && tex.calls == 3 && !tex.bt709);
    /* An Xv frame that never fits is BT.601 by default. */
    CHECK(put(FOURCC_NV12, 720, 480, 960, 100, 720, 480) == Success && tex.calls == 4);
    CHECK(!tex.bt709);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* No keyed show without the key on the plane: a refused COLORKEY write or a plane without the
 * property sends the frame to the standard fallback (textured, or VA's own path for PBS1) with no
 * SetPlane and no key painted; with a working property an unchanged key is not written again. */
static void test_xv_requires_color_key_before_show(void)
{
    reset(TRUE);
    plane.refuse_props = EIO;
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    CHECK(!plane.sets && !plane.fb && !keys && tex.calls == 1 && ov->refused == 1);
    surface(0x400001);
    tex.calls = 0;
    refused(BadAlloc, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    CHECK(!plane.sets && !keys);
    int sets = plane.sets;
    CHECK(reput(720, 480, 120, 100, 720, 480) == Success && plane.sets == sets && !keys);
    /* The write works again: the next frame shows and keys. */
    plane.refuse_props = 0;
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb && keys == 1);
    const int key_writes = plane.colorkey_sets;
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.fb);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb);
    CHECK(plane.colorkey_sets == key_writes);
    /* A new key the plane refuses: the shown frame goes off, the next one is textured. */
    CHECK(set_attr(0, 0x102030) == Success);
    plane.refuse_props = EACCES;
    tex.calls = 0;
    const int painted = keys;
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && !plane.fb);
    CHECK(tex.calls == 1 && keys == painted);
    plane.refuse_props = 0;
    poulsback_xv_overlay_close(&model_pb, ov);
    /* A plane without COLORKEY: never keyed. */
    reset(TRUE);
    poulsback_xv_overlay_close(&model_pb, ov);
    plane.no_colorkey = TRUE;
    ov = poulsback_xv_overlay_init(&model_screen, &model_pb, &adaptor);
    CHECK(ov && !ov->colorkey_prop);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    CHECK(!plane.sets && !keys && tex.calls == 1);
    surface(0x400001);
    tex.calls = 0;
    refused(BadAlloc, put_pbs1(1920, 1080, 1280, 0, 1920, 1080));
    CHECK(!plane.sets && !keys);
    poulsback_xv_overlay_close(&model_pb, ov);
    plane.no_colorkey = FALSE;
}

/* PutImage of a WIDTH x HEIGHT FOURCC frame, whole, to W x H at X,Y, clipped to CLIP. */
static int put_clipped(int fourcc, short width, short height, int x, int y, int w, int h,
                       RegionRec clip)
{
    return adaptor.PutImage(&model_scrn, 0, 0, (short)x, (short)y, width, height, (short)w,
                            (short)h, fourcc, frame, width, height, FALSE, &clip, ov,
                            &window.drawable);
}

/* The plane's rectangle in screen coordinates lies inside BOX. */
static Bool plane_inside(int crtc_x, BoxRec box)
{
    return crtc_x + plane.dst_x >= box.x1 && plane.dst_y >= box.y1 &&
           crtc_x + plane.dst_x + (int)plane.dst_w <= box.x2 &&
           plane.dst_y + (int)plane.dst_h <= box.y2;
}

/* A smaller clip leaves the earlier key outside it unpainted: the plane is cut to the new clip's
 * extents (the source in proportion), so no enabled plane rectangle covers pixels the clip left
 * out; a cut the plane cannot take is drawn textured. The whole clip keeps the whole destination,
 * the same as before. */
static void test_smaller_clip_never_exposes_old_key(void)
{
    reset(TRUE);
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    CHECK(plane.dst_x == 100 && plane.dst_w == 720 && plane.src_w == 720u << 16 && keys == 1);
    RegionRec small = clip_of(200, 150, 300, 200);
    CHECK(put_clipped(FOURCC_I420, 720, 480, 100, 100, 720, 480, small) == Success && plane.fb);
    CHECK(plane_inside(0, small.extents) && plane.dst_x == 200 && plane.dst_y == 150);
    CHECK(plane.dst_w == 300 && plane.dst_h == 200);
    CHECK(plane.src_x == 100u << 16 && plane.src_y == 50u << 16 && plane.src_w == 300u << 16);
    CHECK(plane.src_h == 200u << 16 && keys == 2 && key_clip.extents.x1 == 200 && !tex.calls);
    /* A clip at odd edges: the cut plane's edges stay even on the CRTC, inside the clip. */
    RegionRec odd = clip_of(201, 151, 301, 201);
    CHECK(put_clipped(FOURCC_I420, 720, 480, 100, 100, 720, 480, odd) == Success && plane.fb);
    CHECK(plane_inside(0, odd.extents) && plane.dst_x == 202 && plane.dst_y == 152);
    CHECK(plane.dst_w == 300 && plane.dst_h == 200 && !tex.calls);
    /* Scaled 2x: the source cut by half the destination's cut. */
    CHECK(put_clipped(FOURCC_I420, 360, 240, 100, 100, 720, 480, small) == Success);
    CHECK(plane_inside(0, small.extents) && plane.src_x == 50u << 16 && plane.src_w == 150u << 16);
    /* On CRTC 1: the destination in that CRTC's coordinates. */
    RegionRec right = clip_of(1500, 100, 400, 300);
    CHECK(put_clipped(FOURCC_I420, 720, 480, 1400, 100, 720, 480, right) == Success);
    CHECK(plane.crtc == CRTC1_ID && plane_inside(1280, right.extents) && plane.dst_x == 220);
    CHECK(plane.src_x == 100u << 16 && plane.dst_w == 400);
    /* ReputImage with the smaller clip: cut the same way. */
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success && plane.dst_w == 720);
    RegionRec rclip = small;
    CHECK(adaptor.ReputImage(&model_scrn, 0, 0, 100, 100, 720, 480, 720, 480, &rclip, ov,
                             &window.drawable) == Success);
    CHECK(plane.fb && plane_inside(0, small.extents) && plane.dst_w == 300);
    /* A cut under the plane's minimum: textured, the plane off, no key. */
    const int painted = keys;
    CHECK(put_clipped(FOURCC_I420, 720, 480, 100, 100, 720, 480, clip_of(200, 150, 1, 1)) ==
          Success);
    CHECK(!plane.fb && tex.calls == 1 && keys == painted);
    /* PBS1 in a smaller clip: the surface's plane is cut too. */
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.dst_w == 1920);
    RegionRec pclip = clip_of(1380, 0, 960, 540);
    CHECK(adaptor.PutImage(&model_scrn, 0, 0, 1280, 0, 1920, 1080, 1920, 1080,
                           (int)POULSBACK_PBS1_FOURCC, (unsigned char *)&payload, 1920, 1080, FALSE,
                           &pclip, ov, &window.drawable) == Success);
    CHECK(plane.fb && plane_inside(1280, pclip.extents) && plane.dst_x == 100);
    CHECK(plane.dst_w == 960 && plane.src_x == 100u << 16);
    poulsback_xv_overlay_close(&model_pb, ov);
}

/* A mode set or DPMS off hides the plane in the kernel, which keeps the framebuffer attached (its
 * ID still reads back) but drops the image, releasing the surface to VA: after the display change
 * the retained PBS1 frame is neither shown again nor read back, wherever the window is, and the
 * plane goes off; the next frame shows and keys again. A live surface without a display change is
 * still moved, and a ring frame (the DDX's own) still shows after one. */
static void test_pbs1_reput_after_hidden_attachment(void)
{
    reset(TRUE);
    surface(0x400001);
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb && keys == 1);
    const uint32_t fb = plane.fb;
    poulsback_xv_overlay_display_change(ov);
    CHECK(plane.fb == fb); /* attached, as GETPLANE reports a hidden plane's framebuffer */
    int sets = plane.sets;
    CHECK(reput(1920, 1080, 1300, 0, 1900, 1080) == Success && plane.sets == sets && !plane.fb);
    CHECK(!tex.calls && !ov->read_back && !ov->on);
    /* Hidden, then a reput that no longer fits: not read back from the released surface. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb && keys == 2);
    poulsback_xv_overlay_display_change(ov);
    scribble = surface_priv[0].map;
    scribble_size = SURFACE_SIZE;
    CHECK(reput(1920, 1080, 960, 0, 1920, 1080) == Success && !tex.calls && !ov->read_back);
    scribble = NULL;
    /* Stopped with the frame kept, then the display change: still not shown again. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success && plane.fb);
    adaptor.StopVideo(&model_scrn, ov, FALSE);
    poulsback_xv_overlay_display_change(ov);
    CHECK(reput(1920, 1080, 1280, 0, 1920, 1080) == Success && !plane.fb && !tex.calls);
    /* No display change: the live surface moves as before. */
    CHECK(put_pbs1(1920, 1080, 1280, 0, 1920, 1080) == Success);
    sets = plane.sets;
    CHECK(reput(1920, 1080, 1300, 0, 1900, 1080) == Success && plane.sets == sets + 1);
    /* A ring frame reputs after a display change. */
    CHECK(put(FOURCC_I420, 720, 480, 100, 100, 720, 480) == Success);
    poulsback_xv_overlay_display_change(ov);
    poulsback_xv_overlay_display_change(NULL);
    CHECK(reput(720, 480, 120, 100, 720, 480) == Success && plane.fb && plane.dst_x == 120);
    poulsback_xv_overlay_close(&model_pb, ov);
}

int main(void)
{
    for (unsigned i = 0; i < 5; i++)
        CHECK(images[i].id == (int)fourcc_ids[i]);
    test_ring();
    test_odd_window();
    test_placement();
    test_downscale();
    test_reput();
    test_panel_off();
    test_stop_reput();
    test_broken();
    test_pipe();
    test_regeneration();
    test_keyed();
    test_pbs1();
    test_pbs1_refusals();
    test_pbs1_cache();
    test_pbs1_keyed();
    test_pbs1_key();
    test_pbs1_vt();
    test_key_off();
    test_controls_restored();
    test_encoding();
    test_range();
    test_attributes();
    test_default_key();
    test_image_encoding();
    test_enter_vt();
    test_control_off_vt();
    test_pbs1_layout();
    test_hidden_reput();
    test_reput_pbs1_preserves_matrix();
    test_xv_requires_color_key_before_show();
    test_smaller_clip_never_exposes_old_key();
    test_pbs1_reput_after_hidden_attachment();
    for (int i = 0; i < 3; i++)
        free(surface_priv[i].map);
    printf("PASS: DDX Xv overlay ring, placement, ReputImage, latch, XV_PIPE, attributes, key "
           "pass-through and PBS1 surfaces (%lu checks)\n",
           checks);
    return 0;
}
