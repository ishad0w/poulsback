// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The Xv overlay adaptor: frames shown by the kernel's overlay plane
 * (docs/internals/kernel/overlay.md#overlay-plane; when, and the PBS1 image:
 * docs/internals/mesa/x-rendering.md#overlay-adaptor). There is no XV_HUE: neither EMGD nor
 * psb_video programs a hue.
 *
 * The plane sits behind the primary and shows where the window holds the colour key. SetPlane waits
 * for the plane's previous load, so of a ring of three buffers the next one is no longer fetched. A
 * frame the plane has no place for goes to the textured adaptor before it is copied, one the kernel
 * refuses after; a PBS1 frame is answered with the error that sends VA to its own path. */
#include "poulsback_xv_overlay.h"
#include "poulsback_overlay_layout.h"
#include "../../include/poulsback/poulsback_pbs1.h"
#include "../../include/uapi/poulsback/poulsback_bo_uapi.h"
#include "exa.h"
#include "fourcc.h"
#include "regionstr.h"
#include "windowstr.h"
#include "xf86Crtc.h"
#include <X11/extensions/Xv.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define RING 3
/* COLORKEY: bit 24 enables the key, bits 23..0 are the primary pixel it matches. */
#define KEY_ON (1u << 24)
/* It looks black when the plane goes off and the key stays in the window until somebody draws there;
 * no grey and no pure blue, which dark pictures are full of. */
#define KEY_DEFAULT 0x00100010u

struct ring_buffer {
    uint32_t handle, fb;
    unsigned char *map;
    size_t size;
};

struct poulsback_xv_overlay {
    ScrnInfoPtr scrn;
    int fd;
    uint32_t plane, possible_crtcs, colorkey_prop, downscale;
    /* The ring's frame geometry (count 0: none) and the next buffer to fill. */
    enum poulsback_overlay_image image;
    unsigned width, height, count, next;
    struct ring_buffer ring[RING];
    struct poulsback_overlay_frame frame;
    /* key_set is what the plane has: KEY_ON | key. */
    uint32_t key;
    uint64_t key_set;
    /* COLOR_ENCODING (0: none), its two values and the one the plane has. bt709 is the BT.601 value
     * when the plane offers no BT.709. */
    uint32_t encoding_prop;
    uint64_t bt601, bt709, encoding;
    /* COLOR_RANGE (0: none), its limited-range value and the one the plane has. The kernel refuses
     * a YUV frame shown in full range. */
    uint32_t range_prop;
    uint64_t limited, range;
    /* image_bt709: XV_ITURBT_709, what Xv images were made for; last_bt709: the frame kept. */
    Bool has_bt709, image_bt709, last_bt709;
    Bool autopaint;
    int pin;
    /* stopped: the server stopped the port because the video area is covered; ReputImage shows the
     * kept frame again. */
    Bool on, stopped;
    RegionRec clip;
    DrawablePtr key_draw; /* the window the key was painted in: compared, never followed */
    /* The plane's screen rectangle now, and when the key was painted. Its even edges (HW-OVL-003)
     * may leave a strip of the clip outside it. */
    BoxRec placed, key_box;
    /* The last frame, for ReputImage. */
    enum { LAST_NONE, LAST_RING, LAST_SURFACE } last;
    struct poulsback_pixmap *surface;
    /* The pixmaps with an NV12 framebuffer, and the framebuffer on the plane (0: off). orphan: one
     * whose pixmap went while the plane showed it. Removing it then would turn the plane off and
     * leave the key showing. */
    struct xorg_list surfaces;
    uint32_t plane_fb, orphan;
    /* The kernel will refuse the plane until a reboot: textured from now on. */
    Bool broken;
    /* Counters for the exit log. keyed: shown in a redirected window; fallback: not shown, by
     * reason; refused: by SetPlane or the key; read_back: drawn textured by ReputImage. */
    unsigned long shown, pbs1, keyed, fallback[POULSBACK_OVERLAY_SCALE + 2], refused, not_now,
        never, read_back, bt709_on_bt601, fb_refused;
};

_Static_assert(POULSBACK_PBS1_SHOWN == Success && POULSBACK_PBS1_BAD_RECT == BadValue &&
                   POULSBACK_PBS1_NEVER == BadMatch && POULSBACK_PBS1_GRABBED == BadAccess &&
                   POULSBACK_PBS1_NOT_NOW == BadAlloc,
               "PBS1's answers are X's error codes");

static Atom xv_colorkey, xv_autopaint, xv_pipe, xv_iturbt_709;

/* The value the plane had when the screen opened is the kernel's default, since every screen puts
 * it back at its close. */
struct control {
    char *xv; /* XF86AttributeRec's name is char * in the server's xf86xv.h */
    const char *property;
    Atom atom;
    uint32_t id;
    INT32 min, max, value, initial;
};
static struct control controls[] = {
    {"XV_BRIGHTNESS", "BRIGHTNESS", 0, 0, 0, 0, 0, 0},
    {"XV_CONTRAST", "CONTRAST", 0, 0, 0, 0, 0, 0},
    {"XV_SATURATION", "SATURATION", 0, 0, 0, 0, 0, 0},
};
#define CONTROLS (sizeof(controls) / sizeof(controls[0]))

static void ring_free(struct poulsback_xv_overlay *ov)
{
    if (ov->last == LAST_RING)
        ov->last = LAST_NONE;
    for (unsigned i = 0; i < ov->count; i++) {
        struct ring_buffer *b = &ov->ring[i];
        struct drm_gem_close close_bo = {.handle = b->handle};
        if (b->fb)
            drmModeRmFB(ov->fd, b->fb);
        if (b->map)
            munmap(b->map, b->size);
        if (b->handle)
            drmIoctl(ov->fd, DRM_IOCTL_GEM_CLOSE, &close_bo);
    }
    memset(ov->ring, 0, sizeof(ov->ring));
    ov->count = ov->next = 0;
}

static void plane_off(struct poulsback_xv_overlay *ov)
{
    if (ov->on)
        drmModeSetPlane(ov->fd, ov->plane, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    ov->on = FALSE;
    ov->plane_fb = 0;
    RegionEmpty(&ov->clip);
    if (ov->orphan)
        drmModeRmFB(ov->fd, ov->orphan);
    ov->orphan = 0;
}

/* A mode set can hide the plane and drop its image, which releases a surface to VA, without the DDX
 * hearing of it. */
static Bool plane_shows(struct poulsback_xv_overlay *ov, uint32_t fb)
{
    drmModePlanePtr plane = drmModeGetPlane(ov->fd, ov->plane);
    const Bool shows = plane && plane->fb_id == fb;
    drmModeFreePlane(plane);
    return shows;
}

/* Removes a framebuffer no pixmap holds any more, or keeps it while the plane shows it. */
static void drop_fb(struct poulsback_xv_overlay *ov, uint32_t fb)
{
    if (ov->on && fb == ov->plane_fb)
        ov->orphan = fb;
    else
        drmModeRmFB(ov->fd, fb);
}

static void unlist(struct poulsback_xv_overlay *ov, struct poulsback_pixmap *priv)
{
    if (ov->last == LAST_SURFACE && ov->surface == priv)
        ov->last = LAST_NONE;
    drop_fb(ov, priv->overlay_fb);
    priv->overlay_fb = 0;
    xorg_list_del(&priv->overlay);
}

/* With the plane off. */
static void surfaces_free(struct poulsback_xv_overlay *ov)
{
    struct poulsback_pixmap *priv, *next;
    xorg_list_for_each_entry_safe(priv, next, &ov->surfaces, overlay) unlist(ov, priv);
}

static Bool ring_for(struct poulsback_xv_overlay *ov, enum poulsback_overlay_image image,
                     unsigned width, unsigned height)
{
    if (ov->count && ov->image == image && ov->width == width && ov->height == height)
        return TRUE;
    /* The plane lets go of the ring's framebuffer before that goes. */
    plane_off(ov);
    ring_free(ov);
    poulsback_overlay_frame(image, width, height, &ov->frame);
    for (unsigned i = 0; i < RING; i++) {
        struct ring_buffer *b = &ov->ring[i];
        struct poulsback_bo_create create = {.abi = POULSBACK_BO_ABI,
                                             .flags = POULSBACK_BO_CPU_WC,
                                             .bo_class = POULSBACK_BO_CLASS_GENERAL,
                                             .size = ov->frame.size};
        uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0};
        ov->count = i + 1;
        if (drmIoctl(ov->fd, DRM_IOCTL_PB_BO_CREATE, &create))
            goto fail;
        b->handle = create.handle;
        b->size = (size_t)create.size;
        b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, ov->fd,
                      (off_t)create.mmap_offset);
        if (b->map == MAP_FAILED) {
            b->map = NULL;
            goto fail;
        }
        for (unsigned k = 0; k < ov->frame.planes; k++) {
            handles[k] = b->handle;
            pitches[k] = ov->frame.pitch[k];
            offsets[k] = ov->frame.offset[k];
        }
        if (drmModeAddFB2(ov->fd, width, height, ov->frame.fourcc, handles, pitches, offsets,
                          &b->fb, 0)) {
            b->fb = 0;
            goto fail;
        }
    }
    ov->image = image;
    ov->width = width;
    ov->height = height;
    return TRUE;
fail:
    xf86DrvMsg(ov->scrn->scrnIndex, X_WARNING, "Xv overlay: no %ux%u buffers (%s)\n", width, height,
               strerror(errno));
    ring_free(ov);
    return FALSE;
}

