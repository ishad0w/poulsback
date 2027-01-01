// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* EXA in driver-pixmap mode: pixmap storage, CPU access and the jobs of X's fills and copies
 * (docs/internals/xorg.md#bo-pixmaps-and-exa; which route draws what:
 * docs/internals/mesa/index.md).
 *
 * An operation joins the open job, which is submitted before the CPU touches a BO it names, before
 * X sleeps and before any reply or event reaches a client: no client may learn of an operation
 * whose job is not submitted. */
#include "poulsback_drv.h"
#include "poulsback_copy.h"
#include "poulsback_render.h"
#include "poulsback_render_route.h"
#include "poulsback_render_tile.h"
#include "../../include/uapi/poulsback/poulsback_bo_uapi.h"
#include "../../include/uapi/poulsback/poulsback_exec_uapi.h"
#include "dix.h"
#include "exa.h"
#include "fb.h"
#include "fbrop.h"
#include "gcstruct.h"
#include "misyncstr.h"
#include "servermd.h"
#include "xf86Crtc.h"
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <errno.h>
#include <fcntl.h>
#include <pixman.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>

/* Counters for the exit log. unsynced: CPU accesses that could not wait for their fences; blocked:
 * waits that needed a SYNC; own_waits: on X's own BOs. */
static unsigned long unsynced, unexported, waits, blocked, own_waits;
static unsigned long jobs, job_ops, retried_jobs, refused_ops, capacity_ops, unaccelerated_ops,
    downloads, staged_downloads, stipple_fills, promotions, demotions;
static uint64_t demote_us_total, demote_us_max;
/* taken and declined count what Prepare answered; a taken operation can still be drawn by fb.
 * Accesses count per pixmap, the DDX's own CPU paths included. */
static unsigned long solid_taken, solid_declined, solid_rects, copy_taken, copy_declined,
    copy_rects, access_reads, access_writes;
/* dropped: nothing ever had to draw it. */
static unsigned long fills_postponed, fills_dropped;
static unsigned long cpu_copies, cpu_puts, cpu_wholes, cpu_flips, cpu_regions;

/* The open 2D job, one surface per pixmap. It keeps each pixmap's driver private, since X frees
 * EXA's privates before CloseScreen. */
static struct {
    struct poulsback_submit_bo bos[POULSBACK_2D_MAX_BOS];
    struct poulsback_2d_surface surfaces[POULSBACK_2D_MAX_SURFACES];
    PixmapPtr pixmaps[POULSBACK_2D_MAX_SURFACES];
    struct poulsback_pixmap *privs[POULSBACK_2D_MAX_SURFACES];
    struct poulsback_2d_op ops[POULSBACK_2D_MAX_OPS];
    uint32_t bo_count, surface_count, op_count;
    uint64_t pixels;
} job;

/* The operation between Prepare and Done. A planemask fill is two: GXand, then GXxor. */
static struct {
    PixmapPtr src, dst;
    uint32_t src_surface, dst_surface;
    int alu;
    Bool masked;
    uint32_t pixel[2];
    Bool cpu;   /* a copy the CPU makes: no job, no surfaces */
    Bool small; /* so until its rectangles together are the 3D core's, which begins the operation */
    uint64_t px;
    BoxRec box; /* the target's pixels between them */
} op;

static ScrnInfoPtr exa_scrn;

static void *CreatePixmap2(ScreenPtr screen, int width, int height, int depth, int usage_hint,
                           int bpp, int *pitch)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(screen));
    struct poulsback_pixmap *priv = calloc(1, sizeof(*priv));
    if (!priv)
        return NULL;
    priv->fd = -1;
    *pitch = 0;
    /* EXA calls PrepareComposite only for pixmaps with a BO, so small sources and masks get one
     * too. Not a glyph picture: EXA copies it into its glyph cache, and one over 32 pixels, used
     * directly as a mask, is drawn by fb. */
    if (pb->accel && usage_hint != CREATE_PIXMAP_USAGE_GLYPH_PICTURE &&
        ((bpp == 32 && (depth == 24 || depth == 32)) || (bpp == 8 && depth == 8)) && width > 0 &&
        width <= (int)POULSBACK_2D_MAX_WIDTH_32BPP && height > 0 &&
        height <= (int)POULSBACK_2D_MAX_DIM) {
        size_t stride = (((size_t)width + 31) & ~(size_t)31) * (size_t)(bpp / 8);
        if (poulsback_pixmap_create_bo(pb, priv, stride * (size_t)height, 0)) {
            *pitch = (int)stride;
            return priv;
        }
    }
    if (width > 0 && height > 0 && bpp > 0) {
        size_t stride = (((size_t)width * (size_t)bpp + FB_MASK) >> FB_SHIFT) * sizeof(FbBits);
        priv->sys = malloc(stride * (size_t)height);
        if (!priv->sys) {
            free(priv);
            return NULL;
        }
        *pitch = (int)stride;
    }
    return priv;
}

/* The pixmap whose pixels the GetImage staging copy holds. */
static struct poulsback_pixmap *staged;

static void DestroyPixmap(ScreenPtr screen, void *driver_priv)
{
    struct poulsback_pixmap *priv = driver_priv;
    if (staged == priv) /* a new pixmap's record may take its address */
        staged = NULL;
    if (priv->queued)
        poulsback_exa_flush(pb_of(xf86ScreenToScrn(screen)));
    fills_dropped += priv->fill_pending != FALSE;
    if (priv->map && !priv->front)
        poulsback_pixmap_recycle_bo(pb_of(xf86ScreenToScrn(screen)), priv);
    else if (priv->fd >= 0)
        close(priv->fd);
    free(priv->sys);
    free(priv);
}

/* With its system memory as the pixel pointer EXA treats a pixmap as not offscreen and never calls
 * PrepareAccess for it. A BO pixmap's pointer is set by PrepareAccess only. */
static Bool ModifyPixmapHeader(PixmapPtr pixmap, int width, int height, int depth, int bpp,
                               int devKind, void *data)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    poulsback_exa_settle(pixmap); /* at the size it was filled */
    if (priv)
        priv->opaque = FALSE;
    if (!data && priv && priv->sys)
        data = priv->sys;
    return miModifyPixmapHeader(pixmap, width, height, depth, bpp, devKind, data);
}

static void fill_box(PixmapPtr pixmap, struct poulsback_pixmap *priv, int x1, int y1, int x2,
                     int y2)
{
    const int stride = pixmap->devKind / (int)sizeof(uint32_t);
    if (x1 >= x2 || y1 >= y2 ||
        poulsback_fill_rows((uint32_t *)priv->map + (ptrdiff_t)y1 * stride + x1, pixmap->devKind,
                            (size_t)(x2 - x1), (size_t)(y2 - y1), priv->fill_pixel))
        return;
    if (!pixman_fill(priv->map, stride, 32, x1, y1, x2 - x1, y2 - y1, priv->fill_pixel))
        fbSolid((FbBits *)priv->map + (ptrdiff_t)y1 * stride, stride, x1 * 32, 32, (x2 - x1) * 32,
                y2 - y1, 0, priv->fill_pixel);
}

/* Clipped to the pixmap's present size. */
static BoxRec fill_area(PixmapPtr pixmap, const struct poulsback_pixmap *priv)
{
    const BoxRec *a = &priv->fill_area;
    return (BoxRec){max(a->x1, 0), max(a->y1, 0), min(a->x2, pixmap->drawable.width),
                    min(a->y2, pixmap->drawable.height)};
}

void poulsback_exa_settle(PixmapPtr pixmap)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    if (!priv || !priv->fill_pending)
        return;
    priv->fill_pending = FALSE;
    const BoxRec a = fill_area(pixmap, priv);
    fill_box(pixmap, priv, a.x1, a.y1, a.x2, a.y2);
}

void poulsback_exa_settle_outside(PixmapPtr pixmap, const BoxRec *box)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    if (!priv || !priv->fill_pending)
        return;
    priv->fill_pending = FALSE;
    const BoxRec a = fill_area(pixmap, priv);
    const int x1 = max(box->x1, a.x1), y1 = max(box->y1, a.y1), x2 = min(box->x2, a.x2),
              y2 = min(box->y2, a.y2);
    if (x1 >= x2 || y1 >= y2) {
        fill_box(pixmap, priv, a.x1, a.y1, a.x2, a.y2);
        return;
    }
    fills_dropped += x1 == a.x1 && y1 == a.y1 && x2 == a.x2 && y2 == a.y2;
    fill_box(pixmap, priv, a.x1, a.y1, a.x2, y1);
    fill_box(pixmap, priv, a.x1, y1, x1, y2);
    fill_box(pixmap, priv, x2, y1, a.x2, y2);
    fill_box(pixmap, priv, a.x1, y2, a.x2, a.y2);
}

void poulsback_exa_drop_fill(PixmapPtr pixmap)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    if (!priv || !priv->fill_pending)
        return;
    priv->fill_pending = FALSE;
    fills_dropped++;
}

static Bool PixmapIsOffscreen(PixmapPtr pixmap)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    return priv && priv->map;
}

void poulsback_exa_idle(struct poulsback_pixmap *priv)
{
    priv->pending = FALSE;
    if (priv->fd >= 0 && !priv->shared) {
        close(priv->fd);
        priv->fd = -1;
    }
}

/* Waits for the GPU jobs on the BO's dma-buf: its writers before a read, all of them before a
 * write. POLLOUT means that no job is left, POLLIN that the writers are done. SYNC START has no
 * END, since the dma-buf has no CPU-access hooks (kernel/gem/poulsback_bo.c). A refused wait is
 * only counted: EXA takes a failed PrepareAccess on a pinned pixmap as fatal. */
