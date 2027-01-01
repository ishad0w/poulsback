// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The textured Xv adaptor's PutImage (src/xorg/poulsback_video.c) on X server stand-ins
 * (xorg-mocks), the Render job path a recorder (the quads, their target and the planes'
 * pixmaps), pixmaps as host memory and X's CopyArea a recorder.
 * - A target within the 3D core's 2048 x 2048 gets the quads directly, in its own pixels.
 * - A wider one (an extended screen's 3200x1080 front, a window across its two CRTCs) is drawn
 *   into a staging pixmap of the clip's extents and copied into place box by box; the staging
 *   pixmap is kept for the next frame of that size. A window wider than 2048 is drawn in tiles
 *   of at most 2048, each into a staging pixmap of its own, and copied to its place only once
 *   every tile is drawn: a refused tile leaves the drawable as it was.
 * - NV12 (this adaptor's ports and the overlay adaptor's fallback port) goes to the GPU as it is: Y
 *   and the interleaved chroma as two 8-bit pixmaps, the chroma half as tall, the NV12 source.
 * - A draw the GPU refuses is BadAlloc and counted, staged or not.
 * CPU only. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "poulsback_video.c"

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

static struct poulsback model_pb = {.accel = TRUE};
static ScreenRec model_screen;
static ScrnInfoRec model_scrn = {.driverPrivate = &model_pb, .pScreen = &model_screen};

/* Pixmaps in host memory: a BO pixmap's driver private with its map, the rows 32-texel aligned. */
struct mock_pixmap {
    PixmapRec pixmap;
    struct poulsback_pixmap priv;
};
static int created, released, destroyed;
/* The next pixmaps get no BO. */
static Bool no_bo;
static PixmapPtr create_pixmap(ScreenPtr screen, int width, int height, int depth, unsigned hint)
{
    struct mock_pixmap *m = calloc(1, sizeof(*m));
    const int bpp = depth == 8 ? 8 : 32;
    CHECK(screen == &model_screen && m && !hint && width > 0 && height > 0);
    m->pixmap.drawable = (DrawableRec){.type = DRAWABLE_PIXMAP,
                                       .depth = (unsigned char)depth,
                                       .bitsPerPixel = (unsigned char)bpp,
                                       .width = (unsigned short)width,
                                       .height = (unsigned short)height,
                                       .pScreen = screen};
    m->pixmap.refcnt = 1;
    m->pixmap.devKind = ((width + 31) & ~31) * bpp / 8;
    m->priv.size = (size_t)m->pixmap.devKind * (size_t)height;
    m->priv.map = no_bo ? NULL : calloc(1, m->priv.size);
    m->priv.fd = -1;
    m->pixmap.exa_driver_priv = &m->priv;
    created++;
    return &m->pixmap;
}
void exa_pixmap_destroyed(PixmapPtr pixmap)
{
    free(((struct poulsback_pixmap *)pixmap->exa_driver_priv)->map);
    pixmap->exa_driver_priv = NULL;
    released++;
}
static Bool destroy_pixmap(PixmapPtr pixmap)
{
    CHECK(pixmap->refcnt == 1 && !pixmap->exa_driver_priv);
    free(pixmap);
    destroyed++;
    return TRUE;
}

/* The screen's front and the window on it. */
static PixmapRec screen_pixmap = {
    .drawable = {
        .type = DRAWABLE_PIXMAP, .depth = 24, .bitsPerPixel = 32, .pScreen = &model_screen}};
static WindowRec window = {
    .drawable = {.type = DRAWABLE_WINDOW, .depth = 24, .pScreen = &model_screen}};
static PixmapPtr get_window_pixmap(WindowPtr w)
{
    CHECK(w == &window);
    return &screen_pixmap;
}
static ScreenRec model_screen = {.GetWindowPixmap = get_window_pixmap,
                                 .CreatePixmap = create_pixmap,
                                 .DestroyPixmap = destroy_pixmap};
void *exaGetPixmapDriverPrivate(PixmapPtr pixmap)
{
    return pixmap->exa_driver_priv;
}
void *poulsback_exa_cpu_access(PixmapPtr pixmap, Bool write)
{
    void *hidden = pixmap->devPrivate.ptr;
    CHECK(write);
    pixmap->devPrivate.ptr = ((struct poulsback_pixmap *)pixmap->exa_driver_priv)->map;
    return hidden;
}
void poulsback_pixmap_release_bo(struct poulsback *pb, struct poulsback_pixmap *priv)
{
    CHECK(pb == &model_pb && priv);
}

/* The clip: one box, or the boxes a test sets. */
static BoxRec clip_boxes[4];
static int clip_count;
static RegionRec clip;
int RegionNumRects(RegionPtr region)
{
    CHECK(region == &clip);
    return clip_count;
}
BoxPtr RegionRects(RegionPtr region)
{
    CHECK(region == &clip);
    return clip_boxes;
}
BoxPtr RegionExtents(RegionPtr region)
{
    CHECK(region == &clip);
    return &region->extents;
}
static void set_clip(int count, const BoxRec *boxes)
{
    clip_count = count;
    memcpy(clip_boxes, boxes, (size_t)count * sizeof(*boxes));
    clip.extents = boxes[0];
    for (int i = 1; i < count; i++) {
        clip.extents.x1 = (short)min(clip.extents.x1, boxes[i].x1);
        clip.extents.y1 = (short)min(clip.extents.y1, boxes[i].y1);
        clip.extents.x2 = (short)max(clip.extents.x2, boxes[i].x2);
        clip.extents.y2 = (short)max(clip.extents.y2, boxes[i].y2);
    }
}
static int damaged;
void DamageDamageRegion(DrawablePtr drawable, RegionPtr region)
{
    CHECK(drawable == &window.drawable && region == &clip);
    damaged++;
}

/* The Render job path: each call's source, planes, target and quads; REFUSE draws none. */
static struct render_call {
    uint8_t source, matrix;
    PixmapPtr planes[POULSBACK_VIDEO_PLANES], target;
    struct poulsback_video_quad quad[4];
    uint32_t count;
    int seq;
} calls[4];
static int call_count, seq;
static Bool gpu_refuses;
static int refuse_call; /* the call (1-based) the GPU refuses; 0: none */
uint32_t poulsback_render_video(struct poulsback *pb, uint8_t source, uint8_t matrix,
                                PixmapPtr const planes[POULSBACK_VIDEO_PLANES], PixmapPtr target,
                                const struct poulsback_video_quad *quad, uint32_t count,
                                unsigned long *jobs)
{
    struct render_call *c = &calls[call_count++];
    CHECK(pb == &model_pb && call_count <= 4 && count <= 4);
    /* The 3D core's target limit. */
    CHECK(target->drawable.width <= 2048 && target->drawable.height <= 2048);
    c->source = source;
    c->matrix = matrix;
    memcpy(c->planes, planes, sizeof(c->planes));
    c->target = target;
    memcpy(c->quad, quad, count * sizeof(*quad));
    c->count = count;
    c->seq = ++seq;
    if (gpu_refuses || call_count == refuse_call)
        return 0;
    ++*jobs;
    return count;
}

/* X's CopyArea through a scratch GC: each copy's source, destination and rectangles. */
static struct copy {
    DrawablePtr src, dst;
    int sx, sy, w, h, dx, dy, seq;
} copies[8];
static int copy_count, gcs;
static RegionPtr copy_area(DrawablePtr src, DrawablePtr dst, GCPtr gc, int sx, int sy, int w, int h,
                           int dx, int dy)
{
    CHECK(copy_count < 8 && gc);
    copies[copy_count++] = (struct copy){src, dst, sx, sy, w, h, dx, dy, ++seq};
    return NULL;
}
static GCOps gc_ops = {.CopyArea = copy_area};
static GCRec scratch_gc = {.ops = &gc_ops};
GCPtr GetScratchGC(unsigned depth, ScreenPtr screen)
{
    CHECK(depth == 24 && screen == &model_screen && !gcs);
    gcs++;
    return &scratch_gc;
}
void ValidateGC(DrawablePtr drawable, GCPtr gc)
{
    CHECK(drawable == &screen_pixmap.drawable && gc == &scratch_gc && gcs == 1);
}
void FreeScratchGC(GCPtr gc)
{
    CHECK(gc == &scratch_gc && gcs == 1);
    gcs--;
}

/* The adaptor list X takes: the textured adaptor alone (no overlay plane here). */
static XF86VideoAdaptorRec adaptor;
static DevUnion ports[2];
Bool xf86XVScreenInit(ScreenPtr screen, XF86VideoAdaptorPtr *adaptors, int num)
{
    CHECK(screen == &model_screen && num == 1);
    adaptor = *adaptors[0];
    memcpy(ports, adaptor.pPortPrivates, sizeof(ports));
    adaptor.pPortPrivates = ports;
    return TRUE;
}
struct poulsback_xv_overlay *poulsback_xv_overlay_init(ScreenPtr screen, struct poulsback *pb,
                                                       XF86VideoAdaptorPtr out)
{
    return NULL;
}
void poulsback_xv_overlay_close(struct poulsback *pb, struct poulsback_xv_overlay *ov)
{
    CHECK(!ov);
}
void poulsback_xv_overlay_forget(struct poulsback_xv_overlay *ov, struct poulsback_pixmap *priv)
{
    UNREACHED();
}
void poulsback_xv_overlay_enter_vt(struct poulsback_xv_overlay *ov)
{
    UNREACHED();
}
void poulsback_xv_overlay_display_change(struct poulsback_xv_overlay *ov)
{
    UNREACHED();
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

static unsigned char frame[2048 * 2048 * 2];

/* The screen at WIDTH x HEIGHT, the counters cleared. */
static void screen_of(int width, int height)
{
    screen_pixmap.drawable.width = (unsigned short)width;
    screen_pixmap.drawable.height = (unsigned short)height;
    call_count = copy_count = damaged = 0;
    memset(calls, 0, sizeof(calls));
}

/* PutImage of a whole WIDTH x HEIGHT FOURCC frame to W x H at X,Y on PORT, clipped to that box
 * unless the test set the clip. */
static int put_on(void *port, int fourcc, short width, short height, int x, int y, int w, int h,
                  Bool own_clip)
{
    if (!own_clip)
        set_clip(1, &(BoxRec){(short)x, (short)y, (short)(x + w), (short)(y + h)});
    return adaptor.PutImage(&model_scrn, 0, 0, (short)x, (short)y, width, height, (short)w,
                            (short)h, fourcc, frame, width, height, FALSE, &clip, port,
                            &window.drawable);
}

/* A 1920x1080 screen: the quads go straight onto the front. */
static void test_direct(void)
{
    screen_of(1920, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_YV12, 720, 480, 100, 50, 720, 480, FALSE) == Success);
    CHECK(call_count == 1 && calls[0].target == &screen_pixmap && calls[0].count == 1);
    CHECK(calls[0].source == SGX535_RENDER_YUV_PLANAR && calls[0].planes[2] != NULL);
    CHECK(calls[0].matrix == SGX535_RENDER_BT601);
    CHECK(calls[0].quad[0].x == 100 && calls[0].quad[0].y == 50 && calls[0].quad[0].width == 720);
    CHECK(!copy_count && damaged == 1);
}

/* An extended 3200x1080 screen: a window across its CRTCs (960..1600) is drawn into a 640x360
 * staging pixmap and copied into place; the next frame reuses that pixmap. Two boxes go into one
 * staging pixmap of their extents. */
static void test_staged(void)
{
    const int made = created;
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 960, 100, 640, 360, FALSE) == Success);
    CHECK(call_count == 1 && calls[0].target != &screen_pixmap && calls[0].count == 1);
    PixmapPtr stage = calls[0].target;
    CHECK(stage->drawable.width == 640 && stage->drawable.height == 360);
    CHECK(stage->drawable.depth == 24 && created == made + 4);
    CHECK(calls[0].quad[0].x == 0 && calls[0].quad[0].y == 0 && calls[0].quad[0].width == 640);
    CHECK(calls[0].quad[0].tc[0][0] == 0.0f && calls[0].quad[0].tc[1][0] == 640.0f);
    CHECK(copy_count == 1 && copies[0].src == &stage->drawable);
    CHECK(copies[0].dst == &screen_pixmap.drawable && copies[0].sx == 0 && copies[0].sy == 0);
    CHECK(copies[0].w == 640 && copies[0].h == 360 && copies[0].dx == 960 && copies[0].dy == 100);
    CHECK(damaged == 1 && !gcs);
    /* The next frame: the same staging pixmap, nothing made. */
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 960, 100, 640, 360, FALSE) == Success);
    CHECK(calls[0].target == stage && created == made + 4 && copy_count == 1);
    /* Two boxes (a window partly covered): one staging pixmap of their extents, two copies. */
    screen_of(3200, 1080);
    const BoxRec two[2] = {{960, 100, 1600, 200}, {960, 300, 1200, 460}};
    set_clip(2, two);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 960, 100, 640, 360, TRUE) == Success);
    CHECK(call_count == 1 && calls[0].count == 2 && calls[0].target == stage);
    CHECK(calls[0].quad[1].x == 0 && calls[0].quad[1].y == 200 && calls[0].quad[1].width == 240);
    CHECK(copy_count == 2 && copies[1].sx == 0 && copies[1].sy == 200 && copies[1].w == 240);
    CHECK(copies[1].h == 160 && copies[1].dx == 960 && copies[1].dy == 300);
}