/* Writes plane property ID (0: none) unless *HAVE, the value the plane has, is WANT. */
static void set_property(struct poulsback_xv_overlay *ov, uint32_t id, uint64_t *have,
                         uint64_t want)
{
    if (id && *have != want &&
        !drmModeObjectSetProperty(ov->fd, ov->plane, DRM_MODE_OBJECT_PLANE, id, want))
        *have = want;
}

/* FALSE when the plane has no key: it would show nothing, or cover the window's other pixels. */
static Bool set_key(struct poulsback_xv_overlay *ov)
{
    const uint64_t want = KEY_ON | (ov->key & 0xffffffu);
    set_property(ov, ov->colorkey_prop, &ov->key_set, want);
    return ov->colorkey_prop && ov->key_set == want;
}

static void set_encoding(struct poulsback_xv_overlay *ov, Bool bt709)
{
    set_property(ov, ov->encoding_prop, &ov->encoding, bt709 ? ov->bt709 : ov->bt601);
}

/* With the plane off: no key and BT.601, so that the plane's next KMS client does not find it keyed
 * to a colour only X paints. */
static void plane_defaults(struct poulsback_xv_overlay *ov)
{
    set_property(ov, ov->colorkey_prop, &ov->key_set, 0);
    set_encoding(ov, FALSE);
}

static enum poulsback_overlay_image image_of(int fourcc)
{
    switch (fourcc) {
    case FOURCC_YV12:
        return POULSBACK_OVERLAY_YV12;
    case FOURCC_I420:
        return POULSBACK_OVERLAY_I420;
    case FOURCC_YUY2:
        return POULSBACK_OVERLAY_YUY2;
    case FOURCC_UYVY:
        return POULSBACK_OVERLAY_UYVY;
    default:
        return POULSBACK_OVERLAY_NV12;
    }
}