static void wait_gpu(struct poulsback_pixmap *priv, Bool write)
{
    struct dma_buf_sync sync = {DMA_BUF_SYNC_START | (write ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ)};
    struct pollfd idle = {.fd = priv->fd, .events = POLLIN | POLLOUT};
    waits++;
    own_waits += !priv->shared;
    if (poll(&idle, 1, 0) == 1 && (idle.revents & POLLOUT)) {
        poulsback_exa_idle(priv);
        return;
    }
    if (!write && (idle.revents & POLLIN))
        return;
    blocked++;
    if (!drmIoctl(priv->fd, DMA_BUF_IOCTL_SYNC, &sync)) {
        if (write)
            poulsback_exa_idle(priv);
    } else if (!unsynced++) {
        xf86Msg(X_WARNING, "%s: CPU access without fence wait: %s\n", POULSBACK_NAME,
                strerror(errno));
    }
}

/* EXA prepares a copy's source first and only counts a nested prepare of the same pixmap, so a
 * fallback copy within one pixmap reaches PrepareAccess as a read. GC copies and CopyWindow name
 * that pixmap here, for its write. */
static PixmapPtr copy_within;

static Bool PrepareAccess(PixmapPtr pixmap, int index)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    Bool write =
        index == EXA_PREPARE_DEST || index == EXA_PREPARE_AUX_DEST || pixmap == copy_within;
    if (!priv || !priv->map)
        return FALSE;
    poulsback_exa_settle(pixmap);
    if (write)
        access_writes++;
    else
        access_reads++;
    if (poulsback_exa_queued(priv))
        poulsback_exa_flush(pb_of(xf86ScreenToScrn(pixmap->drawable.pScreen)));
    if (write)
        priv->generation++;
    pixmap->devPrivate.ptr = priv->map;
    if (priv->fd >= 0 && (priv->shared || priv->pending))
        wait_gpu(priv, write);
    return TRUE;
}

static uint32_t gx(int alu, uint32_t src, uint32_t dst)
{
    return (alu & 1 ? src & dst : 0) | (alu & 2 ? src & ~dst : 0) | (alu & 4 ? ~src & dst : 0) |
           (alu & 8 ? ~src & ~dst : 0);
}

static Bool reads_dst(int alu)
{
    return alu != GXclear && alu != GXcopy && alu != GXcopyInverted && alu != GXset;
}

/* The pixmap takes over MOVED's BO; the old one goes, with its framebuffers and fd. */
static void move_to(struct poulsback *pb, struct poulsback_pixmap *priv,
                    const struct poulsback_pixmap *moved)
{
    poulsback_pixmap_recycle_bo(pb, priv);
    priv->map = moved->map;
    priv->size = moved->size;
    priv->handle = moved->handle;
    priv->gpu_va = moved->gpu_va;
    priv->flags = moved->flags;
    priv->fd = -1;
    memset(priv->fb, 0, sizeof(priv->fb));
    priv->pending = FALSE;
    priv->generation++;
}

/* For a pixmap Present asks to flip. Only X's own WB BO moves, which no client can name. The
 * scanout BO is asked for with NO_WAIT; a refusal leaves the pixmap to Present's copy, and only a
 * capacity error is asked again (poulsback_scanout_refusal). */
Bool poulsback_exa_promote_scanout(struct poulsback *pb, PixmapPtr pixmap)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    struct poulsback_pixmap moved = {.fd = -1};
    if (!pb->accel || !priv || !priv->map || priv->front || priv->flags ||
        poulsback_fb_any(priv->fb) || priv->shared || priv->listed ||
        priv->bo_class != POULSBACK_BO_CLASS_2D)
        return FALSE;
    if (!poulsback_pixmap_create_bo(pb, &moved, priv->size,
                                    POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC |
                                        POULSBACK_BO_NO_WAIT)) {
        priv->fb_refused = poulsback_scanout_refusal(errno);
        return FALSE;
    }
    if (priv->queued)
        poulsback_exa_flush(pb);
    if (priv->fd >= 0 && priv->pending)
        wait_gpu(priv, FALSE);
    poulsback_exa_settle(pixmap);
    memcpy(moved.map, priv->map, (size_t)pixmap->devKind * (size_t)pixmap->drawable.height);
    move_to(pb, priv, &moved);
    priv->promoted = TRUE;
    promotions++;
    return TRUE;
}

static Bool write_combined(const struct poulsback_pixmap *priv)
{
    return (priv->flags & POULSBACK_BO_CPU_WC) != 0;
}

/* Whether a CPU access would wait for the GPU. A client's jobs are not X's to see, so its buffer
 * always counts as busy. */
static Bool busy(struct poulsback_pixmap *priv)
{
    struct pollfd idle = {.fd = priv->fd, .events = POLLOUT};
    if (priv->pending && poll(&idle, 1, 0) == 1)
        poulsback_exa_idle(priv);
    return priv->shared || poulsback_exa_queued(priv) || priv->pending;
}

/* Whether the open job may name PIXMAP: the core that will run it, the 3D core without a 2D one,
 * reads and writes a surface of its size and pitch. */
static Bool twod(PixmapPtr pixmap)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    const struct poulsback *pb = pb_of(xf86ScreenToScrn(pixmap->drawable.pScreen));
    int stride = pixmap->devKind;
    if (!priv || !priv->map || priv->bo_class != POULSBACK_BO_CLASS_2D ||
        pixmap->drawable.bitsPerPixel != 32 ||
        (pixmap->drawable.depth != 24 && pixmap->drawable.depth != 32))
        return FALSE;
    if (!pb->twod)
        return poulsback_render_target_fits(pb->core, pixmap, priv);
    return stride > 0 && stride % POULSBACK_2D_STRIDE_ALIGN == 0 &&
           stride <= (int)POULSBACK_2D_MAX_STRIDE &&
           pixmap->drawable.width <= POULSBACK_2D_MAX_DIM &&
           pixmap->drawable.height <= POULSBACK_2D_MAX_DIM;
}

/* -1 when the job is full. Every surface is ARGB: the 2D core copies between equal formats alone,
 * and a word goes over whole, as in the job's CPU form (draw_on_cpu). */
static int surface(PixmapPtr pixmap)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    uint32_t i, bo;
    for (i = 0; i < job.surface_count; i++)
        if (job.pixmaps[i] == pixmap)
            return (int)i;
    for (bo = 0; bo < job.bo_count && job.bos[bo].handle != priv->handle; bo++)
        ;
    if (i == POULSBACK_2D_MAX_SURFACES || bo == POULSBACK_2D_MAX_BOS)
        return -1;
    poulsback_exa_settle(pixmap);
    if (bo == job.bo_count)
        job.bos[job.bo_count++] = (struct poulsback_submit_bo){priv->handle, 0};
    priv->queued = TRUE;
    job.pixmaps[i] = pixmap;
    job.privs[i] = priv;
    job.surfaces[i] = (struct poulsback_2d_surface){.bo = bo,
                                                    .stride = (uint32_t)pixmap->devKind,
                                                    .width = pixmap->drawable.width,
                                                    .height = pixmap->drawable.height,
                                                    .format = POULSBACK_2D_ARGB8888};
    job.surface_count++;
    return (int)i;
}

/* X's own pixmap and a client's re-import of it share one GEM handle, so the open job may name the
 * BO through the other pixmap. */
Bool poulsback_exa_queued(const struct poulsback_pixmap *priv)
{
    if (priv->queued)
        return TRUE;
    for (uint32_t bo = 0; priv->listed && bo < job.bo_count; bo++)
        if (job.bos[bo].handle == priv->handle)
            return TRUE;
    return FALSE;
}

/* The dma-buf is X's only way to wait for a BO's jobs (the UAPI has no wait by handle), so a BO has
 * one before a job that names it is submitted. X's own BO gives it back once found idle. Nothing
 * looks for idle BOs, so a drawn pixmap keeps its fd until X next touches or frees it. On an error
 * (EMFILE) the job must not reach the GPU: the caller draws it on the CPU. */
int poulsback_exa_export(struct poulsback *pb, struct poulsback_pixmap *priv)
{
    if (priv->fd >= 0 ||
        !drmPrimeHandleToFD(pb->fd, priv->handle, DRM_CLOEXEC | DRM_RDWR, &priv->fd))
        return 0;
    const int err = errno ? errno : EMFILE;
    priv->fd = -1;
    if (!unexported++)
        xf86Msg(X_WARNING, "%s: no dma-buf for a GPU job's BO (%s): the job is drawn by fb\n",
                POULSBACK_NAME, strerror(err));
    return err;
}

static FbBits *row(uint32_t i, int y)
{
    return (FbBits *)(void *)((char *)job.privs[i]->map + (size_t)y * job.surfaces[i].stride);
}

static pixman_image_t *image(uint32_t i)
{
    const struct poulsback_2d_surface *s = &job.surfaces[i];
    return pixman_image_create_bits_no_clear(
        s->format == POULSBACK_2D_ARGB8888 ? PIXMAN_a8r8g8b8 : PIXMAN_x8r8g8b8, (int)s->width,
        (int)s->height, job.privs[i]->map, (int)s->stride);
}

/* An Over or a turned copy by pixman. Without memory for its images nothing is drawn, as fb draws
 * nothing then. */