/* A 3000-wide window on a 4000x200 screen: two tiles (2048 and 952 wide), each drawn into a
 * staging pixmap of its own size, both drawn before either is copied to its place. */
static void test_tiles(void)
{
    screen_of(4000, 200);
    CHECK(put_on(ports[1].ptr, FOURCC_YUY2, 1500, 100, 0, 50, 3000, 100, FALSE) == Success);
    CHECK(call_count == 2 && calls[0].target != calls[1].target);
    CHECK(calls[0].target->drawable.width == 2048 && calls[0].target->drawable.height == 100);
    CHECK(calls[1].target->drawable.width == 952 && calls[1].target->drawable.height == 100);
    CHECK(calls[0].quad[0].width == 2048 && calls[1].quad[0].width == 952);
    CHECK(copies[0].src == &calls[0].target->drawable);
    CHECK(copies[1].src == &calls[1].target->drawable && copies[0].seq > calls[1].seq);
    CHECK(calls[1].quad[0].x == 0 && calls[0].source == SGX535_RENDER_YUV_YUY2);
    /* Tile two starts at destination x 2048, source x 1024 (texel 512). */
    CHECK(calls[1].quad[0].tc[0][0] == 512.0f);
    CHECK(copy_count == 2 && copies[0].dx == 0 && copies[0].w == 2048 && copies[1].dx == 2048);
    CHECK(copies[1].w == 952 && copies[1].sx == 0 && copies[1].dy == 50 && damaged == 1);
}