static unsigned crtcs_of(struct poulsback_xv_overlay *ov, struct poulsback_overlay_crtc *out,
                         uint32_t *ids, unsigned max)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(ov->scrn);
    unsigned n = 0;
    for (int i = 0; i < config->num_crtc && n < max; i++, n++) {
        xf86CrtcPtr crtc = config->crtc[i];
        struct poulsback_crtc *c = crtc->driver_private;
        out[n] = (struct poulsback_overlay_crtc){
            .x = crtc->x,
            .y = crtc->y,
            /* A disabled CRTC reaches nothing, whatever mode it keeps. */
            .width = crtc->enabled ? crtc->mode.HDisplay : 0,
            .height = crtc->enabled ? crtc->mode.VDisplay : 0,
            .usable = crtc->enabled && !c->off && crtc->rotation == RR_Rotate_0 &&
                      !crtc->transformPresent && (ov->possible_crtcs & (1u << c->index)),
        };
        ids[n] = c->id;
    }
    return n;
}

/* 0, or the reason the plane cannot show PUT in CLIP. The plane covers no pixel outside the clip's
 * extents, where the key of a larger clip painted before may remain and the plane would show
 * through. So a destination that reaches past them is cut to them, and its source in proportion. */
static int place_of(struct poulsback_xv_overlay *ov, const struct poulsback_video_put *put,
                    unsigned width, unsigned height, RegionPtr clip,
                    struct poulsback_overlay_place *place, uint32_t *crtc_id)
{
    struct poulsback_overlay_crtc crtcs[8];
    uint32_t ids[8];
    const unsigned n = crtcs_of(ov, crtcs, ids, 8);
    enum poulsback_overlay_fallback why =
        poulsback_overlay_place(put, width, height, crtcs, n, ov->pin, ov->downscale, place);
    if (why)
        return (int)why;
    const struct poulsback_overlay_crtc *c = &crtcs[place->crtc];
    const BoxRec *e = RegionExtents(clip);
    const int x1 = c->x + place->dst_x, y1 = c->y + place->dst_y;
    if (x1 < e->x1 || y1 < e->y1 || x1 + place->dst_w > e->x2 || y1 + place->dst_h > e->y2) {
        const unsigned index = place->crtc;
        /* the cut's edges are even on the CRTC, not only on the cut (HW-OVL-003) */
        const int cx1 = c->x + ((max(c->x, e->x1) - c->x + 1) & ~1),
                  cy1 = c->y + ((max(c->y, e->y1) - c->y + 1) & ~1);
        const struct poulsback_overlay_crtc cut = {
            .x = cx1,
            .y = cy1,
            .width = max(0, min(c->x + c->width, e->x2) - cx1),
            .height = max(0, min(c->y + c->height, e->y2) - cy1),
            .usable = c->usable,
        };
        if ((why = poulsback_overlay_place(put, width, height, &cut, 1, -1, ov->downscale, place)))
            return (int)why;
        place->crtc = index;
        place->dst_x += cut.x - c->x;
        place->dst_y += cut.y - c->y;
    }
    *crtc_id = ids[place->crtc];
    ov->placed = (BoxRec){(short)(c->x + place->dst_x), (short)(c->y + place->dst_y),
                          (short)(c->x + place->dst_x + place->dst_w),
                          (short)(c->y + place->dst_y + place->dst_h)};
    return 0;
}

/* Shows framebuffer FB at PLACE: 0, or the fallback's reason. The key is painted only once the
 * plane shows the frame, so a refusal leaves none where the textured adaptor draws. */
static int show(struct poulsback_xv_overlay *ov, const struct poulsback_overlay_place *place,
                uint32_t crtc_id, RegionPtr clip, DrawablePtr draw, uint32_t fb, Bool pbs1,
                Bool bt709)
{
    /* Limited range first: while the plane holds a YUV frame in full range the kernel refuses every
     * property write, the key's included. */
    set_property(ov, ov->range_prop, &ov->range, ov->limited);
    if (!set_key(ov)) {
        ov->refused++;
        return POULSBACK_OVERLAY_SCALE + 1;
    }
    set_encoding(ov, bt709);
    if (drmModeSetPlane(ov->fd, ov->plane, crtc_id, fb, 0, place->dst_x, place->dst_y,
                        (uint32_t)place->dst_w, (uint32_t)place->dst_h, place->src_x, place->src_y,
                        place->src_w, place->src_h)) {
        const int err = errno;
        ov->refused++;
        if (err == EIO || err == ENODEV) {
            ov->broken = TRUE;
            xf86DrvMsg(ov->scrn->scrnIndex, X_WARNING,
                       "Xv overlay: the kernel refuses the plane (%s); textured from now on\n",
                       strerror(err));
        }
        return POULSBACK_OVERLAY_SCALE + 1;
    }
    ov->on = TRUE;
    ov->stopped = FALSE;
    ov->plane_fb = fb;
    if (ov->orphan && ov->orphan != fb) {
        drmModeRmFB(ov->fd, ov->orphan);
        ov->orphan = 0;
    }
    /* Nobody sees another path draw over the key, so such a path stops the port first. PBS1's key
     * is painted whatever XV_AUTOPAINT_COLORKEY says (poulsback_pbs1.h). The strip of the clip
     * outside the plane is black, not a key the plane leaves bare. */
    if ((ov->autopaint || pbs1) && (!RegionEqual(&ov->clip, clip) || ov->key_draw != draw ||
                                    memcmp(&ov->key_box, &ov->placed, sizeof(ov->placed)))) {
        RegionRec key;
        RegionCopy(&ov->clip, clip);
        ov->key_draw = draw;
        ov->key_box = ov->placed;
        RegionInit(&key, &ov->placed, 1);
        RegionIntersect(&key, &key, clip);
        if (!RegionEqual(&key, clip))
            xf86XVFillKeyHelperDrawable(draw, draw->pScreen->blackPixel, clip);
        xf86XVFillKeyHelperDrawable(draw, ov->key, &key);
        RegionUninit(&key);
    }
    return 0;
}