static void transfer_on_cpu(const struct poulsback_2d_op *o)
{
    const Bool over = o->kind == POULSBACK_2D_OVER;
    const int w = (int)o->rect.width, h = (int)o->rect.height;
    pixman_image_t *from = image(o->src), *to = image(o->dst);
    pixman_transform_t t;
    pixman_transform_init_identity(&t);
    if (o->flags) { /* at (0, 0) of the turned rectangle, its source pixel */
        t.matrix[0][0] = t.matrix[1][1] = -pixman_fixed_1;
        t.matrix[0][2] = pixman_int_to_fixed(o->src_x + w);
        t.matrix[1][2] = pixman_int_to_fixed(o->src_y + h);
    }
    if (from && to && pixman_image_set_transform(from, &t))
        pixman_image_composite32(over ? PIXMAN_OP_OVER : PIXMAN_OP_SRC, from, NULL, to,
                                 over ? o->src_x : 0, over ? o->src_y : 0, 0, 0, o->rect.x,
                                 o->rect.y, w, h);
    if (from)
        pixman_image_unref(from);
    if (to)
        pixman_image_unref(to);
}

/* The open job's operations FIRST up to END, none of them on the GPU, after the waits fb's access
 * makes: by fb, Overs and turned copies by pixman. A copy within one pixmap goes in the direction
 * that reads before it writes. A dma-buf exported for a job that was not submitted goes back. */
static void draw_on_cpu(uint32_t first, uint32_t end)
{
    for (uint32_t i = 0; i < job.surface_count; i++) {
        struct poulsback_pixmap *priv = job.privs[i];
        if (priv->fd >= 0 && (priv->shared || priv->pending))
            wait_gpu(priv, TRUE);
    }
    for (uint32_t i = first; i < end; i++) {
        const struct poulsback_2d_op *o = &job.ops[i];
        FbStride stride = (FbStride)(job.surfaces[o->dst].stride / sizeof(FbBits));
        Bool same = o->src == o->dst;
        if (o->kind == POULSBACK_2D_FILL)
            fbSolid(row(o->dst, o->rect.y), stride, o->rect.x * 32, 32, (int)o->rect.width * 32,
                    (int)o->rect.height, fbAnd((int)o->rop, o->pixel, FB_ALLONES),
                    fbXor((int)o->rop, o->pixel, FB_ALLONES));
        else if (o->kind == POULSBACK_2D_OVER || o->flags)
            transfer_on_cpu(o);
        else
            fbBlt(row(o->src, o->src_y), (FbStride)(job.surfaces[o->src].stride / sizeof(FbBits)),
                  o->src_x * 32, row(o->dst, o->rect.y), stride, o->rect.x * 32,
                  (int)o->rect.width * 32, (int)o->rect.height, (int)o->rop, FB_ALLONES, 32,
                  same && o->src_x < o->rect.x, same && o->src_y < o->rect.y);
    }
    for (uint32_t i = 0; i < job.surface_count; i++)
        if (!job.privs[i]->pending)
            poulsback_exa_idle(job.privs[i]);
}

/* VT switch's pair (no root clip, then the full one) exposes every window, so each client redraws.
 * Off the VT, EnterVT does the same. */
static Bool repaint(ClientPtr client, void *closure)
{
    ScrnInfoPtr scrn = closure;
    (void)client;
    if (scrn->vtSema && scrn->EnableDisableFBAccess) {
        scrn->EnableDisableFBAccess(scrn, FALSE);
        scrn->EnableDisableFBAccess(scrn, TRUE);
    }
    return TRUE;
}

void poulsback_exa_lost(struct poulsback *pb, int err)
{
    xf86Msg(
        X_ERROR,
        "%s: GPU lost (%s): 2D acceleration off until X restarts (until reboot if the GPU is held), %s\n",
        POULSBACK_NAME, strerror(err), "the desktop continues on the CPU");
    pb->accel = FALSE;
    pb->lost = TRUE;
    QueueWorkProc(repaint, NULL, exa_scrn);
}

/* A held job's fence signals too, with -EIO, so an idle BO does not say that its pixels are right.
 * The context's snapshot (CONTEXT_FENCE) keeps an earlier job's error; ask here before trusting a
 * finished BO. A snapshot still running says nothing yet: the next SUBMIT_2D reports the loss.
 * Render's jobs are on its own context (poulsback_render_jobs_failed). */
Bool poulsback_exa_jobs_failed(struct poulsback *pb)
{
    static unsigned long clean_jobs; /* jobs as of the last snapshot in which all had succeeded */
    if (pb->lost)
        return TRUE;
    if (!pb->context || jobs == clean_jobs)
        return FALSE;
    const unsigned long now = jobs;
    if (!pb->context_syncobj) {
        struct drm_syncobj_create create = {0};
        if (drmIoctl(pb->fd, DRM_IOCTL_SYNCOBJ_CREATE, &create))
            return FALSE;
        pb->context_syncobj = create.handle;
    }
    struct poulsback_context_fence snapshot = {
        .abi = POULSBACK_EXEC_ABI, .context = pb->context, .out_syncobj = pb->context_syncobj};
    struct drm_syncobj_handle file = {.handle = pb->context_syncobj,
                                      .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
                                      .fd = -1};
    struct sync_file_info info = {0};
    if (drmIoctl(pb->fd, DRM_IOCTL_PB_CONTEXT_FENCE, &snapshot) ||
        drmIoctl(pb->fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &file))
        return FALSE;
    const int ret = drmIoctl(file.fd, SYNC_IOC_FILE_INFO, &info);
    close(file.fd);
    if (!ret && info.status == 1)
        clean_jobs = now;
    if (ret || info.status >= 0)
        return FALSE;
    poulsback_exa_lost(pb, -info.status);
    return TRUE;
}

/* The errors the UAPI lists as "not queued" (poulsback_exec_uapi.h, "SUBMIT and SUBMIT_2D
 * results"). Any other, such as EFAULT from the copy-out, may have queued the job. */
static Bool not_queued(int err)
{
    return err == ENOSPC || err == ENOMEM || err == EINVAL || err == ENOENT || err == EOPNOTSUPP ||
           err == ENODEV || err == EBUSY || err == EIO;
}

/* The open job to the 2D core. EIO, ENODEV and EBUSY turn 2D off; EINVAL, ENOENT and EOPNOTSUPP
 * leave the job to fb; ENOMEM and ENOSPC wait for the job's BOs, whose release returns kernel
 * memory, and retry once before fb. A job that may have been queued is pending and never drawn
 * twice. */
static void submit_2d(struct poulsback *pb)
{
    struct poulsback_submit_2d args = {.abi = POULSBACK_EXEC_ABI,
                                       .bo_count = job.bo_count,
                                       .surface_count = job.surface_count,
                                       .op_count = job.op_count,
                                       .bos = (uintptr_t)job.bos,
                                       .surfaces = (uintptr_t)job.surfaces,
                                       .ops = (uintptr_t)job.ops};
    int err = 0, unexported_err = 0;
    Bool submitted = FALSE; /* err is SUBMIT_2D's, not CONTEXT_CREATE's */
    for (int attempt = 0; !unexported_err && pb->accel && attempt < 2; attempt++) {
        if (attempt) {
            if (!retried_jobs++)
                xf86Msg(X_WARNING, "%s: 2D job refused (%s): retried after a GPU wait, %s\n",
                        POULSBACK_NAME, strerror(err), "acceleration stays on");
            for (uint32_t i = 0; i < job.surface_count; i++)
                if (job.privs[i]->fd >= 0 && (job.privs[i]->shared || job.privs[i]->pending))
                    wait_gpu(job.privs[i], TRUE);
        }
        err = 0;
        submitted = FALSE;
        if (!pb->context) {
            struct poulsback_context_create create = {.abi = POULSBACK_EXEC_ABI};
            if (drmIoctl(pb->fd, DRM_IOCTL_PB_CONTEXT_CREATE, &create))
                err = errno;
            else
                pb->context = create.handle;
        }
        /* Just before the submit, since a retry's waits gave idle ones back. */
        for (uint32_t i = 0; i < job.surface_count && !err; i++)
            err = unexported_err = poulsback_exa_export(pb, job.privs[i]);
        if (!err) {
            args.context = pb->context;
            submitted = TRUE;
            if (drmIoctl(pb->fd, DRM_IOCTL_PB_SUBMIT_2D, &args))
                err = errno;
        }
        if (err != ENOSPC && err != ENOMEM)
            break;
    }
    if (pb->accel && (!err || (submitted && !not_queued(err)))) {
        for (uint32_t i = 0; i < job.surface_count; i++)
            job.privs[i]->pending = TRUE;
        jobs++;
        job_ops += job.op_count;
    } else {
        if (!pb->accel) {
            unaccelerated_ops += job.op_count;
        } else if (err == EIO || err == ENODEV || err == EBUSY) {
            poulsback_exa_lost(pb, err);
            unaccelerated_ops += job.op_count;
        } else if (err == EINVAL || err == ENOENT || err == EOPNOTSUPP) {
            refused_ops += job.op_count;
        } else {
            capacity_ops += job.op_count;
        }
        draw_on_cpu(0, job.op_count);
    }
}

static Bool same_run(const struct poulsback_2d_op *a, const struct poulsback_2d_op *b)
{
    return a->kind == b->kind && a->src == b->src && a->dst == b->dst && a->pixel == b->pixel;
}

/* The open job without a 2D core: the 3D core draws a run of copies between the same two pixmaps, or
 * of one pixmap's fills with the same pixel, at a time, and fb what is known not to be submitted.
 * Once CloseScreen has begun Render cannot look up a pixmap's record, which the job keeps for fb. */