/* NV12 on the fallback port and on one of the adaptor's: Y and the interleaved chroma as two 8-bit
 * pixmaps, the GPU's NV12 source, the chroma rows copied as they are. */
static void test_nv12(void)
{
    const struct poulsback_video_put p = {0, 0, 640, 360, 100, 100, 640, 360};
    screen_of(1920, 1080);
    for (int i = 0; i < 640 * 360 * 3 / 2; i++)
        frame[i] = (unsigned char)(i * 13 + 5);
    set_clip(1, &(BoxRec){100, 100, 740, 460});
    CHECK(poulsback_video_fallback_put(&model_scrn, &p, FOURCC_NV12, frame, 640, 360, FALSE, &clip,
                                       &window.drawable) == Success);
    CHECK(call_count == 1 && calls[0].source == SGX535_RENDER_YUV_NV12 && !calls[0].planes[2]);
    CHECK(calls[0].matrix == SGX535_RENDER_BT601);
    PixmapPtr y = calls[0].planes[0], uv = calls[0].planes[1];
    CHECK(y->drawable.width == 640 && y->drawable.height == 360 && y->drawable.depth == 8);
    CHECK(uv->drawable.width == 640 && uv->drawable.height == 180 && uv->drawable.depth == 8);
    const unsigned char *chroma = ((struct poulsback_pixmap *)uv->exa_driver_priv)->map;
    CHECK(!memcmp(chroma, frame + 640 * 360, 640));
    CHECK(!memcmp(chroma + uv->devKind * 179, frame + 640 * 360 + 640 * 179, 640));
    CHECK(calls[0].quad[0].tc[1][0] == 640.0f && calls[0].quad[0].tc[1][1] == 360.0f);
    /* a player's own NV12 image on a port of the adaptor */
    screen_of(1920, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_NV12, 640, 360, 100, 100, 640, 360, FALSE) == Success);
    CHECK(call_count == 1 && calls[0].source == SGX535_RENDER_YUV_NV12 && !calls[0].planes[2]);
}