/* Whether the window or an ancestor draws into a compositor's pixmap. Not one Present flipped,
 * whose pixmap is scanned out. */
static Bool redirected(DrawablePtr draw)
{
    for (WindowPtr w = (WindowPtr)draw; w; w = w->parent)
        if (w->redirectDraw != RedirectDrawNone)
            return TRUE;
    return FALSE;
}

/* Whether the plane can show behind DRAW. A redirected window takes only a PBS1 SURFACE: its key
 * reaches the screen through the compositor, but one that blends or scales the window shows the key
 * colour, which X cannot see. The depth check is for ReputImage; the server makes it before
 * PutImage. */
static Bool takes(DrawablePtr draw, Bool surface)
{
    return draw->type == DRAWABLE_WINDOW && (!redirected(draw) || (surface && draw->depth == 24));
}

/* Then the answer is BadValue. */
static Bool outside(const struct poulsback_video_put *put, int width, int height)
{
    return put->src_w <= 0 || put->src_h <= 0 || put->drw_w <= 0 || put->drw_h <= 0 ||
           put->src_x < 0 || put->src_y < 0 || put->src_x + put->src_w > width ||
           put->src_y + put->src_h > height;
}

/* The record of the DRI3 pixmap ID when it is a client's CPU_WC BO, else NULL. XACE cannot judge
 * the requester here, since an adaptor hook gets no client, so a client may name any pixmap. The
 * plane's picture cannot be read back; but under the Security extension an untrusted client could
 * show a trusted one's surface. */
static struct poulsback_pixmap *surface_of(DrawablePtr draw, uint32_t id)
{
    void *found = NULL;
    PixmapPtr pixmap;
    struct poulsback_pixmap *priv;
    if (dixLookupResourceByType(&found, id, RT_PIXMAP, serverClient, DixReadAccess) != Success)
        return NULL;
    pixmap = found;
    if (!pixmap || pixmap->drawable.pScreen != draw->pScreen)
        return NULL;
    priv = exaGetPixmapDriverPrivate(pixmap);
    return priv && priv->map && priv->shared && (priv->flags & POULSBACK_BO_CPU_WC) ? priv : NULL;
}

/* Makes a new framebuffer when PRIV has none of FRAME's layout; 0 when the kernel refuses it. */
static uint32_t surface_fb(struct poulsback_xv_overlay *ov, struct poulsback_pixmap *priv,
                           const struct poulsback_overlay_frame *frame)
{
    const uint32_t layout[4] = {frame->width, frame->height, frame->pitch[0], frame->offset[1]};
    const uint32_t handles[4] = {priv->handle, priv->handle}, pitches[4] = {layout[2], layout[2]},
                   offsets[4] = {0, layout[3]};
    uint32_t fb = 0;
    if (priv->overlay_fb && !memcmp(priv->overlay_layout, layout, sizeof(layout)))
        return priv->overlay_fb;
    if (priv->overlay_fb)
        unlist(ov, priv);
    if (drmModeAddFB2(ov->fd, frame->width, frame->height, frame->fourcc, handles, pitches, offsets,
                      &fb, 0)) {
        if (ov->fb_refused++) /* the first in the log, every one in the count at exit */
            return 0;
        xf86DrvMsg(ov->scrn->scrnIndex, X_WARNING,
                   "Xv overlay: the kernel refuses a %ux%u NV12 surface (pitch %u, chroma at "
                   "%u): %s\n",
                   frame->width, frame->height, layout[2], layout[3], strerror(errno));
        return 0;
    }
    priv->overlay_fb = fb;
    memcpy(priv->overlay_layout, layout, sizeof(layout));
    xorg_list_add(&priv->overlay, &ov->surfaces);
    return fb;
}

/* After a frame was shown: its matrix, for ReputImage, and whether the plane had none for it. */
static void count_encoding(struct poulsback_xv_overlay *ov, Bool bt709)
{
    ov->bt709_on_bt601 +=
        bt709 && !(ov->encoding_prop && ov->has_bt709 && ov->encoding == ov->bt709);
    ov->last_bt709 = bt709;
}

/* The plane goes off first, so that the frame does not show twice. */
static int textured(struct poulsback_xv_overlay *ov, const struct poulsback_video_put *put,
                    int image, unsigned char *buf, short width, short height, Bool bt709,
                    RegionPtr clip, DrawablePtr draw)
{
    plane_off(ov);
    return poulsback_video_fallback_put(ov->scrn, put, image, buf, width, height, bt709, clip,
                                        draw);
}

/* A PBS1 frame (poulsback_pbs1.h). When the plane cannot show it, it goes off and the answer sends
 * VA to its own path. */