static void submit_3d(struct poulsback *pb)
{
    for (uint32_t first = 0, end; first < job.op_count; first = end) {
        const struct poulsback_2d_op *o = &job.ops[first];
        const Bool gpu = pb->accel && !pb->closing;
        const PixmapPtr dst = job.pixmaps[o->dst];
        for (end = first + 1; end < job.op_count && same_run(o, &job.ops[end]); end++)
            ;
        const uint32_t done =
            !gpu ? 0
            : o->kind == POULSBACK_2D_FILL
                ? poulsback_render_fill(pb, dst, o, end - first, &jobs)
                : poulsback_render_copy(pb, job.pixmaps[o->src], dst, o, end - first, &jobs);
        job_ops += done;
        if (first + done == end)
            continue;
        /* as in submit_2d, what a loss leaves is unaccelerated */
        *(gpu && pb->accel ? &refused_ops : &unaccelerated_ops) += end - first - done;
        draw_on_cpu(first + done, end);
    }
}

void poulsback_exa_flush(struct poulsback *pb)
{
    if (job.op_count)
        (pb->twod ? submit_2d : submit_3d)(pb);
    for (uint32_t i = 0; i < job.surface_count; i++)
        job.privs[i]->queued = FALSE;
    job.bo_count = job.surface_count = job.op_count = 0;
    job.pixels = 0;
}

static void begin(struct poulsback *pb, PixmapPtr src, PixmapPtr dst)
{
    int s = 0, d = surface(dst);
    if (src)
        s = surface(src);
    if (d < 0 || s < 0) {
        poulsback_exa_flush(pb);
        d = surface(dst);
        s = src ? surface(src) : 0;
    }
    op.src = src;
    op.dst = dst;
    op.src_surface = (uint32_t)s;
    op.dst_surface = (uint32_t)d;
}

/* From this many pixels on an operation is a job of its own: within one job each command's FENCE
 * waits for the previous command's writes to drain (HW-2D-003). */
#define ALONE_PIXELS 65536
_Static_assert(ALONE_PIXELS <= POULSBACK_2D_MAX_SLOW_PIXELS, "a strip of a turned copy or an Over");

static void add(struct poulsback *pb, struct poulsback_2d_op o)
{
    uint64_t pixels = (uint64_t)o.rect.width * o.rect.height;
    Bool alone = pixels >= ALONE_PIXELS;
    if ((alone && job.op_count) || job.op_count == POULSBACK_2D_MAX_OPS ||
        job.pixels + pixels > POULSBACK_2D_MAX_PIXELS) {
        poulsback_exa_flush(pb);
        begin(pb, op.src, op.dst);
    }
    o.dst = op.dst_surface;
    o.src = op.src ? op.src_surface : 0;
    job.privs[o.dst]->generation++;
    job.ops[job.op_count++] = o;
    job.pixels += pixels;
    if (alone) {
        poulsback_exa_flush(pb);
        begin(pb, op.src, op.dst);
    }
}

/* An idle pixmap's fill is the CPU's, which waits for nothing: the 3D core's too was measured slower
 * at every size up to 512 x 512 (GMA 500). That core's program writes one word and reads none of the
 * target's.
 *
 * A planemask fill is exact as two: each bit of the masked result r(D) is 0, 1, D or not D, so r(D)
 * = (D and A) xor B with B = r(0) and A = r(0) xor r(~0). */
static Bool PrepareSolid(PixmapPtr pixmap, int alu, Pixel planemask, Pixel fg)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(pixmap->drawable.pScreen));
    struct poulsback_pixmap *d = exaGetPixmapDriverPrivate(pixmap);
    Bool masked = !EXA_PM_IS_SOLID(&pixmap->drawable, planemask);
    uint32_t pm = (uint32_t)planemask, r0, r1;
    const Bool reads = reads_dst(alu) || masked;
    if (!pb->accel || !twod(pixmap) || (reads && !pb->twod) ||
        !(busy(d) || (reads && write_combined(d)))) {
        solid_declined++;
        return FALSE;
    }
    solid_taken++;
    op.alu = alu;
    op.masked = masked;
    op.pixel[0] = (uint32_t)fg;
    if (!pb->twod) {
        op.alu = GXcopy;
        op.pixel[0] = gx(alu, (uint32_t)fg, 0);
    }
    if (masked) {
        r0 = gx(alu, (uint32_t)fg, 0) & pm;
        r1 = (gx(alu, (uint32_t)fg, ~0u) & pm) | ~pm;
        op.pixel[0] = r0 ^ r1;
        op.pixel[1] = r0;
    }
    begin(pb, NULL, pixmap);
    return TRUE;
}

static void Solid(PixmapPtr pixmap, int x1, int y1, int x2, int y2)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(pixmap->drawable.pScreen));
    struct poulsback_2d_rect rect = {x1, y1, (uint32_t)(x2 - x1), (uint32_t)(y2 - y1)};
    if (x2 <= x1 || y2 <= y1)
        return;
    solid_rects++;
    if (!op.masked) {
        add(pb, (struct poulsback_2d_op){.kind = POULSBACK_2D_FILL,
                                         .rop = (uint32_t)op.alu,
                                         .pixel = op.pixel[0],
                                         .rect = rect});
        return;
    }
    add(pb, (struct poulsback_2d_op){
                .kind = POULSBACK_2D_FILL, .rop = GXand, .pixel = op.pixel[0], .rect = rect});
    add(pb, (struct poulsback_2d_op){
                .kind = POULSBACK_2D_FILL, .rop = GXxor, .pixel = op.pixel[1], .rect = rect});
}

static void DoneSolid(PixmapPtr pixmap)
{
    (void)pixmap;
    op.dst = NULL;
}

uint32_t poulsback_exa_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)((uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u);
}

Bool poulsback_exa_client_pixels(const struct poulsback_pixmap *priv, uint32_t now)
{
    return priv->client_pixels && now - priv->client_ms <= POULSBACK_CLIENT_PIXELS_MS;
}

/* Every route's copy or composite passes the mark on, since a client's frame can go through a
 * window's pixmap into a compositor's root buffer. */
void poulsback_exa_pass_client_pixels(PixmapPtr src, PixmapPtr dst, uint32_t now)
{
    struct poulsback_pixmap *s = src ? exaGetPixmapDriverPrivate(src) : NULL,
                            *d = dst ? exaGetPixmapDriverPrivate(dst) : NULL;
    if (!s || !d || s == d)
        return;
    if (s->shared || poulsback_exa_client_pixels(s, now)) {
        /* A marked pixmap passes its own time, so marks between X's pixmaps never outlive the
         * client's last frame. Only two recent marks are compared: a stale one can be past half the
         * u32 clock's range. */
        const uint32_t ms = s->shared ? now : s->client_ms;
        if (!poulsback_exa_client_pixels(d, now) || (int32_t)(ms - d->client_ms) > 0)
            d->client_ms = ms;
        d->client_pixels = TRUE;
    }
}

/* Whether EXA may copy SRC's pixels into DST. Depth 24 leaves the top byte undefined, so it may take
 * a depth-32 pixmap's alpha; the other way that byte would have to become 1.0. */
static Bool copies(const struct poulsback *pb, PixmapPtr src, PixmapPtr dst)
{
    const int over = src->drawable.depth - dst->drawable.depth;
    return pb->accel && pb->copies != POULSBACK_COPIES_NONE && twod(src) && twod(dst) &&
           (!over || (over > 0 && pb->copies == POULSBACK_COPIES_NARROWER));
}

static Bool PrepareCopy(PixmapPtr src, PixmapPtr dst, int xdir, int ydir, int alu, Pixel planemask)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(dst->drawable.pScreen));
    struct poulsback_pixmap *s = exaGetPixmapDriverPrivate(src),
                            *d = exaGetPixmapDriverPrivate(dst);
    poulsback_exa_pass_client_pixels(src, dst, poulsback_exa_now_ms());
    (void)xdir;
    (void)ydir;
    if (!copies(pb, src, dst) || !EXA_PM_IS_SOLID(&dst->drawable, planemask) ||
        (!pb->twod && alu != GXcopy) || /* Render's copy is GXcopy alone */
        (s->handle == d->handle && src != dst)) {
        copy_declined++;
        return FALSE;
    }
    op.cpu = FALSE;
    if (!(write_combined(s) || busy(s) || busy(d) || (reads_dst(alu) && write_combined(d)))) {
        if (alu != GXcopy || write_combined(d)) {
            copy_declined++;
            return FALSE;
        }
        op.cpu = TRUE;
        op.src = src;
        poulsback_exa_settle(src);
        return TRUE;
    }
    copy_taken++;
    op.alu = alu;
    op.masked = FALSE;
    op.small = !pb->twod && !busy(s) && !busy(d);
    if (op.small) {
        op.src = src; /* write-combined, so without a postponed fill */
        op.px = 0;
        op.box = (BoxRec){dst->drawable.width, dst->drawable.height, 0, 0};
    } else {
        begin(pb, src, dst);
    }
    return TRUE;
}

static void *pixel_at(const struct poulsback_pixmap *priv, int pitch, int x, int y)
{
    return (char *)priv->map + (ptrdiff_t)y * pitch + (ptrdiff_t)x * (ptrdiff_t)sizeof(uint32_t);
}

static Bool streams(int width, int height);

/* Before the CPU writes a rectangle of an idle pixmap: draws a postponed fill, without that
 * rectangle when it is large or covers the fill. */
static void write_on_cpu(PixmapPtr dst, int x, int y, int width, int height)
{
    struct poulsback_pixmap *d = exaGetPixmapDriverPrivate(dst);
    const BoxRec *a = &d->fill_area;
    if (streams(width, height) ||
        (x <= a->x1 && y <= a->y1 && x + width >= a->x2 && y + height >= a->y2))
        poulsback_exa_settle_outside(dst, &(BoxRec){x, y, x + width, y + height});
    poulsback_exa_settle(dst);
    d->generation++;
}