/* A BT.709 frame on the fallback port (the overlay's read-back of a BT.709 VA surface) keeps its
 * matrix, drawn directly and staged; Xv's own images are BT.601 by default, staged too. */
static void test_bt709_fallback(void)
{
    const struct poulsback_video_put p = {0, 0, 640, 360, 100, 100, 640, 360};
    const struct poulsback_video_put wide = {0, 0, 640, 360, 960, 100, 640, 360};
    screen_of(1920, 1080);
    set_clip(1, &(BoxRec){100, 100, 740, 460});
    CHECK(poulsback_video_fallback_put(&model_scrn, &p, FOURCC_NV12, frame, 640, 360, TRUE, &clip,
                                       &window.drawable) == Success);
    CHECK(call_count == 1 && calls[0].target == &screen_pixmap);
    CHECK(calls[0].source == SGX535_RENDER_YUV_NV12 && calls[0].matrix == SGX535_RENDER_BT709);
    screen_of(3200, 1080);
    set_clip(1, &(BoxRec){960, 100, 1600, 460});
    CHECK(poulsback_video_fallback_put(&model_scrn, &wide, FOURCC_NV12, frame, 640, 360, TRUE,
                                       &clip, &window.drawable) == Success);
    CHECK(call_count == 1 && calls[0].target != &screen_pixmap && copy_count == 1);
    CHECK(calls[0].matrix == SGX535_RENDER_BT709);
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 960, 100, 640, 360, FALSE) == Success);
    CHECK(call_count == 1 && calls[0].target != &screen_pixmap);
    CHECK(calls[0].matrix == SGX535_RENDER_BT601);
}