static int put_surface(struct poulsback_xv_overlay *ov, const struct poulsback_video_put *put,
                       const unsigned char *buf, int width, int height, RegionPtr clip,
                       DrawablePtr draw)
{
    struct poulsback_pbs1 surface;
    struct poulsback_overlay_frame frame;
    struct poulsback_overlay_place place;
    struct poulsback_pixmap *priv;
    uint32_t crtc_id = 0, fb;
    int why = 0, answer = POULSBACK_PBS1_NEVER;
    if (outside(put, width, height))
        return BadValue;
    ov->stopped = FALSE;
    if (!poulsback_overlay_pbs1_parse(buf, &surface) || ov->broken ||
        !(priv = surface_of(draw, surface.pixmap))) {
        /* never: not a surface of ours, or no plane until a reboot */
    } else if (!takes(draw, TRUE)) {
        why = POULSBACK_OVERLAY_SCALE + 1;
        answer = POULSBACK_PBS1_NOT_NOW;
    } else if ((why =
                    place_of(ov, put, (unsigned)width, (unsigned)height, clip, &place, &crtc_id))) {
        answer = poulsback_overlay_pbs1_refusal(why);
    } else {
        const Bool bt709 = (surface.flags & POULSBACK_PBS1_BT709) != 0;
        poulsback_overlay_pbs1_frame(&surface, (unsigned)width, (unsigned)height, &frame);
        if (!poulsback_overlay_pbs1_fits(&frame, priv->size) ||
            !(fb = surface_fb(ov, priv, &frame))) {
            /* never: a layout the kernel would refuse, or does */
        } else if ((why = show(ov, &place, crtc_id, clip, draw, fb, TRUE, bt709))) {
            answer = ov->broken ? POULSBACK_PBS1_NEVER : POULSBACK_PBS1_NOT_NOW;
        } else {
            ov->shown++;
            ov->pbs1++;
            count_encoding(ov, bt709);
            ov->keyed += redirected(draw);
            ov->last = LAST_SURFACE;
            ov->surface = priv;
            return Success;
        }
    }
    if (why)
        ov->fallback[why]++;
    if (answer == POULSBACK_PBS1_NEVER)
        ov->never++;
    else
        ov->not_now++;
    plane_off(ov);
    return answer;
}

static int set_control(struct poulsback_xv_overlay *ov, Atom attribute, INT32 value);

/* No property has this value, so the next write of the key, the encoding or the range happens. */
#define UNKNOWN UINT64_MAX

void poulsback_xv_overlay_enter_vt(struct poulsback_xv_overlay *ov)
{
    if (!ov)
        return;
    /* Another KMS master may have changed the plane's properties meanwhile. The colour controls go
     * back now, the key, the encoding and the range with the next frame. */
    ov->key_set = ov->encoding = ov->range = UNKNOWN;
    for (unsigned i = 0; i < CONTROLS; i++)
        if (controls[i].id)
            set_control(ov, controls[i].atom, controls[i].value);
}

/* INT16 is the protocol's name for the request's short fields. */
static int PutImage(ScrnInfoPtr scrn, INT16 src_x, INT16 src_y, INT16 drw_x, INT16 drw_y,
                    INT16 src_w, INT16 src_h, INT16 drw_w, INT16 drw_h, int image,
                    unsigned char *buf, INT16 width, INT16 height, Bool sync, RegionPtr clip,
                    void *data, DrawablePtr draw)
{
    struct poulsback_xv_overlay *ov = data;
    const struct poulsback_video_put put = {src_x, src_y, src_w, src_h, drw_x, drw_y, drw_w, drw_h};
    struct poulsback_overlay_client client;
    struct poulsback_overlay_place place;
    uint32_t crtc_id = 0;
    int why;
    if ((uint32_t)image == POULSBACK_PBS1_FOURCC)
        return put_surface(ov, &put, buf, width, height, clip, draw);
    poulsback_overlay_client(image_of(image), (unsigned short)width, (unsigned short)height,
                             &client);
    if (outside(&put, (int)client.width, (int)client.height))
        return BadValue;
    ov->stopped = FALSE; /* a new frame: the one kept is not shown again */
    if (ov->broken || !takes(draw, FALSE)) {
        why = POULSBACK_OVERLAY_SCALE + 1;
    } else if ((why = place_of(ov, &put, client.width, client.height, clip, &place, &crtc_id))) {
        /* textured, without a copy into the ring */
    } else if (!ring_for(ov, image_of(image), client.width, client.height)) {
        why = POULSBACK_OVERLAY_SCALE + 1;
    } else {
        struct ring_buffer *b = &ov->ring[ov->next];
        poulsback_overlay_copy(&client, &ov->frame, buf, b->map);
        why = show(ov, &place, crtc_id, clip, draw, b->fb, FALSE, ov->image_bt709);
        if (!why)
            ov->next = (ov->next + 1) % RING;
    }
    if (!why) {
        ov->shown++;
        count_encoding(ov, ov->image_bt709);
        ov->last = LAST_RING;
        return Success;
    }
    ov->fallback[why]++;
    return textured(ov, &put, image, buf, width, height, ov->image_bt709, clip, draw);
}

static int fourcc_of(enum poulsback_overlay_image image)
{
    switch (image) {
    case POULSBACK_OVERLAY_YV12:
        return FOURCC_YV12;
    case POULSBACK_OVERLAY_I420:
        return FOURCC_I420;
    case POULSBACK_OVERLAY_YUY2:
        return FOURCC_YUY2;
    case POULSBACK_OVERLAY_UYVY:
        return FOURCC_UYVY;
    default:
        return FOURCC_NV12;
    }
}

/* The window moved, or its clip changed, without a new frame: shows the last one at the new place.
 * If it no longer fits, the plane goes off and that frame, read back from its buffer, is drawn
 * textured over the key, since a paused player may send no other. This read-back is a CPU route
 * (docs/internals/mesa/index.md#cpu-routes), taken once per such change. */