static void copy_on_cpu(PixmapPtr src, PixmapPtr dst, int sx, int sy, int dx, int dy, int width,
                        int height)
{
    const struct poulsback_pixmap *s = exaGetPixmapDriverPrivate(src),
                                  *d = exaGetPixmapDriverPrivate(dst);
    write_on_cpu(dst, dx, dy, width, height);
    if (src == dst)
        poulsback_copy_within(d->map, dst->devKind, sx, sy, dx, dy, width, height);
    else
        poulsback_copy_rows(pixel_at(d, dst->devKind, dx, dy), dst->devKind,
                            pixel_at(s, src->devKind, sx, sy), src->devKind, (size_t)width,
                            (size_t)height);
    cpu_copies++;
}

/* Whether a small copy's rectangles, with one more at X, Y, are too many for the CPU. */
static Bool outgrown(PixmapPtr dst, int x, int y, int width, int height)
{
    op.px += (uint64_t)width * (unsigned)height;
    op.box = (BoxRec){min(op.box.x1, x), min(op.box.y1, y), max(op.box.x2, x + width),
                      max(op.box.y2, y + height)};
    const struct poulsback_render_rect touched = {.dx = op.box.x1,
                                                  .dy = op.box.y1,
                                                  .width = op.box.x2 - op.box.x1,
                                                  .height = op.box.y2 - op.box.y1};
    struct poulsback_render_band band =
        poulsback_render_band_of(&touched, 1, dst->drawable.width, dst->drawable.height, 0);
    poulsback_render_band_columns(&touched, 1, &band);
    return poulsback_route_copy(op.px, (uint64_t)band.height * band.width);
}

static void Copy(PixmapPtr dst, int src_x, int src_y, int dst_x, int dst_y, int width, int height)
{
    if (width <= 0 || height <= 0)
        return;
    if (op.small && outgrown(dst, dst_x, dst_y, width, height)) {
        op.small = FALSE;
        begin(pb_of(xf86ScreenToScrn(dst->drawable.pScreen)), op.src, dst);
    }
    if (op.cpu || op.small) {
        copy_on_cpu(op.src, dst, src_x, src_y, dst_x, dst_y, width, height);
        return;
    }
    copy_rects++;
    add(pb_of(xf86ScreenToScrn(dst->drawable.pScreen)),
        (struct poulsback_2d_op){.kind = POULSBACK_2D_COPY,
                                 .rop = (uint32_t)op.alu,
                                 .rect = {dst_x, dst_y, (uint32_t)width, (uint32_t)height},
                                 .src_x = src_x,
                                 .src_y = src_y});
}

static void DoneCopy(PixmapPtr dst)
{
    (void)dst;
    op.src = op.dst = NULL;
    op.cpu = op.small = FALSE;
}

/* A pixmap the CPU may read and write in place now, at cache speed. */
static Bool idle_wb(PixmapPtr pixmap)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    return priv && priv->map && pixmap->drawable.bitsPerPixel == 32 && !write_combined(priv) &&
           !busy(priv);
}

static Bool streams(int width, int height)
{
    return width > 0 && height > 0 &&
           (size_t)width * (size_t)height >= POULSBACK_COPY_STREAM_MIN / sizeof(uint32_t);
}

/* Takes boxes of any size: after one refused box EXA has fb draw them all again. */
static Bool UploadToScreen(PixmapPtr dst, int x, int y, int width, int height, char *src,
                           int src_pitch)
{
    if (!idle_wb(dst))
        return FALSE;
    write_on_cpu(dst, x, y, width, height);
    poulsback_copy_rows(pixel_at(exaGetPixmapDriverPrivate(dst), dst->devKind, x, y), dst->devKind,
                        src, src_pitch, (size_t)width, (size_t)height);
    cpu_puts++;
    return TRUE;
}

Bool poulsback_exa_copy_whole(PixmapPtr src, PixmapPtr dst, int sx, int top, Bool flipped,
                              Bool set_alpha)
{
    const int width = dst->drawable.width, height = dst->drawable.height;
    const struct poulsback_pixmap *s = exaGetPixmapDriverPrivate(src),
                                  *d = exaGetPixmapDriverPrivate(dst);
    if (src == dst || !streams(width, height) || !idle_wb(src) || !idle_wb(dst))
        return FALSE;
    const ptrdiff_t pitch = flipped ? -(ptrdiff_t)src->devKind : src->devKind;
    poulsback_exa_pass_client_pixels(src, dst, poulsback_exa_now_ms());
    poulsback_exa_settle(src);
    write_on_cpu(dst, 0, 0, width, height);
    (set_alpha ? poulsback_copy_rows_opaque
               : poulsback_copy_rows)(d->map, dst->devKind, pixel_at(s, src->devKind, sx, top),
                                      pitch, (size_t)width, (size_t)height);
    cpu_wholes++;
    cpu_flips += flipped != FALSE;
    if (set_alpha) {
        struct poulsback_pixmap *opaque = exaGetPixmapDriverPrivate(dst);
        opaque->opaque = TRUE;
        opaque->opaque_generation = opaque->generation;
    }
    return TRUE;
}

Bool poulsback_exa_opaque(PixmapPtr pixmap)
{
    const struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    return priv && priv->opaque && priv->opaque_generation == priv->generation &&
           !priv->fill_pending && !priv->shared && !priv->listed;
}

Bool poulsback_exa_copy_region(PixmapPtr src, PixmapPtr dst, RegionPtr region, int dx, int dy)
{
    const BoxRec *box = RegionRects(region), *all = RegionExtents(region);
    const int n = RegionNumRects(region);
    const struct poulsback_pixmap *s = exaGetPixmapDriverPrivate(src),
                                  *d = exaGetPixmapDriverPrivate(dst);
    long pixels = 0;
    for (int i = 0; i < n; i++)
        pixels += (long)(box[i].x2 - box[i].x1) * (box[i].y2 - box[i].y1);
    if (src == dst || !n || pixels * (long)sizeof(uint32_t) < (long)POULSBACK_COPY_STREAM_MIN ||
        !idle_wb(src) || !idle_wb(dst) || all->x1 < 0 || all->y1 < 0 ||
        all->x2 > dst->drawable.width || all->y2 > dst->drawable.height || all->x1 - dx < 0 ||
        all->y1 - dy < 0 || all->x2 - dx > src->drawable.width ||
        all->y2 - dy > src->drawable.height)
        return FALSE;
    poulsback_exa_pass_client_pixels(src, dst, poulsback_exa_now_ms());
    poulsback_exa_settle(src);
    /* Only a single box is known to write every pixel of its rectangle. */
    if (n == 1) {
        write_on_cpu(dst, all->x1, all->y1, all->x2 - all->x1, all->y2 - all->y1);
    } else {
        poulsback_exa_settle(dst);
        ((struct poulsback_pixmap *)exaGetPixmapDriverPrivate(dst))->generation++;
    }
    for (int i = 0; i < n; i++)
        poulsback_copy_rows(pixel_at(d, dst->devKind, box[i].x1, box[i].y1), dst->devKind,
                            pixel_at(s, src->devKind, box[i].x1 - dx, box[i].y1 - dy), src->devKind,
                            (size_t)(box[i].x2 - box[i].x1), (size_t)(box[i].y2 - box[i].y1));
    cpu_regions++;
    return TRUE;
}

Bool poulsback_exa_copies(PixmapPtr pixmap)
{
    return twod(pixmap);
}

Bool poulsback_exa_transfers(const struct poulsback *pb, PixmapPtr src, PixmapPtr dst)
{
    return pb->accel && twod(src) && twod(dst) &&
           ((struct poulsback_pixmap *)exaGetPixmapDriverPrivate(src))->handle !=
               ((struct poulsback_pixmap *)exaGetPixmapDriverPrivate(dst))->handle;
}

void poulsback_exa_transfer(struct poulsback *pb, PixmapPtr src, PixmapPtr dst, uint32_t kind,
                            uint32_t flags, const BoxRec *box, int sx, int sy)
{
    const int w = box->x2 - box->x1, h = box->y2 - box->y1;
    /* Under ALONE_PIXELS, so that the strips share a job. */
    const int rows = kind == POULSBACK_2D_OVER || flags ? (ALONE_PIXELS - 1) / w : h;
    begin(pb, src, dst);
    for (int y = 0; y < h; y += rows) {
        const int n = min(rows, h - y);
        add(pb, (struct poulsback_2d_op){.kind = kind,
                                         .flags = flags,
                                         .rop = kind == POULSBACK_2D_COPY ? GXcopy : 0,
                                         .rect = {box->x1, box->y1 + y, (uint32_t)w, (uint32_t)n},
                                         .src_x = sx,
                                         .src_y =
                                             sy + (flags & POULSBACK_2D_TURN_180 ? h - y - n : y)});
    }
    op.src = op.dst = NULL;
}

Bool poulsback_exa_copy(struct poulsback *pb, PixmapPtr src, PixmapPtr dst, int sx, int sy, int dx,
                        int dy, int w, int h)
{
    if (!pb->accel || !twod(src) || !twod(dst) || src->drawable.depth != dst->drawable.depth)
        return FALSE;
    op.alu = GXcopy;
    op.masked = FALSE;
    const BoxRec box = {dx, dy, dx + w, dy + h};
    poulsback_exa_transfer(pb, src, dst, POULSBACK_2D_COPY, 0, &box, sx, sy);
    poulsback_exa_flush(pb);
    return TRUE;
}

/* Submits the copy of SRC's rectangle to DST's origin at once. */
static void copy_job(struct poulsback *pb, PixmapPtr src, PixmapPtr dst, int x, int y, int w, int h)
{
    poulsback_exa_copy(pb, src, dst, x, y, 0, 0, w, h);
}