Atom MakeAtom(const char *name, unsigned len, Bool create)
{
    CHECK(create && len == 13 && !strcmp(name, "XV_ITURBT_709"));
    return 77;
}

/* XV_ITURBT_709 chooses the matrix of its own port's images, direct and staged; the other port and
 * the hidden one keep theirs; no other attribute is taken. */
static void test_port_matrix(void)
{
    const struct poulsback_video_put p = {0, 0, 640, 360, 100, 100, 640, 360};
    INT32 value = 5;
    CHECK(adaptor.nAttributes == 1 && !strcmp(adaptor.pAttributes[0].name, "XV_ITURBT_709"));
    CHECK(adaptor.pAttributes[0].flags == (XvSettable | XvGettable));
    CHECK(!adaptor.pAttributes[0].min_value && adaptor.pAttributes[0].max_value == 1);
    CHECK(adaptor.GetPortAttribute(&model_scrn, 77, &value, ports[0].ptr) == Success && !value);
    CHECK(adaptor.SetPortAttribute(&model_scrn, 77, 1, ports[0].ptr) == Success);
    CHECK(adaptor.GetPortAttribute(&model_scrn, 77, &value, ports[0].ptr) == Success && value == 1);
    CHECK(adaptor.GetPortAttribute(&model_scrn, 77, &value, ports[1].ptr) == Success && !value);
    CHECK(adaptor.SetPortAttribute(&model_scrn, 78, 1, ports[0].ptr) == BadMatch);
    CHECK(adaptor.GetPortAttribute(&model_scrn, 78, &value, ports[0].ptr) == BadMatch);
    screen_of(1920, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_YV12, 720, 480, 100, 50, 720, 480, FALSE) == Success);
    CHECK(put_on(ports[1].ptr, FOURCC_YV12, 720, 480, 100, 50, 720, 480, FALSE) == Success);
    set_clip(1, &(BoxRec){100, 100, 740, 460});
    CHECK(poulsback_video_fallback_put(&model_scrn, &p, FOURCC_NV12, frame, 640, 360, FALSE, &clip,
                                       &window.drawable) == Success);
    CHECK(call_count == 3 && calls[0].matrix == SGX535_RENDER_BT709);
    CHECK(calls[1].matrix == SGX535_RENDER_BT601 && calls[2].matrix == SGX535_RENDER_BT601);
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 960, 100, 640, 360, FALSE) == Success);
    CHECK(copy_count == 1 && calls[0].matrix == SGX535_RENDER_BT709);
    CHECK(adaptor.SetPortAttribute(&model_scrn, 77, 0, ports[0].ptr) == Success);
    screen_of(1920, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_YUY2, 720, 480, 100, 50, 720, 480, FALSE) == Success);
    CHECK(calls[0].matrix == SGX535_RENDER_BT601);
}

/* A later tile refused: nothing reaches the drawable (no CopyArea, no damage), the scratch GC is
 * never taken, and the next frame of that size draws and copies every tile once with the same
 * staging pixmaps. */