static int ReputImage(ScrnInfoPtr scrn, short src_x, short src_y, short drw_x, short drw_y,
                      short src_w, short src_h, short drw_w, short drw_h, RegionPtr clip,
                      void *data, DrawablePtr draw)
{
    struct poulsback_xv_overlay *ov = data;
    const struct poulsback_video_put put = {src_x, src_y, src_w, src_h, drw_x, drw_y, drw_w, drw_h};
    const struct ring_buffer *last = &ov->ring[(ov->next + RING - 1) % RING];
    const struct poulsback_pixmap *surface = ov->last == LAST_SURFACE ? ov->surface : NULL;
    const struct poulsback_pbs1 layout = {.pitch = surface ? surface->overlay_layout[2] : 0,
                                          .chroma_offset =
                                              surface ? surface->overlay_layout[3] : 0};
    const enum poulsback_overlay_image image = surface ? POULSBACK_OVERLAY_NV12 : ov->image;
    const unsigned width = surface ? surface->overlay_layout[0] : ov->width;
    const unsigned height = surface ? surface->overlay_layout[1] : ov->height;
    struct poulsback_overlay_client client;
    struct poulsback_overlay_frame frame;
    struct poulsback_overlay_place place;
    uint32_t crtc_id = 0;
    unsigned char *pixels;
    int ret;
    if (!ov->on && !ov->stopped)
        return Success;
    /* A surface the plane let go of is VA's again: neither shown nor read. */
    if (surface && (!ov->on || !plane_shows(ov, ov->plane_fb))) {
        plane_off(ov);
        ov->stopped = FALSE;
        return Success;
    }
    if (ov->last != LAST_NONE && takes(draw, surface != NULL) &&
        !place_of(ov, &put, width, height, clip, &place, &crtc_id) &&
        !show(ov, &place, crtc_id, clip, draw, surface ? surface->overlay_fb : last->fb,
              surface != NULL, ov->last_bt709))
        return Success;
    if (surface)
        poulsback_overlay_pbs1_frame(&layout, width, height, &frame);
    else
        frame = ov->frame;
    poulsback_overlay_client(image, width, height, &client);
    pixels = ov->last == LAST_NONE || frame.size > (surface ? surface->size : (size_t)-1)
                 ? NULL
                 : malloc((size_t)client.size);
    /* Read while the plane still shows the surface, so that VA cannot write it yet. */
    if (pixels)
        poulsback_overlay_uncopy(&client, &frame, surface ? surface->map : last->map, pixels);
    plane_off(ov);
    ov->stopped = FALSE;
    if (!pixels)
        return Success;
    ov->read_back++;
    ret = textured(ov, &put, fourcc_of(image), pixels, (short)width, (short)height, ov->last_bt709,
                   clip, draw);
    free(pixels);
    return ret;
}

static void StopVideo(ScrnInfoPtr scrn, void *data, Bool exit)
{
    struct poulsback_xv_overlay *ov = data;
    const Bool shown = ov->on;
    plane_off(ov);
    /* The video area was covered while its window stays partly visible: once it is uncovered the
     * server asks ReputImage for the frame and its key. */
    ov->stopped = shown && !exit;
    if (exit) { /* for good: XvStopVideo, the window's end, LeaveVT */
        /* A player that turned autopaint off must not leave the next one's images without a key.
         * The other attributes stay: any client may stop the port during another's playback. */
        ov->autopaint = TRUE;
        plane_defaults(ov);
        ring_free(ov);
        surfaces_free(ov);
    }
}

void poulsback_xv_overlay_forget(struct poulsback_xv_overlay *ov, struct poulsback_pixmap *priv)
{
    unlist(ov, priv);
}

/* A hidden plane's image is dropped, which releases a PBS1 surface to VA while the plane keeps its
 * framebuffer id, so plane_shows cannot tell. The ring is the DDX's own. */
void poulsback_xv_overlay_display_change(struct poulsback_xv_overlay *ov)
{
    if (ov && ov->last == LAST_SURFACE)
        ov->last = LAST_NONE;
}

/* Written at once while X has the VT. A refused write (a held overlay) keeps the value too; EnterVT
 * writes it. */
static int set_control(struct poulsback_xv_overlay *ov, Atom attribute, INT32 value)
{
    for (unsigned i = 0; i < CONTROLS; i++) {
        struct control *c = &controls[i];
        if (!c->id || attribute != c->atom)
            continue;
        c->value = value < c->min ? c->min : value > c->max ? c->max : value;
        if (ov->scrn->vtSema)
            (void)drmModeObjectSetProperty(ov->fd, ov->plane, DRM_MODE_OBJECT_PLANE, c->id,
                                           (uint64_t)(int64_t)c->value);
        return Success;
    }
    return BadMatch;
}

static int SetPortAttribute(ScrnInfoPtr scrn, Atom attribute, INT32 value, void *data)
{
    struct poulsback_xv_overlay *ov = data;
    if (attribute == xv_colorkey) {
        ov->key = (uint32_t)value & 0xffffffu;
        RegionEmpty(&ov->clip); /* repainted at the next frame */
    } else if (attribute == xv_autopaint) {
        ov->autopaint = value != 0;
    } else if (attribute == xv_pipe) {
        if (value < -1 || value >= XF86_CRTC_CONFIG_PTR(scrn)->num_crtc)
            return BadValue;
        ov->pin = value;
    } else if (attribute == xv_iturbt_709) {
        ov->image_bt709 = value != 0; /* from the next frame on */
    } else {
        return set_control(ov, attribute, value);
    }
    return Success;
}

static int GetPortAttribute(ScrnInfoPtr scrn, Atom attribute, INT32 *value, void *data)
{
    struct poulsback_xv_overlay *ov = data;
    if (attribute == xv_colorkey)
        *value = (INT32)ov->key;
    else if (attribute == xv_autopaint)
        *value = ov->autopaint;
    else if (attribute == xv_pipe)
        *value = ov->pin;
    else if (attribute == xv_iturbt_709)
        *value = ov->image_bt709;
    else {
        for (unsigned i = 0; i < CONTROLS; i++)
            if (controls[i].id && attribute == controls[i].atom) {
                *value = controls[i].value;
                return Success;
            }
        return BadMatch;
    }
    return Success;
}

