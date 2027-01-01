// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The textured Xv adaptor: the GPU draws each frame into the window's pixmap, one quad per clip box
 * (docs/internals/mesa/x-rendering.md#xv). The overlay adaptor (poulsback_xv_overlay.c) draws here,
 * on a hidden port, what its plane cannot show. */
#include "poulsback_video.h"
#include "poulsback_render.h"
#include "poulsback_video_layout.h"
#include "poulsback_xv_overlay.h"
#include "../../include/uapi/poulsback/poulsback_exec_uapi.h"
#include "damage.h"
#include "dix.h"
#include "exa.h"
#include "fourcc.h"
#include "gcstruct.h"
#include "regionstr.h"
#include "windowstr.h"
#include "xf86xv.h"
#include <X11/extensions/Xv.h>
#include <stdlib.h>
#include <string.h>

#define VIDEO_PORTS 2
/* A clip lies on the screen, which a 2D surface holds: at most 2 x 2 tiles of the 3D core's
 * size. */
#define VIDEO_TILES 4
_Static_assert(POULSBACK_2D_MAX_DIM <= 2 * POULSBACK_VIDEO_TARGET_MAX &&
                   POULSBACK_2D_MAX_WIDTH_32BPP <= 2 * POULSBACK_VIDEO_TARGET_MAX,
               "a screen's clip is at most 2 x 2 tiles");

struct video_port {
    /* The pixmaps held (count 0: none) and their driver records, by which the close finds the BOs:
     * X frees the pixmaps' privates before CloseScreen. */
    struct poulsback_video_planes planes;
    PixmapPtr pixmap[POULSBACK_VIDEO_PLANES];
    struct poulsback_pixmap *priv[POULSBACK_VIDEO_PLANES];
    /* stage_frame's pixmaps, one per tile, and their driver records. */
    PixmapPtr stage[VIDEO_TILES];
    struct poulsback_pixmap *stage_priv[VIDEO_TILES];
    Bool bt709; /* XV_ITURBT_709; the hidden port's frames bring their own */
};

struct poulsback_video {
    struct video_port port[VIDEO_PORTS];
    /* The overlay adaptor and its fallback port, which is never advertised. */
    struct video_port fallback;
    struct poulsback_xv_overlay *overlay;
    unsigned long refused, jobs, quads;
};

/* The server has matched the id against the adaptor's images. */
static enum poulsback_video_format format_of(int fourcc)
{
    switch (fourcc) {
    case FOURCC_YV12:
        return POULSBACK_VIDEO_YV12;
    case FOURCC_I420:
        return POULSBACK_VIDEO_I420;
    case FOURCC_YUY2:
        return POULSBACK_VIDEO_YUY2;
    case FOURCC_NV12:
        return POULSBACK_VIDEO_NV12;
    default:
        return POULSBACK_VIDEO_UYVY;
    }
}

static void free_stage(struct video_port *port, unsigned t)
{
    if (port->stage[t])
        dixDestroyPixmap(port->stage[t], 0);
    port->stage[t] = NULL;
    port->stage_priv[t] = NULL;
}

static void free_planes(struct video_port *port)
{
    for (unsigned k = 0; k < POULSBACK_VIDEO_PLANES; k++) {
        if (port->pixmap[k])
            dixDestroyPixmap(port->pixmap[k], 0);
        port->pixmap[k] = NULL;
        port->priv[k] = NULL;
    }
    memset(&port->planes, 0, sizeof(port->planes));
    for (unsigned t = 0; t < VIDEO_TILES; t++)
        free_stage(port, t);
}

/* The port's pixmaps for a frame of this geometry, made anew when it changes. One without a BO
 * cannot be sampled and counts as no memory. */
static Bool port_planes(ScreenPtr screen, struct video_port *port,
                        const struct poulsback_video_planes *want)
{
    if (!memcmp(&port->planes, want, sizeof(*want)))
        return TRUE;
    free_planes(port);
    for (unsigned k = 0; k < want->count; k++) {
        port->pixmap[k] = screen->CreatePixmap(screen, (int)want->width[k], (int)want->height[k],
                                               (int)want->depth, 0);
        port->priv[k] = port->pixmap[k] ? exaGetPixmapDriverPrivate(port->pixmap[k]) : NULL;
        if (!port->priv[k] || !port->priv[k]->map) {
            free_planes(port);
            return FALSE;
        }
    }
    port->planes = *want;
    return TRUE;
}

/* The CPU access waits for the GPU's last use of the pixmaps. */
static void upload(struct video_port *port, const struct poulsback_video_layout *layout,
                   const unsigned char *data)
{
    for (unsigned k = 0; k < layout->planes.count; k++) {
        PixmapPtr pixmap = port->pixmap[k];
        void *hidden = poulsback_exa_cpu_access(pixmap, TRUE);
        poulsback_video_copy_plane(layout, k, data, pixmap->devPrivate.ptr,
                                   (size_t)pixmap->devKind);
        pixmap->devPrivate.ptr = hidden;
    }
}

static int QueryImageAttributes(ScrnInfoPtr scrn, int image, unsigned short *width,
                                unsigned short *height, int *pitches, int *offsets)
{
    struct poulsback_video_layout layout;
    poulsback_video_layout(format_of(image), *width, *height, &layout);
    *width = (unsigned short)layout.width;
    *height = (unsigned short)layout.height;
    for (unsigned k = 0; k < layout.planes.count; k++) {
        if (pitches)
            pitches[k] = layout.pitch[k];
        if (offsets)
            offsets[k] = layout.offset[k];
    }
    return layout.size;
}

/* One quad per clip box (screen coordinates), in the target pixmap's pixels: a redirected window's
 * pixmap starts where the window does. */
static struct poulsback_video_quad *quads_of(const struct poulsback_video_put *put,
                                             const struct poulsback_video_layout *layout,
                                             RegionPtr clip, PixmapPtr target)
{
    const int count = RegionNumRects(clip);
    struct poulsback_video_quad *quad = malloc((size_t)count * sizeof(*quad));
    int ox = 0, oy = 0;
#ifdef COMPOSITE
    ox = target->screen_x;
    oy = target->screen_y;
#endif
    for (int i = 0; quad && i < count; i++) {
        const BoxRec *box = &RegionRects(clip)[i];
        poulsback_video_quad_of(put, layout, ox, oy, box->x1, box->y1, box->x2, box->y2, &quad[i]);
    }
    return quad;
}

static PixmapPtr stage_of(ScreenPtr screen, struct video_port *port, unsigned t, int width,
                          int height, int depth)
{
    PixmapPtr stage = port->stage[t];
    if (stage && stage->drawable.width == width && stage->drawable.height == height &&
        stage->drawable.depth == depth)
        return stage;
    free_stage(port, t);
    stage = screen->CreatePixmap(screen, width, height, depth, 0);
    struct poulsback_pixmap *priv = stage ? exaGetPixmapDriverPrivate(stage) : NULL;
    if (stage && (!priv || !priv->map)) {
        dixDestroyPixmap(stage, 0);
        stage = NULL;
    }
    port->stage[t] = stage;
    port->stage_priv[t] = stage ? priv : NULL;
    return stage;
}

/* For a target larger than POULSBACK_VIDEO_TARGET_MAX: the GPU draws each tile of the clip's
 * extents into a staging pixmap of its own, and once every tile is drawn X's CopyArea (the 2D core)
 * copies them into place. A refusal before the copies leaves the target as it was. TRUE when every
 * box was drawn and copied. */
static Bool stage_frame(struct poulsback *pb, struct video_port *port,
                        const struct poulsback_video_put *put,
                        const struct poulsback_video_layout *layout, uint8_t matrix, RegionPtr clip,
                        PixmapPtr target, unsigned long *jobs)
{
    ScreenPtr screen = target->drawable.pScreen;
    const BoxRec ext = *RegionExtents(clip);
    const int count = RegionNumRects(clip);
    struct poulsback_video_quad *quad = malloc((size_t)count * sizeof(*quad));
    BoxRec *box = malloc((size_t)count * VIDEO_TILES * sizeof(*box));
    uint32_t n[VIDEO_TILES] = {0};
    int at[VIDEO_TILES][2] = {{0}};
    unsigned tiles = 0;
    int ox = 0, oy = 0;
    Bool ok = !count || (quad && box);
#ifdef COMPOSITE
    ox = target->screen_x;
    oy = target->screen_y;
#endif
    for (int ty = ext.y1; ok && ty < ext.y2; ty += POULSBACK_VIDEO_TARGET_MAX)
        for (int tx = ext.x1; ok && tx < ext.x2; tx += POULSBACK_VIDEO_TARGET_MAX) {
            const int tw = min(POULSBACK_VIDEO_TARGET_MAX, ext.x2 - tx);
            const int th = min(POULSBACK_VIDEO_TARGET_MAX, ext.y2 - ty);
            uint32_t k = 0;
            if (tiles == VIDEO_TILES) {
                ok = FALSE;
                break;
            }
            for (int i = 0; i < count; i++) {
                const BoxRec *b = &RegionRects(clip)[i];
                const BoxRec c = {(short)max(b->x1, tx), (short)max(b->y1, ty),
                                  (short)min(b->x2, tx + tw), (short)min(b->y2, ty + th)};
                if (c.x1 >= c.x2 || c.y1 >= c.y2)
                    continue;
                poulsback_video_quad_of(put, layout, tx, ty, c.x1, c.y1, c.x2, c.y2, &quad[k]);
                box[(size_t)count * tiles + k++] = c;
            }
            if (!k)
                continue;
            PixmapPtr stage = stage_of(screen, port, tiles, tw, th, target->drawable.depth);
            ok = stage && poulsback_render_video(pb, layout->source, matrix, port->pixmap, stage,
                                                 quad, k, jobs) == k;
            n[tiles] = k;
            at[tiles][0] = tx;
            at[tiles][1] = ty;
            tiles++;
        }
    GCPtr gc = ok && tiles ? GetScratchGC(target->drawable.depth, screen) : NULL;
    ok = ok && (!tiles || gc);
    if (ok && gc) {
        ValidateGC(&target->drawable, gc);
        for (unsigned t = 0; t < tiles; t++)
            for (uint32_t i = 0; i < n[t]; i++) {
                const BoxRec *b = &box[(size_t)count * t + i];
                gc->ops->CopyArea(&port->stage[t]->drawable, &target->drawable, gc,
                                  b->x1 - at[t][0], b->y1 - at[t][1], b->x2 - b->x1, b->y2 - b->y1,
                                  b->x1 - ox, b->y1 - oy);
            }
    }
    if (gc)
        FreeScratchGC(gc);
    free(quad);
    free(box);
    return ok;
}

/* The CPU has no conversion to fall back to. */
static int refuse(struct poulsback_video *video)
{
    video->refused++;
    return BadAlloc;
}

/* MATRIX is an enum sgx535_render_matrix. */
static int put_frame(ScrnInfoPtr scrn, struct video_port *port, const struct poulsback_video_put *p,
                     int image, unsigned char *buf, short width, short height, uint8_t matrix,
                     RegionPtr clip, DrawablePtr draw)
{
    struct poulsback *pb = pb_of(scrn);
    struct poulsback_video *video = pb->video;
    ScreenPtr screen = draw->pScreen;
    const struct poulsback_video_put put = *p;
    struct poulsback_video_layout layout;
    poulsback_video_layout(format_of(image), (unsigned short)width, (unsigned short)height,
                           &layout);
    if (!poulsback_video_put_valid(&put, &layout))
        return BadValue;
    if (!pb->accel || !port_planes(screen, port, &layout.planes))
        return refuse(video);
    upload(port, &layout, buf);
    PixmapPtr target = screen->GetWindowPixmap((WindowPtr)draw);
    if (target->drawable.width > POULSBACK_VIDEO_TARGET_MAX ||
        target->drawable.height > POULSBACK_VIDEO_TARGET_MAX) {
        if (!stage_frame(pb, port, &put, &layout, matrix, clip, target, &video->jobs))
            return refuse(video);
        video->quads += (unsigned long)RegionNumRects(clip);
        DamageDamageRegion(draw, clip);
        return Success;
    }
    struct poulsback_video_quad *quad = quads_of(&put, &layout, clip, target);
    if (!quad)
        return refuse(video);
    const uint32_t count = (uint32_t)RegionNumRects(clip);
    const uint32_t drawn = poulsback_render_video(pb, layout.source, matrix, port->pixmap, target,
                                                  quad, count, &video->jobs);
    free(quad);
    video->quads += drawn;
    if (drawn)
        DamageDamageRegion(draw, clip);
    return drawn == count ? Success : refuse(video);
}

/* Which matrix an image was made for: the port attribute players set, BT.601 until they do. */
static Atom xv_iturbt_709;

static int PutImage(ScrnInfoPtr scrn, short src_x, short src_y, short drw_x, short drw_y,
                    short src_w, short src_h, short drw_w, short drw_h, int image,
                    unsigned char *buf, short width, short height, Bool sync, RegionPtr clip,
                    void *data, DrawablePtr draw)
{
    const struct video_port *port = data;
    const struct poulsback_video_put put = {src_x, src_y, src_w, src_h, drw_x, drw_y, drw_w, drw_h};
    return put_frame(scrn, data, &put, image, buf, width, height,
                     port->bt709 ? SGX535_RENDER_BT709 : SGX535_RENDER_BT601, clip, draw);
}

int poulsback_video_fallback_put(ScrnInfoPtr scrn, const struct poulsback_video_put *p, int image,
                                 unsigned char *buf, short width, short height, Bool bt709,
                                 RegionPtr clip, DrawablePtr draw)
{
    return put_frame(scrn, &pb_of(scrn)->video->fallback, p, image, buf, width, height,
                     bt709 ? SGX535_RENDER_BT709 : SGX535_RENDER_BT601, clip, draw);
}

/* xf86's Xv layer stops only ports whose video is overlaid, so nothing calls this for the textured
 * adaptor, and CloseScreen frees the BOs. */
static void StopVideo(ScrnInfoPtr scrn, void *data, Bool Exit)
{
    if (Exit)
        free_planes(data);
}

static int SetPortAttribute(ScrnInfoPtr scrn, Atom attribute, INT32 value, void *data)
{
    struct video_port *port = data;
    if (attribute != xv_iturbt_709)
        return BadMatch;
    port->bt709 = value != 0;
    return Success;
}

static int GetPortAttribute(ScrnInfoPtr scrn, Atom attribute, INT32 *value, void *data)
{
    const struct video_port *port = data;
    if (attribute != xv_iturbt_709)
        return BadMatch;
    *value = port->bt709;
    return Success;
}

void poulsback_video_query_best_size(ScrnInfoPtr scrn, Bool motion, short vid_w, short vid_h,
                                     short drw_w, short drw_h, unsigned int *p_w, unsigned int *p_h,
                                     void *data)
{
    *p_w = (unsigned short)drw_w;
    *p_h = (unsigned short)drw_h;
}

void poulsback_video_screen_init(ScreenPtr screen, struct poulsback *pb)
{
    static XF86VideoEncodingRec encoding = {
        0, "XV_IMAGE", POULSBACK_VIDEO_MAX_DIM, POULSBACK_VIDEO_MAX_DIM, {1, 1}};
    static XF86VideoFormatRec format = {24, TrueColor};
    static XF86ImageRec images[] = {XVIMAGE_YV12, XVIMAGE_I420, XVIMAGE_YUY2, XVIMAGE_UYVY,
                                    XVIMAGE_NV12};
    static XF86AttributeRec attribute = {XvSettable | XvGettable, 0, 1, "XV_ITURBT_709"};
    struct poulsback_video *video = calloc(1, sizeof(*video));
    DevUnion ports[VIDEO_PORTS];
    XF86VideoAdaptorRec adaptor = {.type = XvInputMask | XvImageMask | XvWindowMask,
                                   .name = "Poulsback Textured Video",
                                   .nEncodings = 1,
                                   .pEncodings = &encoding,
                                   .nFormats = 1,
                                   .pFormats = &format,
                                   .nPorts = VIDEO_PORTS,
                                   .pPortPrivates = ports,
                                   .nAttributes = 1,
                                   .pAttributes = &attribute,
                                   .nImages = sizeof(images) / sizeof(images[0]),
                                   .pImages = images,
                                   .StopVideo = StopVideo,
                                   .SetPortAttribute = SetPortAttribute,
                                   .GetPortAttribute = GetPortAttribute,
                                   .QueryBestSize = poulsback_video_query_best_size,
                                   .PutImage = PutImage,
                                   .QueryImageAttributes = QueryImageAttributes};
    XF86VideoAdaptorRec overlay;
    XF86VideoAdaptorPtr list[2];
    int count = 0;
    if (!video)
        return;
    for (unsigned i = 0; i < VIDEO_PORTS; i++)
        ports[i].ptr = &video->port[i];
    xv_iturbt_709 = MakeAtom("XV_ITURBT_709", strlen("XV_ITURBT_709"), TRUE);
    /* The overlay adaptor first: players take the first adaptor that has their image. */
    video->overlay = poulsback_xv_overlay_init(screen, pb, &overlay);
    if (video->overlay)
        list[count++] = &overlay;
    list[count++] = &adaptor;
    /* The overlay's fallback calls PutImage through pb->video. */
    pb->video = video;
    if (!xf86XVScreenInit(screen, list, count)) {
        xf86Msg(X_INFO,
                "%s: Xv: no adaptor (xf86XVScreenInit refused: no Xv in the server, "
                "no depth-24 TrueColor visual or no memory)\n",
                POULSBACK_NAME);
        poulsback_xv_overlay_close(pb, video->overlay);
        pb->video = NULL;
        free(video);
        return;
    }
}

void poulsback_video_forget(struct poulsback *pb, struct poulsback_pixmap *priv)
{
    if (pb->video && pb->video->overlay)
        poulsback_xv_overlay_forget(pb->video->overlay, priv);
}

void poulsback_video_display_change(struct poulsback *pb)
{
    if (pb->video)
        poulsback_xv_overlay_display_change(pb->video->overlay);
}

void poulsback_video_enter_vt(struct poulsback *pb)
{
    if (pb->video)
        poulsback_xv_overlay_enter_vt(pb->video->overlay);
}

void poulsback_video_close(struct poulsback *pb)
{
    struct poulsback_video *video = pb->video;
    if (!video)
        return;
    poulsback_xv_overlay_close(pb, video->overlay);
    /* The pixmaps themselves can no longer be destroyed; their BOs go here. */
    for (unsigned i = 0; i <= VIDEO_PORTS; i++) {
        struct video_port *port = i < VIDEO_PORTS ? &video->port[i] : &video->fallback;
        for (unsigned k = 0; k < POULSBACK_VIDEO_PLANES; k++)
            if (port->priv[k])
                poulsback_pixmap_release_bo(pb, port->priv[k]);
        for (unsigned t = 0; t < VIDEO_TILES; t++)
            if (port->stage_priv[t])
                poulsback_pixmap_release_bo(pb, port->stage_priv[t]);
    }
    xf86Msg(X_INFO, "%s: Xv: %lu jobs, %lu quads, %lu refused\n", POULSBACK_NAME, video->jobs,
            video->quads, video->refused);
    free(video);
    pb->video = NULL;
}