static void test_tile_failure_before_drawable_publication(void)
{
    screen_of(4000, 200);
    refuse_call = 2;
    CHECK(put_on(ports[1].ptr, FOURCC_YUY2, 1500, 100, 0, 50, 3000, 100, FALSE) == BadAlloc);
    CHECK(call_count == 2 && !copy_count && !damaged && !gcs);
    refuse_call = 0;
    PixmapPtr first = calls[0].target, second = calls[1].target;
    const int made = created;
    screen_of(4000, 200);
    CHECK(put_on(ports[1].ptr, FOURCC_YUY2, 1500, 100, 0, 50, 3000, 100, FALSE) == Success);
    CHECK(call_count == 2 && calls[0].target == first && calls[1].target == second);
    CHECK(created == made && copy_count == 2 && damaged == 1 && !gcs);
    CHECK(copies[0].dx == 0 && copies[0].w == 2048 && copies[1].dx == 2048 && copies[1].w == 952);
    /* Four tiles of a 3000x3000 clip, the last refused: none copied. */
    screen_of(4000, 4000);
    refuse_call = 4;
    CHECK(put_on(ports[1].ptr, FOURCC_YUY2, 1500, 100, 0, 0, 3000, 3000, FALSE) == BadAlloc);
    CHECK(call_count == 4 && !copy_count && !damaged && !gcs);
    refuse_call = 0;
    screen_of(4000, 4000);
    CHECK(put_on(ports[1].ptr, FOURCC_YUY2, 1500, 100, 0, 0, 3000, 3000, FALSE) == Success);
    CHECK(call_count == 4 && copy_count == 4 && damaged == 1);
    CHECK(calls[3].target->drawable.width == 952 && calls[3].target->drawable.height == 952);
}

/* A video's new size, a staging pixmap's new size and a pixmap without a BO: every pixmap the port
 * gives up releases its buffer. */
static void test_replaced_pixmaps_release_buffers(void)
{
    StopVideo(&model_scrn, ports[0].ptr, TRUE);
    CHECK(released == destroyed);
    const int kept = created - released;
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 960, 100, 640, 360, FALSE) == Success);
    CHECK(created - released == kept + 4); /* three planes and the staging pixmap */
    int before = released;
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 960, 100, 320, 180, FALSE) == Success);
    CHECK(released == before + 1 && created - released == kept + 4);
    before = released;
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 320, 180, 960, 100, 320, 180, FALSE) == Success);
    CHECK(released == before + 4 && created - released == kept + 4);
    no_bo = TRUE;
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 320, 180, 960, 100, 640, 360, FALSE) == BadAlloc);
    CHECK(created - released == kept + 3); /* the old staging pixmap and the new one went */
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 960, 100, 640, 360, FALSE) == BadAlloc);
    CHECK(created - released == kept && released == destroyed);
    no_bo = FALSE;
}

/* The GPU refuses: BadAlloc and counted, directly or staged; the staged copy is not made. */
static void test_refused(void)
{
    gpu_refuses = TRUE;
    screen_of(1920, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 100, 100, 640, 360, FALSE) == BadAlloc);
    screen_of(3200, 1080);
    CHECK(put_on(ports[0].ptr, FOURCC_I420, 640, 360, 960, 100, 640, 360, FALSE) == BadAlloc);
    CHECK(call_count == 1 && !copy_count && !damaged && !gcs);
    gpu_refuses = FALSE;
    poulsback_video_close(&model_pb);
    /* Two here, two refused tile frames and two frames without a BO. */
    CHECK(strstr(logged, ", 6 refused") != NULL && !model_pb.video);
}

int main(void)
{
    poulsback_video_screen_init(&model_screen, &model_pb);
    CHECK(model_pb.video && adaptor.nPorts == 2 && adaptor.nImages == 5 &&
          adaptor.pImages[4].id == FOURCC_NV12);
    test_direct();
    test_staged();
    test_tiles();
    test_tile_failure_before_drawable_publication();
    test_nv12();
    test_bt709_fallback();
    test_port_matrix();
    test_replaced_pixmaps_release_buffers();
    test_refused();
    printf("PASS: DDX textured Xv direct, staged past the 3D target limit, tiles and NV12 (%lu "
           "checks)\n",
           checks);
    return 0;
}