/* TRUE too when what a CRTC shows is not known. */
static Bool maybe_shown(ScreenPtr screen, struct poulsback *pb, const uint32_t *fb)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(xf86ScreenToScrn(screen));
    Bool known = FALSE;
    for (int p = 0; p < POULSBACK_PIPES; p++)
        if ((pb->flip.pending & (1u << p)) && poulsback_fb_is(fb, pb->flip.fb[p]))
            return TRUE;
    for (int i = 0; i < config->num_crtc; i++) {
        const struct poulsback_crtc *c = config->crtc[i]->driver_private;
        if (poulsback_fb_is(fb, c->shown) || (!c->shown && (config->crtc[i]->enabled || c->front)))
            return TRUE;
        known = known || c->shown;
    }
    return !known;
}

/* A promoted pixmap without a client's recent pixels goes back to a WB BO. The GPU copies it
 * into a new pixmap's BO, which this one takes over with the job's fence, so nothing waits here;
 * the kernel keeps the released scanout BO until the job is done. FALSE, unchanged, while a CRTC
 * may show it or without memory. */
Bool poulsback_exa_demote_scanout(struct poulsback *pb, PixmapPtr pixmap, uint32_t now)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    if (!pb->accel || !priv || !priv->promoted || !priv->map || priv->shared || priv->listed ||
        poulsback_exa_client_pixels(priv, now) ||
        maybe_shown(pixmap->drawable.pScreen, pb, priv->fb) || !twod(pixmap))
        return FALSE;
    ScreenPtr screen = pixmap->drawable.pScreen;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    PixmapPtr wb = screen->CreatePixmap(screen, pixmap->drawable.width, pixmap->drawable.height,
                                        pixmap->drawable.depth, 0);
    struct poulsback_pixmap *w = wb ? exaGetPixmapDriverPrivate(wb) : NULL;
    /* Without the dma-buf a later CPU access could not wait for the copy. */
    if (w && w->fd < 0 && w->map &&
        drmPrimeHandleToFD(pb->fd, w->handle, DRM_CLOEXEC | DRM_RDWR, &w->fd))
        w->fd = -1;
    if (!w || !w->map || w->flags || w->fd < 0 || wb->devKind != pixmap->devKind || !twod(wb)) {
        if (wb)
            dixDestroyPixmap(wb, 0);
        return FALSE;
    }
    copy_job(pb, pixmap, wb, 0, 0, pixmap->drawable.width, pixmap->drawable.height);
    const struct poulsback_pixmap moved = *w;
    move_to(pb, priv, &moved);
    priv->fd = moved.fd; /* the copy's fence */
    priv->pending = moved.pending;
    priv->promoted = FALSE;
    w->map = NULL; /* its BO is the pixmap's now */
    w->fd = -1;
    w->pending = FALSE;
    dixDestroyPixmap(wb, 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const uint64_t us =
        (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000u + (uint64_t)((t1.tv_nsec - t0.tv_nsec) / 1000);
    demotions++;
    demote_us_total += us;
    if (us > demote_us_max)
        demote_us_max = us;
    return TRUE;
}

/* GetImage of a WC pixmap: the GPU copies into a WB pixmap that the CPU reads. A socket
 * GetImage reads 64 KiB strips, so one copy takes up to four times the rows asked for and serves
 * the next strips while the source's generation is unchanged. Never for a client's buffer, whose
 * writes X does not see. The staging pixmap only grows and lives until the screen closes. */
static PixmapPtr staging;
static struct poulsback_pixmap *staging_priv;
/* The screen pixmap's record, for CloseScreen. */
static struct poulsback_pixmap *front_priv;
static uint32_t staged_generation;
static int staged_x, staged_y, staged_w, staged_h;

static Bool staged_holds(struct poulsback_pixmap *s, int x, int y, int w, int h)
{
    return staged == s && !s->shared && staged_generation == s->generation && x >= staged_x &&
           y >= staged_y && x + w <= staged_x + staged_w && y + h <= staged_y + staged_h;
}

static Bool DownloadFromScreen(PixmapPtr pixmap, int x, int y, int w, int h, char *dst,
                               int dst_pitch)
{
    ScreenPtr screen = pixmap->drawable.pScreen;
    struct poulsback *pb = pb_of(xf86ScreenToScrn(screen));
    struct poulsback_pixmap *s = exaGetPixmapDriverPrivate(pixmap);
    int rows;
    /* Below 4096 pixels the CPU's own WC read was measured faster. */
    if (!pb->accel || !twod(pixmap) || !write_combined(s) || (long)w * h < 4096)
        return FALSE;
    if (staged_holds(s, x, y, w, h)) {
        staged_downloads++;
    } else {
        rows = min(pixmap->drawable.height - y, max(h, min(4 * h, 262144 / w)));
        if (staging && (staging->drawable.width < w || staging->drawable.height < rows ||
                        staging->drawable.depth != pixmap->drawable.depth)) {
            int width = max(staging->drawable.width, w);
            int height = max(staging->drawable.height, rows);
            dixDestroyPixmap(staging, 0);
            staging_priv = NULL; /* freed with the pixmap */
            staging = screen->CreatePixmap(screen, width, height, pixmap->drawable.depth, 0);
        } else if (!staging) {
            staging = screen->CreatePixmap(screen, w, rows, pixmap->drawable.depth, 0);
        }
        staged = NULL;
        if (staging && !twod(staging)) {
            /* No BO for the job this time: the next request tries again. */
            dixDestroyPixmap(staging, 0);
            staging = NULL;
        }
        if (!staging)
            return FALSE;
        staging_priv = exaGetPixmapDriverPrivate(staging);
        copy_job(pb, pixmap, staging, x, y, w, rows);
        if (staging_priv->fd >= 0 && staging_priv->pending)
            wait_gpu(staging_priv, FALSE);
        if (pb->twod ? poulsback_exa_jobs_failed(pb) : poulsback_render_jobs_failed(pb))
            return FALSE; /* the copy may not have run: EXA reads the pixmap itself */
        staged = s;
        staged_generation = s->generation;
        staged_x = x;
        staged_y = y;
        staged_w = w;
        staged_h = rows;
    }
    for (int row_y = 0; row_y < h; row_y++)
        memcpy(dst + (size_t)row_y * (size_t)dst_pitch,
               (char *)staging_priv->map +
                   (size_t)(y - staged_y + row_y) * (size_t)staging->devKind +
                   (size_t)(x - staged_x) * 4,
               (size_t)w * 4);
    downloads++;
    return TRUE;
}

/* Before X sleeps, so that drawing reaches the screen. */
static void ScreenBlockHandler(ScreenPtr screen, void *timeout)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(screen));
    poulsback_display_copy_extended(screen);
    poulsback_exa_flush(pb);
    screen->BlockHandler = pb->block_handler;
    screen->BlockHandler(screen, timeout);
    pb->block_handler = screen->BlockHandler;
    screen->BlockHandler = ScreenBlockHandler;
}

/* Before X writes replies and events to clients. */
static void flush_callback(CallbackListPtr *list, void *data, void *call_data)
{
    (void)list;
    (void)call_data;
    poulsback_exa_flush(data);
}

/* A SyncFence of shared memory wakes its client as it triggers, without a reply or event: the open
 * job goes first. The server gives every fence of a screen the same functions. */
static SyncScreenCreateFenceFunc create_fence;
static SyncFenceSetTriggeredFunc set_triggered;

static void fence_set_triggered(SyncFence *fence)
{
    poulsback_exa_flush(pb_of(xf86ScreenToScrn(fence->pScreen)));
    set_triggered(fence);
}

static void CreateFence(ScreenPtr screen, SyncFence *fence, Bool triggered)
{
    create_fence(screen, fence, triggered);
    set_triggered = fence->funcs.SetTriggered;
    fence->funcs.SetTriggered = fence_set_triggered;
}

void poulsback_exa_sync_init(ScreenPtr screen)
{
    SyncScreenFuncsPtr funcs = miSyncGetScreenFuncs(screen);
    create_fence = funcs->CreateFence;
    funcs->CreateFence = CreateFence;
}

/* EXA's global marker would make every CPU access wait for the last job; PrepareAccess waits per BO
 * instead. */
static int MarkSync(ScreenPtr screen)
{
    (void)screen;
    return 0;
}

static void WaitMarker(ScreenPtr screen, int marker)
{
    (void)screen;
    (void)marker;
}

/* GC operations above EXA's, whose own are in exa_gc_ops.
 *
 * Stipples: fb reads every destination word back, slowly from WC memory. With GXcopy and a solid
 * planemask each pixel is either written or kept, so the fill here writes only. It reads the
 * stipple's bits from its system memory, as EXA hides devPrivate.ptr outside an access.
 *
 * Points, thin lines and solid fills that stay on the CPU go to fb directly, without the regions
 * and GC changes of EXA's fallback. EXA turns axis-aligned lines into fills the 2D core may take,
 * so those stay with it. */
static GCOps gc_ops, exa_gc_ops;

static PixmapPtr drawable_pixmap(DrawablePtr drawable)
{
    return drawable->type == DRAWABLE_WINDOW
               ? drawable->pScreen->GetWindowPixmap((WindowPtr)drawable)
               : (PixmapPtr)drawable;
}

/* The pixmap fb may draw on directly, or NULL to leave the operation to EXA. */
static PixmapPtr cpu_direct(DrawablePtr drawable, GCPtr gc)
{
    PixmapPtr pixmap = drawable_pixmap(drawable);
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    if (!priv || gc->fillStyle != FillSolid)
        return NULL;
    if (!priv->map)
        return priv->sys ? pixmap : NULL;
    if (busy(priv) ||
        ((reads_dst(gc->alu) || !EXA_PM_IS_SOLID(drawable, gc->planemask)) && write_combined(priv)))
        return NULL;
    priv->generation++;
    return pixmap;
}