static int QueryImageAttributes(ScrnInfoPtr scrn, int image, unsigned short *width,
                                unsigned short *height, int *pitches, int *offsets)
{
    if ((uint32_t)image == POULSBACK_PBS1_FOURCC)
        return poulsback_overlay_pbs1_answer(width, height, pitches, offsets);
    return poulsback_overlay_answer(image_of(image), width, height, pitches, offsets);
}

static Bool takes_nv12(const drmModePlane *plane)
{
    for (uint32_t f = 0; f < plane->count_formats; f++)
        if (plane->formats[f] == FOURCC_NV12)
            return TRUE;
    return FALSE;
}

/* 0 without one. */
static uint32_t plane_property(int fd, uint32_t plane, const char *name)
{
    drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, plane, DRM_MODE_OBJECT_PLANE);
    uint32_t id = 0;
    for (uint32_t i = 0; props && i < props->count_props && !id; i++) {
        drmModePropertyPtr prop = drmModeGetProperty(fd, props->props[i]);
        id = prop && !strcmp(prop->name, name) ? prop->prop_id : 0;
        drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

/* Without a BT.601 value the property is not used. */
static void find_encoding(struct poulsback_xv_overlay *ov, drmModePropertyPtr prop, uint64_t value)
{
    Bool bt601 = FALSE;
    for (int i = 0; i < prop->count_enums; i++) {
        if (!strcmp(prop->enums[i].name, "ITU-R BT.601 YCbCr")) {
            ov->bt601 = prop->enums[i].value;
            bt601 = TRUE;
        } else if (!strcmp(prop->enums[i].name, "ITU-R BT.709 YCbCr")) {
            ov->bt709 = prop->enums[i].value;
            ov->has_bt709 = TRUE;
        }
    }
    if (!ov->has_bt709)
        ov->bt709 = ov->bt601;
    ov->encoding_prop = bt601 ? prop->prop_id : 0;
    ov->encoding = value;
}

/* Without a limited-range value the property is not used. */
static void find_range(struct poulsback_xv_overlay *ov, drmModePropertyPtr prop, uint64_t value)
{
    for (int i = 0; i < prop->count_enums; i++)
        if (!strcmp(prop->enums[i].name, "YCbCr limited range")) {
            ov->limited = prop->enums[i].value;
            ov->range_prop = prop->prop_id;
            ov->range = value;
        }
}

static void find_controls(struct poulsback_xv_overlay *ov)
{
    drmModeObjectPropertiesPtr props =
        drmModeObjectGetProperties(ov->fd, ov->plane, DRM_MODE_OBJECT_PLANE);
    for (unsigned i = 0; i < CONTROLS; i++)
        controls[i].id = 0;
    for (uint32_t i = 0; props && i < props->count_props; i++) {
        drmModePropertyPtr prop = drmModeGetProperty(ov->fd, props->props[i]);
        const Bool signed_range = prop && drm_property_type_is(prop, DRM_MODE_PROP_SIGNED_RANGE);
        if (prop && !strcmp(prop->name, "COLOR_ENCODING") &&
            drm_property_type_is(prop, DRM_MODE_PROP_ENUM))
            find_encoding(ov, prop, props->prop_values[i]);
        if (prop && !strcmp(prop->name, "COLOR_RANGE") &&
            drm_property_type_is(prop, DRM_MODE_PROP_ENUM))
            find_range(ov, prop, props->prop_values[i]);
        for (unsigned k = 0; prop && k < CONTROLS && prop->count_values == 2; k++) {
            struct control *c = &controls[k];
            if (strcmp(prop->name, c->property) ||
                !(signed_range || drm_property_type_is(prop, DRM_MODE_PROP_RANGE)))
                continue;
            c->id = prop->prop_id;
            c->min = (INT32)(int64_t)prop->values[0];
            c->max = (INT32)(int64_t)prop->values[1];
            c->value = c->initial = (INT32)(int64_t)props->prop_values[i];
        }
        drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
}

/* The overlay plane is the one that takes NV12. */
static Bool find_plane(struct poulsback_xv_overlay *ov)
{
    drmModePlaneResPtr res = drmModeGetPlaneResources(ov->fd);
    const uint32_t count = res ? res->count_planes : 0;
    for (uint32_t i = 0; i < count && !ov->plane; i++) {
        drmModePlanePtr plane = drmModeGetPlane(ov->fd, res->planes[i]);
        if (plane && takes_nv12(plane)) {
            ov->plane = plane->plane_id;
            ov->possible_crtcs = plane->possible_crtcs;
        }
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(res);
    if (ov->plane) {
        ov->colorkey_prop = plane_property(ov->fd, ov->plane, "COLORKEY");
        find_controls(ov);
    }
    return ov->plane != 0;
}

/* XV_PIPE's maximum is the last CRTC, set at init. */
static XF86VideoEncodingRec encoding = {
    0, "XV_IMAGE", POULSBACK_VIDEO_MAX_DIM, POULSBACK_VIDEO_MAX_DIM, {1, 1}};
static XF86VideoFormatRec format = {24, TrueColor};
/* One plane of 12 bits per pixel; its 32-byte payload names the NV12 surface. The GUID is the
 * fourcc's four bytes; images[] takes it at init. */
static const XF86ImageRec pbs1_image = {.id = POULSBACK_PBS1_FOURCC,
                                        .type = XvYUV,
                                        .byte_order = LSBFirst,
                                        .guid = {'P', 'B', 'S', '1'},
                                        .bits_per_pixel = 12,
                                        .format = XvPlanar,
                                        .num_planes = 1,
                                        .y_sample_bits = 8,
                                        .u_sample_bits = 8,
                                        .v_sample_bits = 8,
                                        .horz_y_period = 1,
                                        .horz_u_period = 2,
                                        .horz_v_period = 2,
                                        .vert_y_period = 1,
                                        .vert_u_period = 2,
                                        .vert_v_period = 2,
                                        .component_order = {'Y', 'U', 'V'},
                                        .scanline_order = XvTopToBottom};
static XF86ImageRec images[] = {XVIMAGE_YV12, XVIMAGE_I420, XVIMAGE_YUY2,
                                XVIMAGE_UYVY, XVIMAGE_NV12, {.id = 0}};
/* The plane's controls and XV_ITURBT_709 follow at init. */
static XF86AttributeRec attributes[4 + CONTROLS] = {
    {XvSettable | XvGettable, 0, 0xffffff, "XV_COLORKEY"},
    {XvSettable | XvGettable, 0, 1, "XV_AUTOPAINT_COLORKEY"},
    {XvSettable | XvGettable, -1, 1, "XV_PIPE"},
};
static DevUnion port;

struct poulsback_xv_overlay *poulsback_xv_overlay_init(ScreenPtr screen, struct poulsback *pb,
                                                       XF86VideoAdaptorPtr adaptor)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct poulsback_xv_overlay *ov = calloc(1, sizeof(*ov));
    if (!ov)
        return NULL;
    ov->scrn = scrn;
    ov->fd = pb->fd;
    if (!find_plane(ov)) {
        free(ov);
        return NULL;
    }
    ov->key = KEY_DEFAULT;
    ov->autopaint = TRUE;
    ov->pin = -1;
    ov->downscale = pb->core == SGX_USE_SGX545 ? POULSBACK_OVERLAY_DOWNSCALE_SGX545
                                               : POULSBACK_OVERLAY_DOWNSCALE;
    RegionNull(&ov->clip);
    xorg_list_init(&ov->surfaces);
    images[5] = pbs1_image;
    attributes[2].max_value = XF86_CRTC_CONFIG_PTR(scrn)->num_crtc - 1;
    xv_colorkey = MakeAtom("XV_COLORKEY", strlen("XV_COLORKEY"), TRUE);
    xv_autopaint = MakeAtom("XV_AUTOPAINT_COLORKEY", strlen("XV_AUTOPAINT_COLORKEY"), TRUE);
    xv_pipe = MakeAtom("XV_PIPE", strlen("XV_PIPE"), TRUE);
    unsigned n = 3;
    for (unsigned i = 0; i < CONTROLS; i++) {
        struct control *c = &controls[i];
        if (!c->id)
            continue;
        c->atom = MakeAtom(c->xv, (unsigned)strlen(c->xv), TRUE);
        attributes[n++] = (XF86AttributeRec){XvSettable | XvGettable, c->min, c->max, c->xv};
    }
    xv_iturbt_709 = MakeAtom("XV_ITURBT_709", strlen("XV_ITURBT_709"), TRUE);
    attributes[n++] = (XF86AttributeRec){XvSettable | XvGettable, 0, 1, "XV_ITURBT_709"};
    port.ptr = ov;
    memset(adaptor, 0, sizeof(*adaptor));
    adaptor->type = XvInputMask | XvImageMask | XvWindowMask;
    adaptor->flags = VIDEO_OVERLAID_IMAGES;
    adaptor->name = "Poulsback Overlay Video";
    adaptor->nEncodings = 1;
    adaptor->pEncodings = &encoding;
    adaptor->nFormats = 1;
    adaptor->pFormats = &format;
    adaptor->nPorts = 1;
    adaptor->pPortPrivates = &port;
    adaptor->nAttributes = (int)n;
    adaptor->pAttributes = attributes;
    adaptor->nImages = sizeof(images) / sizeof(images[0]);
    adaptor->pImages = images;
    adaptor->StopVideo = StopVideo;
    adaptor->SetPortAttribute = SetPortAttribute;
    adaptor->GetPortAttribute = GetPortAttribute;
    adaptor->QueryBestSize = poulsback_video_query_best_size;
    adaptor->PutImage = PutImage;
    adaptor->ReputImage = ReputImage;
    adaptor->QueryImageAttributes = QueryImageAttributes;
    return ov;
}

void poulsback_xv_overlay_close(struct poulsback *pb, struct poulsback_xv_overlay *ov)
{
    if (!ov)
        return;
    const unsigned long *why = ov->fallback; /* frames not shown, by reason */
    plane_off(ov);
    plane_defaults(ov);
    /* The kernel keeps the colour controls for the plane's next client. */
    for (unsigned i = 0; i < CONTROLS; i++)
        if (controls[i].id && controls[i].value != controls[i].initial)
            set_control(ov, controls[i].atom, controls[i].initial);
    ring_free(ov);
    surfaces_free(ov);
    RegionUninit(&ov->clip);
    xf86Msg(X_INFO,
            "%s: Xv overlay: %lu shown (%lu PBS1 surfaces, %lu in redirected windows); not shown "
            "%lu offscreen, %lu straddling, %lu unusable CRTC, %lu too large, %lu scale, %lu "
            "other; %lu refused, PBS1 %lu not now and %lu never (%lu framebuffers refused), %lu "
            "read back, %lu BT.709 shown as BT.601\n",
            POULSBACK_NAME, ov->shown, ov->pbs1, ov->keyed, why[POULSBACK_OVERLAY_OFFSCREEN],
            why[POULSBACK_OVERLAY_STRADDLE], why[POULSBACK_OVERLAY_UNUSABLE],
            why[POULSBACK_OVERLAY_TOO_LARGE], why[POULSBACK_OVERLAY_SCALE],
            why[POULSBACK_OVERLAY_SCALE + 1], ov->refused, ov->not_now, ov->never, ov->fb_refused,
            ov->read_back, ov->bt709_on_bt601);
    free(ov);
}