/* Puts the CPU map in devPrivate.ptr and returns the old pointer, which the caller restores. No
 * flush and no wait: the caller must know that no job writes the BO. */
void *poulsback_exa_expose(PixmapPtr pixmap)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    void *hidden = pixmap->devPrivate.ptr;
    poulsback_exa_settle(pixmap);
    pixmap->devPrivate.ptr = priv->map ? priv->map : priv->sys;
    return hidden;
}

void *poulsback_exa_cpu_access(PixmapPtr pixmap, Bool write)
{
    void *hidden = pixmap->devPrivate.ptr;
    (void)PrepareAccess(pixmap, write ? EXA_PREPARE_DEST : EXA_PREPARE_SRC);
    poulsback_exa_expose(pixmap);
    return hidden;
}

/* Lets fb draw on the CPU map when cpu_direct allows it (only thin lines, for the line operations),
 * else calls EXA's own. */
#define CPU_DIRECT_OP(name, wide, draw, params, ...)                                               \
    static void name params                                                                        \
    {                                                                                              \
        PixmapPtr pixmap = (wide) ? NULL : cpu_direct(drawable, gc);                               \
        void *hidden;                                                                              \
        if (!pixmap) {                                                                             \
            exa_gc_ops.name(__VA_ARGS__);                                                          \
            return;                                                                                \
        }                                                                                          \
        hidden = poulsback_exa_expose(pixmap);                                                     \
        draw(__VA_ARGS__);                                                                         \
        pixmap->devPrivate.ptr = hidden;                                                           \
    }
CPU_DIRECT_OP(PolyPoint, 0, fbPolyPoint,
              (DrawablePtr drawable, GCPtr gc, int mode, int npt, DDXPointPtr points), drawable, gc,
              mode, npt, points)
CPU_DIRECT_OP(Polylines, gc->lineWidth, fbPolyLine,
              (DrawablePtr drawable, GCPtr gc, int mode, int npt, DDXPointPtr points), drawable, gc,
              mode, npt, points)
CPU_DIRECT_OP(PolySegment, gc->lineWidth, fbPolySegment,
              (DrawablePtr drawable, GCPtr gc, int nseg, xSegment *segments), drawable, gc, nseg,
              segments)

static void stipple_fill(PixmapPtr pixmap, int xoff, int yoff, DrawablePtr drawable, GCPtr gc,
                         int nrect, const xRectangle *rects)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    RegionPtr clip = fbGetCompositeClip(gc);
    PixmapPtr stip = gc->stipple;
    const char *bits = ((struct poulsback_pixmap *)exaGetPixmapDriverPrivate(stip))->sys;
    int sw = stip->drawable.width, sh = stip->drawable.height;
    int ox = drawable->x + gc->patOrg.x, oy = drawable->y + gc->patOrg.y;
    Bool opaque = gc->fillStyle == FillOpaqueStippled;
    uint32_t fg = (uint32_t)gc->fgPixel, bg = (uint32_t)gc->bgPixel;
    const BoxRec *boxes = RegionRects(clip);
    int nbox = RegionNumRects(clip);
    if (poulsback_exa_queued(priv))
        poulsback_exa_flush(pb_of(xf86ScreenToScrn(pixmap->drawable.pScreen)));
    if (priv->fd >= 0 && (priv->shared || priv->pending))
        wait_gpu(priv, TRUE);
    stipple_fills++;
    priv->generation++;
    for (int r = 0; r < nrect; r++) {
        int rx1 = drawable->x + rects[r].x, ry1 = drawable->y + rects[r].y;
        int rx2 = rx1 + rects[r].width, ry2 = ry1 + rects[r].height;
        for (int b = 0; b < nbox; b++) {
            int x1 = max(rx1, boxes[b].x1), x2 = min(rx2, boxes[b].x2);
            int y1 = max(ry1, boxes[b].y1), y2 = min(ry2, boxes[b].y2);
            for (int y = y1; y < y2; y++) {
                const uint32_t *srow =
                    (const uint32_t *)(const void *)(bits + (size_t)(((y - oy) % sh + sh) % sh) *
                                                                (size_t)stip->devKind);
                uint32_t *drow =
                    (uint32_t *)(void *)((char *)priv->map +
                                         (size_t)(y + yoff) * (size_t)pixmap->devKind) +
                    xoff;
                int sx = ((x1 - ox) % sw + sw) % sw;
                for (int x = x1; x < x2; x++) {
                    if (srow[sx >> 5] >> (sx & 31) & 1)
                        drow[x] = fg;
                    else if (opaque)
                        drow[x] = bg;
                    if (++sx == sw)
                        sx = 0;
                }
            }
        }
    }
}

static PixmapPtr shared_pixmap(DrawablePtr src, DrawablePtr dst)
{
    PixmapPtr pixmap = drawable_pixmap(dst);
    return drawable_pixmap(src) == pixmap ? pixmap : NULL;
}

static RegionPtr CopyArea(DrawablePtr src, DrawablePtr dst, GCPtr gc, int sx, int sy, int w, int h,
                          int dx, int dy)
{
    RegionPtr exposed;
    copy_within = shared_pixmap(src, dst);
    exposed = exa_gc_ops.CopyArea(src, dst, gc, sx, sy, w, h, dx, dy);
    copy_within = NULL;
    return exposed;
}

static RegionPtr CopyPlane(DrawablePtr src, DrawablePtr dst, GCPtr gc, int sx, int sy, int w, int h,
                           int dx, int dy, unsigned long plane)
{
    RegionPtr exposed;
    copy_within = shared_pixmap(src, dst);
    exposed = exa_gc_ops.CopyPlane(src, dst, gc, sx, sy, w, h, dx, dy, plane);
    copy_within = NULL;
    return exposed;
}

static void CopyWindow(WindowPtr window, DDXPointRec origin, RegionPtr region)
{
    ScreenPtr screen = window->drawable.pScreen;
    struct poulsback *pb = pb_of(xf86ScreenToScrn(screen));
    copy_within = screen->GetWindowPixmap(window);
    screen->CopyWindow = pb->copy_window;
    screen->CopyWindow(window, origin, region);
    pb->copy_window = screen->CopyWindow;
    screen->CopyWindow = CopyWindow;
    copy_within = NULL;
}

/* Notes a one-rectangle GXcopy fill instead of drawing it, if it covers the pixmap or a large box
 * of it: toolkits clear a new window-sized pixmap and then draw over all of it. Only X's own 32-bit
 * WB BO as a drawable of its own, and not inside a CPU access EXA holds open, which has had its
 * PrepareAccess. */
static Bool postpone_fill(DrawablePtr drawable, GCPtr gc, PixmapPtr pixmap, int nrect,
                          const xRectangle *rect)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    if (nrect != 1 || drawable->type != DRAWABLE_PIXMAP || drawable->bitsPerPixel != 32 ||
        !priv->map || pixmap->devPrivate.ptr || priv->flags || priv->shared || priv->listed ||
        gc->alu != GXcopy || !EXA_PM_IS_SOLID(drawable, gc->planemask))
        return FALSE;
    RegionPtr clip = fbGetCompositeClip(gc);
    if (RegionNumRects(clip) != 1)
        return FALSE;
    const BoxRec *box = RegionRects(clip);
    const BoxRec area = {max(max(box->x1, rect->x), 0), max(max(box->y1, rect->y), 0),
                         min(min(box->x2, rect->x + rect->width), drawable->width),
                         min(min(box->y2, rect->y + rect->height), drawable->height)};
    const Bool whole =
        area.x1 == 0 && area.y1 == 0 && area.x2 == drawable->width && area.y2 == drawable->height;
    if (area.x1 >= area.x2 || area.y1 >= area.y2 ||
        (!whole && !streams(area.x2 - area.x1, area.y2 - area.y1)))
        return FALSE;
    fills_postponed++;
    poulsback_exa_settle_outside(pixmap, &area);
    priv->fill_pending = TRUE;
    priv->opaque = FALSE;
    priv->fill_pixel = (uint32_t)gc->fgPixel;
    priv->fill_area = area;
    return TRUE;
}

static void PolyFillRect(DrawablePtr drawable, GCPtr gc, int nrect, xRectangle *rects)
{
    PixmapPtr pixmap = drawable_pixmap(drawable), direct;
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap), *stip = NULL;
    int xoff = 0, yoff = 0;
    void *hidden;
    if (gc->fillStyle == FillStippled || gc->fillStyle == FillOpaqueStippled)
        stip = exaGetPixmapDriverPrivate(gc->stipple);
#ifdef COMPOSITE
    if (drawable->type == DRAWABLE_WINDOW) {
        xoff = -pixmap->screen_x;
        yoff = -pixmap->screen_y;
    }
#endif
    if (priv && priv->map && write_combined(priv) && pixmap->drawable.bitsPerPixel == 32 && stip &&
        stip->sys && gc->alu == GXcopy && EXA_PM_IS_SOLID(drawable, gc->planemask) &&
        BITMAP_BIT_ORDER == LSBFirst) {
        stipple_fill(pixmap, xoff, yoff, drawable, gc, nrect, rects);
    } else if ((direct = cpu_direct(drawable, gc))) {
        if (postpone_fill(drawable, gc, direct, nrect, rects))
            return;
        hidden = poulsback_exa_expose(direct);
        fbPolyFillRect(drawable, gc, nrect, rects);
        direct->devPrivate.ptr = hidden;
    } else {
        exa_gc_ops.PolyFillRect(drawable, gc, nrect, rects);
    }
}

static Bool ScreenCreateGC(GCPtr gc)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(gc->pScreen));
    ScreenPtr screen = gc->pScreen;
    Bool ret;
    screen->CreateGC = pb->create_gc;
    ret = screen->CreateGC(gc);
    pb->create_gc = screen->CreateGC;
    screen->CreateGC = ScreenCreateGC;
    if (ret) {
        if (!exa_gc_ops.PolyFillRect) {
            exa_gc_ops = *gc->ops;
            gc_ops = exa_gc_ops;
            gc_ops.CopyArea = CopyArea;
            gc_ops.CopyPlane = CopyPlane;
            gc_ops.PolyFillRect = PolyFillRect;
            gc_ops.PolyPoint = PolyPoint;
            gc_ops.Polylines = Polylines;
            gc_ops.PolySegment = PolySegment;
        }
        if (gc->ops->PolyFillRect == exa_gc_ops.PolyFillRect)
            gc->ops = &gc_ops;
    }
    return ret;
}

/* The BO stays FRONT's: DestroyPixmap leaves it and Present never flips it. */
Bool poulsback_exa_wrap_front(ScreenPtr screen, PixmapPtr pixmap,
                              const struct poulsback_front *front, int width, int height)
{
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    if (!priv ||
        !screen->ModifyPixmapHeader(pixmap, width, height, -1, -1, (int)front->pitch, front->map))
        return FALSE;
    if (priv->fd >= 0)
        close(priv->fd);
    priv->fd = -1;
    priv->shared = priv->pending = priv->listed = FALSE;
    priv->map = front->map;
    priv->size = front->size;
    priv->handle = front->handle;
    priv->gpu_va = front->gpu_va;
    priv->flags = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC;
    priv->bo_class = POULSBACK_BO_CLASS_2D;
    priv->front = TRUE;
    priv->generation++;
    return TRUE;
}

/* The record of a front's pixmap once X has freed EXA's privates, so that no EXA call can find it
 * (the screen's and the shadows' as the screen closes). It goes as in EXA's own DestroyPixmap: the
 * open job that names it is sent first, and the dma-buf its jobs gave it goes too, which would keep
 * the front's BO alive past poulsback_front_release. The BO stays the front's. PRIV may be NULL. */
void poulsback_exa_free_wrapped(ScreenPtr screen, struct poulsback_pixmap *priv)
{
    if (priv)
        DestroyPixmap(screen, priv);
}

/* The replaced BO's dma-buf and handle reference stay with that BO. */
Bool poulsback_exa_set_front(ScreenPtr screen, struct poulsback *pb)
{
    PixmapPtr pixmap = screen->GetScreenPixmap(screen);
    if (!poulsback_exa_wrap_front(screen, pixmap, &pb->front, pb->width, pb->height))
        return FALSE;
    front_priv = exaGetPixmapDriverPrivate(pixmap);
    return TRUE;
}

static Bool CreateScreenResources(ScreenPtr screen)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(screen));
    Bool ret;
    screen->CreateScreenResources = pb->create_screen_resources;
    ret = screen->CreateScreenResources(screen);
    pb->create_screen_resources = screen->CreateScreenResources;
    screen->CreateScreenResources = CreateScreenResources;
    return ret && poulsback_exa_set_front(screen, pb);
}

Bool poulsback_exa_init(ScreenPtr screen, struct poulsback *pb)
{
    ExaDriverPtr exa = exaDriverAlloc();
    if (!exa)
        return FALSE;
    exa->exa_major = EXA_VERSION_MAJOR;
    exa->exa_minor = EXA_VERSION_MINOR;
    exa->flags = EXA_OFFSCREEN_PIXMAPS | EXA_HANDLES_PIXMAPS | EXA_SUPPORTS_PREPARE_AUX;
    exa->pixmapOffsetAlign = 8;
    exa->pixmapPitchAlign = 128;
    exa->maxX = POULSBACK_2D_MAX_WIDTH_32BPP;
    exa->maxY = POULSBACK_2D_MAX_DIM;
    exa->CreatePixmap2 = CreatePixmap2;
    exa->DestroyPixmap = DestroyPixmap;
    exa->ModifyPixmapHeader = ModifyPixmapHeader;
    exa->PixmapIsOffscreen = PixmapIsOffscreen;
    exa->PrepareAccess = PrepareAccess;
    exa->PrepareSolid = PrepareSolid;
    exa->Solid = Solid;
    exa->DoneSolid = DoneSolid;
    exa->DownloadFromScreen = DownloadFromScreen;
    exa->UploadToScreen = UploadToScreen;
    exa->PrepareCopy = PrepareCopy;
    exa->Copy = Copy;
    exa->DoneCopy = DoneCopy;
    exa->MarkSync = MarkSync;
    exa->WaitMarker = WaitMarker;
    if (!poulsback_render_init(pb, exa)) {
        free(exa);
        return FALSE;
    }
    if (!exaDriverInit(screen, exa)) {
        poulsback_render_close(pb);
        free(exa);
        return FALSE;
    }
    struct poulsback_bo_info info = {.abi = POULSBACK_BO_ABI, .handle = pb->front.handle};
    pb->exa = exa;
    pb->accel = !pb->lost;
    if (drmIoctl(pb->fd, DRM_IOCTL_PB_BO_INFO, &info))
        info.features = 0;
    pb->twod_turn = pb->twod && (info.features & POULSBACK_BO_FEATURE_2D_TURN);
    pb->twod_over = pb->twod && (info.features & POULSBACK_BO_FEATURE_2D_OVER);
    if (pb->lost)
        xf86Msg(X_INFO, "%s: EXA: the GPU was lost in an earlier generation: 2D stays off\n",
                POULSBACK_NAME);
    poulsback_render_screen_init(pb, screen);
    exa_scrn = xf86ScreenToScrn(screen);
    if (!AddCallback(&FlushCallback, flush_callback, pb))
        return FALSE;
    pb->block_handler = screen->BlockHandler;
    screen->BlockHandler = ScreenBlockHandler;
    pb->create_gc = screen->CreateGC;
    screen->CreateGC = ScreenCreateGC;
    pb->create_screen_resources = screen->CreateScreenResources;
    screen->CreateScreenResources = CreateScreenResources;
    pb->copy_window = screen->CopyWindow;
    screen->CopyWindow = CopyWindow;
    return TRUE;
}

void poulsback_exa_close_screen(ScreenPtr screen, struct poulsback *pb)
{
    struct poulsback_context_destroy destroy = {.abi = POULSBACK_EXEC_ABI, .handle = pb->context};
    poulsback_exa_flush(pb);
    poulsback_render_close(pb);
    /* Only the staging pixmap's BO goes: X has freed EXA's privates, so the pixmap itself can
     * neither be destroyed nor looked up. */
    if (staging_priv)
        poulsback_pixmap_release_bo(pb, staging_priv);
    staging = NULL;
    staging_priv = NULL;
    staged = NULL;
    poulsback_exa_free_wrapped(screen, front_priv);
    front_priv = NULL;
    DeleteCallback(&FlushCallback, flush_callback, pb);
    screen->BlockHandler = pb->block_handler;
    screen->CreateGC = pb->create_gc;
    screen->CopyWindow = pb->copy_window;
    xf86Msg(X_INFO,
            "%s: EXA: %lu %s jobs (%lu operations), %lu retried; fb drew %lu refused, %lu "
            "refused after the retry and %lu unaccelerated operations; %lu staged GetImages "
            "(%lu from an earlier copy), %lu stippled fills; %lu CPU waits (%lu blocked, %lu "
            "on X's own BOs); %lu pixmaps moved to scanout memory, %lu back to WB (submitted in "
            "%llu us, largest %llu us)\n",
            POULSBACK_NAME, jobs, pb->twod ? "2D" : "3D", job_ops, retried_jobs, refused_ops,
            capacity_ops, unaccelerated_ops, downloads, staged_downloads, stipple_fills, waits,
            blocked, own_waits, promotions, demotions, (unsigned long long)demote_us_total,
            (unsigned long long)demote_us_max);
    xf86Msg(
        X_INFO,
        "%s: EXA hooks: Solid %lu taken, %lu declined, %lu rects; Copy %lu taken, %lu declined, "
        "%lu rects; %lu CPU reads, %lu CPU writes\n",
        POULSBACK_NAME, solid_taken, solid_declined, solid_rects, copy_taken, copy_declined,
        copy_rects, access_reads, access_writes);
    xf86Msg(X_INFO,
            "%s: EXA: %lu whole-pixmap fills postponed, %lu of them never drawn; CPU copies: %lu "
            "between pixmaps, %lu images put, %lu whole pixmaps drawn (%lu bottom row first), %lu "
            "opaque pictures drawn over others\n",
            POULSBACK_NAME, fills_postponed, fills_dropped, cpu_copies, cpu_puts, cpu_wholes,
            cpu_flips, cpu_regions);
    if (unsynced)
        xf86Msg(X_WARNING, "%s: %lu CPU accesses without fence wait\n", POULSBACK_NAME, unsynced);
    if (unexported)
        xf86Msg(X_WARNING, "%s: %lu GPU jobs drawn by fb without a dma-buf for their BO\n",
                POULSBACK_NAME, unexported);
    if (pb->context)
        drmIoctl(pb->fd, DRM_IOCTL_PB_CONTEXT_DESTROY, &destroy);
    pb->context = 0;
    if (pb->context_syncobj)
        drmIoctl(pb->fd, DRM_IOCTL_SYNCOBJ_DESTROY,
                 &(struct drm_syncobj_destroy){.handle = pb->context_syncobj});
    pb->context_syncobj = 0;
}

void poulsback_exa_free(struct poulsback *pb)
{
    free(pb->exa);
    pb->exa = NULL;
}
