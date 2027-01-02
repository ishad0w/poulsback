// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's CPU access direction (poulsback_exa.c) on X server stand-ins (xorg-mocks): EXA's
 * CopyWindow fallback prepares the window's pixmap as a source alone, then fb copies within it,
 * so the DDX's CopyWindow makes that prepare a write. It waits for the GPU's readers of the
 * pixmap (a read waits only for its writers) and bumps the pixmap's generation; source prepares
 * outside the call stay reads, and CloseScreen restores the screen's CopyWindow. X's own pixmap
 * moves to scanout memory for a flip. A fill of a whole pixmap is drawn only when something needs
 * its pixels, and copies between X's own idle WB pixmaps are the CPU's, in the hooks EXA calls for
 * the 2D core. Without a 2D core the open job's copies and fills are Render's, a run at a time, and
 * fb draws what Render did not take. CPU only. */
#include <stdlib.h>
#include <string.h>
/* The driver's free of this one record only overwrites it: a job that names it later has nothing
 * left to go by. */
static struct {
    void *at;
    size_t bytes;
    int frees;
} watched;
static void watched_free(void *memory)
{
    if (memory && memory == watched.at) {
        memset(memory, 0xa5, watched.bytes);
        watched.frees++;
    } else {
        free(memory);
    }
}
#define free watched_free
#include "poulsback_exa.c"
#undef free
#include "../../src/raster/sgx535/sgx535_2d_encoder.h"
#include <stdarg.h>
#include <stdio.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

CallbackListPtr FlushCallback;
static ScrnInfoRec scrn;
static ScreenRec screen;
static ExaDriverPtr driver;
static uint32_t pixels[64];
static struct poulsback_pixmap priv = {.map = pixels, .fd = -1, .pending = TRUE};
static PixmapRec pixmap = {.drawable = {.type = DRAWABLE_PIXMAP,
                                        .depth = 24,
                                        .bitsPerPixel = 32,
                                        .width = 8,
                                        .height = 8,
                                        .pScreen = &screen},
                           .devKind = 32,
                           .exa_driver_priv = &priv};
static WindowRec window = {
    .drawable = {.type = DRAWABLE_WINDOW, .depth = 24, .bitsPerPixel = 32, .pScreen = &screen}};
/* The last DMA_BUF_IOCTL_SYNC's flags and how many there were; EXA's CopyWindow fallbacks. */
static uint64_t sync_flags;
static int syncs, fallbacks;

void xf86Msg(MessageType type, const char *format, ...)
{
    (void)type;
    (void)format;
}

ScrnInfoPtr xf86ScreenToScrn(ScreenPtr s)
{
    (void)s;
    return &scrn;
}

/* Two CRTCs, on pipes 0 and 1: what each shows decides a demotion. */
static struct poulsback_crtc crtc_private[2] = {{.index = 0}, {.index = 1}};
static xf86CrtcRec crtc_records[2] = {{.scrn = &scrn, .driver_private = &crtc_private[0]},
                                      {.scrn = &scrn, .driver_private = &crtc_private[1]}};
static xf86CrtcPtr crtc_list[2] = {&crtc_records[0], &crtc_records[1]};
static xf86CrtcConfigRec crtc_config = {.num_crtc = 2, .crtc = crtc_list};

xf86CrtcConfigPtr XF86_CRTC_CONFIG_PTR(ScrnInfoPtr s)
{
    CHECK(s == &scrn);
    return &crtc_config;
}

/* X has freed EXA's privates (dixFreeScreenSpecificPrivates). */
static Bool privates_gone;
void *exaGetPixmapDriverPrivate(PixmapPtr p)
{
    CHECK(!privates_gone);
    return p->exa_driver_priv;
}

ExaDriverPtr exaDriverAlloc(void)
{
    return calloc(1, sizeof(ExaDriverRec));
}

Bool exaDriverInit(ScreenPtr s, ExaDriverPtr d)
{
    (void)s;
    driver = d;
    return TRUE;
}

Bool AddCallback(CallbackListPtr *list, CallbackProcPtr callback, void *data)
{
    (void)list;
    (void)callback;
    (void)data;
    return TRUE;
}

Bool DeleteCallback(CallbackListPtr *list, CallbackProcPtr callback, void *data)
{
    (void)list;
    (void)callback;
    (void)data;
    return TRUE;
}

Bool QueueWorkProc(Bool (*function)(ClientPtr, void *), ClientPtr client, void *closure)
{
    (void)function;
    (void)client;
    (void)closure;
    return TRUE;
}

BoxPtr RegionRects(RegionPtr region)
{
    return region->count ? region->rects : &region->extents;
}

BoxPtr RegionExtents(RegionPtr region)
{
    return &region->extents;
}

int RegionNumRects(RegionPtr region)
{
    return region->count ? region->count : 1;
}

Bool miModifyPixmapHeader(PixmapPtr p, int width, int height, int depth, int bpp, int devKind,
                          void *data)
{
    (void)width;
    (void)height;
    (void)depth;
    (void)bpp;
    (void)devKind;
    p->devPrivate.ptr = data;
    return TRUE;
}

/* BO_INFO's feature bits: 0 is a kernel from before them. */
static uint64_t bo_features;
static int solids, context_creates, submits_2d, context_errno, submit_errno, submit_errno_once;
/* The status of X's context's job snapshot (CONTEXT_FENCE): 1 done, 0 running, <0 failed. */
static int snapshot_status = 1;
static FbBits *solid_row; /* the last fill's first row */

void fbSolid(FbBits *dst, FbStride dstStride, int dstX, int bpp, int width, int height, FbBits and,
             FbBits xor)
{
    solids++;
    solid_row = dst;
    (void)dstStride;
    (void)dstX;
    (void)bpp;
    (void)width;
    (void)height;
    (void)and;
    (void)xor;
}

/* fb's copy, in the direction it is told; how many there were. */
static int blits;

void fbBlt(FbBits *src, FbStride srcStride, int srcX, FbBits *dst, FbStride dstStride, int dstX,
           int width, int height, int alu, FbBits pm, int bpp, Bool reverse, Bool upsidedown)
{
    CHECK(alu == GXcopy && pm == FB_ALLONES && bpp == 32 && width % 32 == 0);
    blits++;
    for (int i = 0; i < height; i++)
        for (int k = 0; k < width / 32; k++) {
            const int y = upsidedown ? height - 1 - i : i, x = reverse ? width / 32 - 1 - k : k;
            dst[y * dstStride + dstX / 32 + x] = src[y * srcStride + srcX / 32 + x];
        }
}

/* pixman's fill, on the rows it is given; how many there were. */
static int pixman_fills;

int pixman_fill(uint32_t *bits, int stride, int bpp, int x, int y, int width, int height,
                uint32_t pixel)
{
    CHECK(bpp == 32);
    pixman_fills++;
    for (int row = y; row < y + height; row++)
        for (int column = x; column < x + width; column++)
            bits[row * stride + column] = pixel;
    return TRUE;
}

static RegionRec gc_clip;

RegionPtr fbGetCompositeClip(GCPtr gc)
{
    (void)gc;
    return &gc_clip;
}

static int fb_fill_rects;

void fbPolyFillRect(DrawablePtr drawable, GCPtr gc, int n, xRectangle *rects)
{
    fb_fill_rects++;
    (void)drawable;
    (void)gc;
    (void)n;
    (void)rects;
}

void fbPolyPoint(DrawablePtr drawable, GCPtr gc, int mode, int n, DDXPointPtr points)
{
    (void)drawable;
    (void)gc;
    (void)mode;
    (void)n;
    (void)points;
}

void fbPolyLine(DrawablePtr drawable, GCPtr gc, int mode, int n, DDXPointPtr points)
{
    (void)drawable;
    (void)gc;
    (void)mode;
    (void)n;
    (void)points;
}

void fbPolySegment(DrawablePtr drawable, GCPtr gc, int n, xSegment *segments)
{
    (void)drawable;
    (void)gc;
    (void)n;
    (void)segments;
}

static Bool encode_jobs; /* the other tests' jobs name BOs of no size */
/* The last job as the kernel encodes it for the 2D core: each operation's words, one after another
 * (kernel/engine/poulsback_twod.c without its tiles and tails). */
static uint32_t twod_words[8][SGX535_2D_RASTER_COPY_WORDS];
static uint32_t twod_count;
static void encode_2d(const struct poulsback_submit_2d *s)
{
    const struct poulsback_2d_surface *surfaces = (const void *)(uintptr_t)s->surfaces;
    const struct poulsback_2d_op *ops = (const void *)(uintptr_t)s->ops;
    struct sgx535_2d_raster_surface views[POULSBACK_2D_MAX_SURFACES];
    for (uint32_t i = 0; i < s->surface_count; i++)
        views[i] = (struct sgx535_2d_raster_surface){
            .storage_id = surfaces[i].bo + 1u,
            .offset_bytes = surfaces[i].bo * 0x1000000u,
            .allocation_bytes = (uint64_t)surfaces[i].stride * surfaces[i].height,
            .width = surfaces[i].width,
            .height = surfaces[i].height,
            .stride_bytes = surfaces[i].stride,
            .format = (enum sgx535_2d_raster_format)surfaces[i].format};
    twod_count = 0;
    for (uint32_t i = 0; i < s->op_count && i < 8; i++) {
        const struct sgx535_2d_raster_rect to = {ops[i].rect.x, ops[i].rect.y, ops[i].rect.width,
                                                 ops[i].rect.height},
                                           from = {ops[i].src_x, ops[i].src_y, ops[i].rect.width,
                                                   ops[i].rect.height};
        const enum sgx535_2d_raster_rop rop = (enum sgx535_2d_raster_rop)ops[i].rop;
        size_t n = 0;
        CHECK((ops[i].kind == POULSBACK_2D_FILL
                   ? sgx535_2d_raster_fill(&views[ops[i].dst], &to, NULL, ops[i].pixel, rop,
                                           twod_words[i], SGX535_2D_RASTER_COPY_WORDS, &n)
                   : sgx535_2d_raster_copy(&views[ops[i].src], &from, &views[ops[i].dst], &to, NULL,
                                           rop, twod_words[i], SGX535_2D_RASTER_COPY_WORDS, &n)) ==
                  SGX535_2D_RASTER_OK &&
              n);
        twod_count++;
    }
}

int drmIoctl(int fd, unsigned long request, void *arg)
{
    (void)fd;
    if (request == DRM_IOCTL_PB_BO_INFO)
        ((struct poulsback_bo_info *)arg)->features = bo_features;
    if (request == DRM_IOCTL_PB_CONTEXT_CREATE) {
        context_creates++;
        if (context_errno) {
            errno = context_errno;
            return -1;
        }
    }
    if (request == DRM_IOCTL_PB_SUBMIT_2D) {
        submits_2d++;
        if (submit_errno_once) {
            errno = submit_errno_once;
            submit_errno_once = 0;
            return -1;
        }
        if (submit_errno) {
            errno = submit_errno;
            return -1;
        }
        if (encode_jobs)
            encode_2d(arg);
    }
    if (request == DRM_IOCTL_SYNCOBJ_CREATE)
        ((struct drm_syncobj_create *)arg)->handle = 5;
    if (request == DRM_IOCTL_PB_CONTEXT_FENCE)
        CHECK(((const struct poulsback_context_fence *)arg)->out_syncobj == 5);
    if (request == DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD)
        ((struct drm_syncobj_handle *)arg)->fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (request == SYNC_IOC_FILE_INFO)
        ((struct sync_file_info *)arg)->status = snapshot_status;
    if (request == DMA_BUF_IOCTL_SYNC) {
        sync_flags = ((const struct dma_buf_sync *)arg)->flags;
        syncs++;
    }
    return 0;
}

/* Exports fail unless prime_next names the fd the next one returns. */
static int prime_next = -1;

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
    (void)fd;
    (void)handle;
    (void)flags;
    if (prime_next < 0)
        return -1;
    *prime_fd = prime_next;
    prime_next = -1;
    return 0;
}

/* Pixmap BOs: refused with bo_errno unless bo_create_map names the next one's storage; the last
 * request's flags; the BO a recycle released. */
static void *bo_create_map;
static int bo_errno = EINVAL;
static uint32_t bo_flags;
static struct poulsback_pixmap *recycled;
static int recycles;

Bool poulsback_pixmap_create_bo(struct poulsback *pb, struct poulsback_pixmap *p, size_t size,
                                uint32_t flags)
{
    (void)pb;
    bo_flags = flags;
    if (!bo_create_map)
        return errno = bo_errno, FALSE;
    p->map = bo_create_map;
    p->size = size;
    p->handle = 77;
    p->gpu_va = 0x1000;
    p->flags = flags & ~POULSBACK_BO_NO_WAIT;
    p->bo_class = POULSBACK_BO_CLASS_2D;
    bo_create_map = NULL;
    return TRUE;
}

void poulsback_pixmap_release_bo(struct poulsback *pb, struct poulsback_pixmap *p)
{
    (void)pb;
    (void)p;
}

void poulsback_pixmap_recycle_bo(struct poulsback *pb, struct poulsback_pixmap *p)
{
    (void)pb;
    recycled = p;
    recycles++;
    p->map = NULL;
}

Bool poulsback_render_init(struct poulsback *pb, ExaDriverPtr d)
{
    (void)pb;
    (void)d;
    return TRUE;
}

void poulsback_render_screen_init(struct poulsback *pb, ScreenPtr s)
{
    (void)pb;
    (void)s;
}

void poulsback_render_close(struct poulsback *pb)
{
    (void)pb;
}

Bool poulsback_render_target_fits(enum sgx_use_core core, PixmapPtr p,
                                  const struct poulsback_pixmap *record)
{
    (void)core;
    CHECK(record == p->exa_driver_priv);
    return p->drawable.width <= 2048 && p->drawable.height <= 2048 &&
           p->devKind == ((p->drawable.width + 31) & ~31) * 4;
}

/* Render's copies and fills (SRC: NULL): each call, of which render_take operations are drawn; with
 * render_lost the result is unknown and the GPU lost. */
static struct render_call {
    PixmapPtr src, dst;
    struct poulsback_2d_op ops[4];
    uint32_t count;
} render_calls[8];
static uint32_t render_count, render_take = UINT32_MAX;
static Bool render_lost;

uint32_t poulsback_render_copy(struct poulsback *pb, PixmapPtr src, PixmapPtr dst,
                               const struct poulsback_2d_op *ops, uint32_t count,
                               unsigned long *accepted)
{
    CHECK(pb->accel && !pb->closing && render_count < 8 && count && count <= 4);
    struct render_call *call = &render_calls[render_count++];
    *call = (struct render_call){.src = src, .dst = dst, .count = count};
    memcpy(call->ops, ops, count * sizeof(*ops));
    if (render_lost) {
        poulsback_exa_lost(pb, EFAULT);
        return count;
    }
    if (render_take) {
        ++*accepted;
        if (src)
            ((struct poulsback_pixmap *)src->exa_driver_priv)->pending = TRUE;
        ((struct poulsback_pixmap *)dst->exa_driver_priv)->pending = TRUE;
    }
    return min(count, render_take);
}
uint32_t poulsback_render_fill(struct poulsback *pb, PixmapPtr dst,
                               const struct poulsback_2d_op *ops, uint32_t count,
                               unsigned long *accepted)
{
    for (uint32_t i = 0; i < count; i++)
        CHECK(ops[i].kind == POULSBACK_2D_FILL && ops[i].rop == GXcopy &&
              ops[i].pixel == ops->pixel);
    return poulsback_render_copy(pb, NULL, dst, ops, count, accepted);
}
/* What the engine answers of the 3D core's jobs. */
static Bool render_failed;
Bool poulsback_render_jobs_failed(struct poulsback *pb)
{
    if (render_failed)
        poulsback_exa_lost(pb, EIO);
    return pb->lost;
}
/* The pixels over which an idle pixmap's copy is the 3D core's, and what it was asked last. */
#define ROUTE_COPY 40
static uint64_t route_px, route_band_px;
bool poulsback_route_copy(uint64_t px, uint64_t band_px)
{
    route_px = px;
    route_band_px = band_px;
    return px > ROUTE_COPY;
}

/* The screen's BlockHandler copies to extended CRTCs (poulsback_display.c); never run here. */
void poulsback_display_copy_extended(ScreenPtr s)
{
    (void)s;
    fprintf(stderr, "FAIL: %s called\n", __func__);
    exit(1);
}

static PixmapPtr window_pixmap(WindowPtr w)
{
    (void)w;
    return &pixmap;
}

/* EXA's CopyWindow when its copy falls back (ExaCheckCopyWindow): the window's pixmap prepared
 * as the source only, fb's copy within it, the access finished. */
static void exa_copy_window(WindowPtr w, DDXPointRec origin, RegionPtr region)
{
    PixmapPtr p = screen.GetWindowPixmap(w);
    (void)origin;
    (void)region;
    CHECK(driver->PrepareAccess(p, EXA_PREPARE_SRC));
    ((uint32_t *)p->devPrivate.ptr)[0] = ((uint32_t *)p->devPrivate.ptr)[9];
    fallbacks++;
}

/* A source prepare of the pixmap, whose BO has a GPU reader left and no writer: a read that
 * neither waits nor changes the generation. */
static void check_read(void)
{
    uint32_t generation = priv.generation;
    int before = syncs;
    priv.pending = TRUE;
    CHECK(driver->PrepareAccess(&pixmap, EXA_PREPARE_SRC));
    CHECK(pixmap.devPrivate.ptr == pixels);
    CHECK(syncs == before);
    CHECK(priv.generation == generation);
}

/* No GPU engine (its bring-up failed cleanly, CONTEXT_CREATE -ENOMEM): a queued 2D
 * job is drawn by fb, nothing is submitted, the screen keeps running, and the
 * next flush asks for a context again. */
static void check_absent_engine(struct poulsback *pb)
{
    static uint32_t fill_pixels[64];
    static struct poulsback_pixmap fill = {.map = fill_pixels, .fd = -1};
    context_errno = ENOMEM;
    for (int round = 1; round <= 2; round++) {
        prime_next = open("/dev/null", O_RDONLY | O_CLOEXEC); /* the fill BO's dma-buf */
        CHECK(prime_next >= 0);
        job.surface_count = 1;
        job.privs[0] = &fill;
        job.surfaces[0].stride = 32;
        job.ops[0] = (struct poulsback_2d_op){
            .kind = POULSBACK_2D_FILL, .rop = GXcopy, .rect = {0, 0, 4, 2}};
        job.op_count = 1;
        poulsback_exa_flush(pb);
        CHECK(solids == round && context_creates == 2 * round && submits_2d == 0);
        CHECK(!job.op_count && !job.surface_count && !pb->context && pb->accel);
        /* the context's refusal comes before the export: nothing exported */
        CHECK(fill.fd == -1 && prime_next >= 0);
        close(prime_next);
        prime_next = -1;
    }
    context_errno = 0;
}

/* One fill job into OWN (its BO HANDLE), open. */
static void open_fill_job(struct poulsback_pixmap *own, uint32_t handle)
{
    job.bo_count = 1;
    job.bos[0] = (struct poulsback_submit_bo){handle, 0};
    job.surface_count = 1;
    job.privs[0] = own;
    job.surfaces[0].stride = 32;
    job.ops[0] =
        (struct poulsback_2d_op){.kind = POULSBACK_2D_FILL, .rop = GXcopy, .rect = {0, 0, 4, 2}};
    job.op_count = 1;
    own->queued = TRUE;
}

/* A job's BO has a dma-buf before the job is submitted, and X's own BO gives it back once a wait
 * finds it idle: a pixmap a job once named keeps no fd (X ran out of fds). An export
 * refused (EMFILE) leaves no job without a fence: fb draws it (the job was submitted and
 * CPU accesses then skipped the wait). A client's re-import of X's export (the same GEM handle)
 * submits X's open job naming that handle before its CPU access. */
static void check_job_fences(struct poulsback *pb)
{
    static uint32_t store[64];
    static struct poulsback_pixmap own = {.map = store, .fd = -1, .handle = 88};
    PixmapRec p = pixmap;
    int fence[2];
    p.exa_driver_priv = &own;
    CHECK(pipe(fence) == 0);
    /* exported at the job, closed by the access that finds the BO idle (the pipe has room) */
    prime_next = fence[1];
    int submits = submits_2d, before = solids;
    open_fill_job(&own, own.handle);
    poulsback_exa_flush(pb);
    CHECK(submits_2d == submits + 1 && solids == before && own.pending && own.fd == fence[1]);
    CHECK(driver->PrepareAccess(&p, EXA_PREPARE_SRC));
    CHECK(!own.pending && own.fd == -1 && fcntl(fence[1], F_GETFD) == -1 && errno == EBADF);
    /* no dma-buf for the next job: fb draws it, nothing pending without a fence */
    open_fill_job(&own, own.handle);
    poulsback_exa_flush(pb);
    CHECK(submits_2d == submits + 1 && solids == before + 1 && !own.pending && own.fd == -1);
    CHECK(pb->accel && !own.queued && !job.op_count);
    /* X's export A and a client's re-import B of one BO: B's access submits A's job first */
    static struct poulsback_pixmap a = {.map = store, .handle = 90, .shared = TRUE, .listed = TRUE},
                                   b = {.map = store, .handle = 90, .shared = TRUE, .listed = TRUE};
    PixmapRec imported = pixmap;
    imported.exa_driver_priv = &b;
    a.fd = fcntl(fence[0], F_DUPFD_CLOEXEC, 0);
    b.fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(a.fd >= 0 && b.fd >= 0);
    open_fill_job(&a, a.handle);
    CHECK(driver->PrepareAccess(&imported, EXA_PREPARE_SRC));
    CHECK(submits_2d == submits + 2 && !a.queued && !job.op_count && a.pending);
    close(a.fd);
    close(b.fd);
    close(fence[0]);
}

/* The server's shared-memory fences (miSyncShmScreenInit) and what the open job held as one woke its
 * client: a client that waits for the fence draws from the pixmap at once. */
static SyncScreenFuncsRec sync_funcs;
static int fences_triggered;
static uint32_t unsent;
static void server_set_triggered(SyncFence *fence)
{
    CHECK(fence->pScreen == &screen);
    fences_triggered++;
    unsent = job.op_count;
}
static void server_create_fence(ScreenPtr s, SyncFence *fence, Bool triggered)
{
    (void)triggered;
    fence->pScreen = s;
    fence->funcs.SetTriggered = server_set_triggered;
}
SyncScreenFuncsPtr miSyncGetScreenFuncs(ScreenPtr s)
{
    CHECK(s == &screen);
    return &sync_funcs;
}
static void check_sync_fences(struct poulsback *pb)
{
    static uint32_t store[64];
    static struct poulsback_pixmap own = {.map = store, .handle = 97};
    SyncFence fence;
    own.fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(own.fd >= 0);
    sync_funcs.CreateFence = server_create_fence;
    sync_funcs.CreateFence(&screen, &fence, FALSE);
    const int submits = submits_2d;
    open_fill_job(&own, own.handle);
    fence.funcs.SetTriggered(&fence); /* the server alone: the job is still X's */
    CHECK(fences_triggered == 1 && unsent == 1 && submits_2d == submits);
    /* a new generation sets the server's functions and the DDX's over them again */
    for (int generation = 1; generation <= 2; generation++) {
        sync_funcs.CreateFence = server_create_fence;
        poulsback_exa_sync_init(&screen);
        sync_funcs.CreateFence(&screen, &fence, FALSE);
        CHECK(submits_2d == submits + generation - 1);
        if (generation == 2)
            open_fill_job(&own, own.handle);
        fence.funcs.SetTriggered(&fence);
        CHECK(fences_triggered == 1 + generation && !unsent && submits_2d == submits + generation);
    }
    fence.funcs.SetTriggered(&fence); /* nothing open: no job */
    CHECK(fences_triggered == 4 && submits_2d == submits + 2 && own.pending);
    close(own.fd);
    own.fd = -1;
    own.pending = FALSE;
    CHECK(pb->accel);
}

/* A destroyed pixmap leaves the GetImage staging copy: a new record at its address is not served
 * the dead pixmap's pixels. */
static void check_staged_destroy(void)
{
    struct poulsback_pixmap *dead = calloc(1, sizeof(*dead));
    CHECK(dead);
    dead->fd = -1;
    staged = dead;
    staged_generation = dead->generation;
    staged_x = staged_y = 0;
    staged_w = staged_h = 8;
    CHECK(staged_holds(dead, 0, 0, 8, 8));
    driver->DestroyPixmap(&screen, dead);
    CHECK(!staged);
}

/* GetImage's staging pixmap: one too small for the next request, and a new one without a 2D BO, go
 * with their buffers. */
static uint32_t staging_pixels[512 * 64];
static int stagings, stagings_freed;
static uint32_t staging_class;

static PixmapPtr create_staging(ScreenPtr s, int width, int height, int depth, unsigned hint)
{
    PixmapPtr p = calloc(1, sizeof(*p));
    struct poulsback_pixmap *record = calloc(1, sizeof(*record));
    (void)hint;
    CHECK(p && record && (size_t)width * (size_t)height * 4 <= sizeof(staging_pixels));
    *record = (struct poulsback_pixmap){
        .map = staging_pixels, .fd = -1, .handle = 90, .bo_class = staging_class};
    p->drawable = (DrawableRec){.type = DRAWABLE_PIXMAP,
                                .depth = (unsigned char)depth,
                                .bitsPerPixel = 32,
                                .width = (unsigned short)width,
                                .height = (unsigned short)height,
                                .pScreen = s};
    p->refcnt = 1;
    p->devKind = width * 4;
    p->exa_driver_priv = record;
    stagings++;
    return p;
}

static Bool destroy_staging(PixmapPtr p)
{
    CHECK(p->refcnt == 1 && !p->exa_driver_priv);
    free(p);
    stagings_freed++;
    return TRUE;
}

static void check_staging_replaced(struct poulsback *pb)
{
    static uint32_t wc_pixels[512 * 64], image[512 * 32];
    struct poulsback_pixmap own = {.map = wc_pixels,
                                   .fd = -1,
                                   .handle = 91,
                                   .flags = POULSBACK_BO_CPU_WC,
                                   .bo_class = POULSBACK_BO_CLASS_2D};
    PixmapRec p = pixmap;
    p.drawable.width = 512;
    p.drawable.height = 64;
    p.devKind = 2048;
    p.exa_driver_priv = &own;
    screen.CreatePixmap = create_staging;
    screen.DestroyPixmap = destroy_staging;
    staging_class = POULSBACK_BO_CLASS_2D;
    stagings = stagings_freed = 0;
    if (!pb->twod) { /* a failed copy leaves the read to the pixmap, and is the GPU's loss */
        render_failed = TRUE;
        CHECK(!driver->DownloadFromScreen(&p, 0, 0, 128, 32, (char *)image, 512) && pb->lost);
        render_failed = pb->lost = FALSE;
        pb->accel = TRUE;
        dixDestroyPixmap(staging, 0);
        staging = NULL;
        stagings = stagings_freed = 0;
        render_count = 0;
    }
    const int before = recycles;
    CHECK(driver->DownloadFromScreen(&p, 0, 0, 128, 32, (char *)image, 512));
    CHECK(stagings == 1 && recycles == before);
    CHECK(driver->DownloadFromScreen(&p, 0, 0, 256, 32, (char *)image, 1024));
    CHECK(stagings == 2 && stagings_freed == 1 && recycles == before + 1);
    staging_class = 0;
    CHECK(!driver->DownloadFromScreen(&p, 0, 0, 512, 32, (char *)image, 2048));
    CHECK(stagings == 3 && stagings_freed == 3 && recycles == before + 3 && !staging);
    if (!pb->twod)
        CHECK(render_count == 2 && render_calls[1].src == &p && render_calls[1].count == 1 &&
              render_calls[1].ops[0].rect.width == 256 && render_calls[1].ops[0].rect.height == 64);
    screen.CreatePixmap = NULL;
    screen.DestroyPixmap = NULL;
}

/* A front's record freed after X's EXA privates, before the driver's CloseScreen: the open job that
 * names it is sent while the record lives, the job's dma-buf closes, and the BO stays the front's.
 * A job that the kernel refuses, or that finds the GPU lost, is drawn by fb into the front's memory
 * first, and nothing names the record after it. */
static void check_free_wrapped(struct poulsback *pb)
{
    static uint32_t store[64];
    static const struct {
        int submit_errno;
        Bool drawn, lost;
    } cases[] = {{0, FALSE, FALSE}, {ENOENT, TRUE, FALSE}, {EBUSY, TRUE, TRUE}};
    for (unsigned k = 0; k < ARRAY_SIZE(cases); k++) {
        struct poulsback_pixmap *record = calloc(1, sizeof(*record));
        CHECK(record);
        *record = (struct poulsback_pixmap){.map = store, .fd = -1, .handle = 92, .front = TRUE};
        const int submits = submits_2d, before = recycles, drawn = solids,
                  fence = open("/dev/null", O_RDWR | O_CLOEXEC);
        CHECK(fence >= 0);
        prime_next = fence;
        submit_errno = cases[k].submit_errno;
        solid_row = NULL;
        watched.at = record, watched.bytes = sizeof(*record), watched.frees = 0;
        open_fill_job(record, record->handle);
        privates_gone = TRUE;
        poulsback_exa_free_wrapped(&screen, record);
        privates_gone = FALSE;
        submit_errno = 0;
        watched.at = NULL;
        CHECK(watched.frees == 1);
        free(record);
        CHECK(submits_2d == submits + 1 && !job.op_count && !job.surface_count);
        CHECK(solids == drawn + cases[k].drawn && solid_row == (cases[k].drawn ? store : NULL));
        CHECK(pb->accel == !cases[k].lost && pb->lost == cases[k].lost);
        CHECK(fcntl(fence, F_GETFD) == -1 && errno == EBADF && recycles == before);
        pb->accel = TRUE;
        pb->lost = FALSE;
    }
    poulsback_exa_free_wrapped(&screen, NULL);
}

/* A finished job's fence says nothing of its success: X's context snapshot does. Done or
 * running is no failure; an error is the GPU's loss. */
static void check_jobs_failed(struct poulsback *pb)
{
    pb->context = 3;
    jobs++;
    CHECK(!poulsback_exa_jobs_failed(pb) && pb->context_syncobj == 5);
    snapshot_status = -EIO; /* a clean snapshot stands until X submits another job */
    CHECK(!poulsback_exa_jobs_failed(pb));
    jobs++;
    snapshot_status = 0;
    CHECK(!poulsback_exa_jobs_failed(pb));
    snapshot_status = -EIO;
    CHECK(poulsback_exa_jobs_failed(pb) && pb->lost && !pb->accel);
    snapshot_status = 1;
    CHECK(poulsback_exa_jobs_failed(pb)); /* lost stays lost */
    pb->lost = FALSE;
    pb->accel = TRUE;
    pb->context = 0;
}

/* An Over and the turned copies join X's open job as SUBMIT_2D's operations; refused, they are drawn
 * by pixman with the pixels the 2D core gives them. */
static void check_transfers(struct poulsback *pb)
{
    enum { W = 32, H = 16 };
    static uint32_t from[W * H], to[W * H], want[W * H];
    static struct poulsback_pixmap s = {.map = from, .fd = -1, .handle = 92},
                                   d = {.map = to, .fd = -1, .handle = 93};
    PixmapRec src = pixmap, dst = pixmap;
    s.bo_class = d.bo_class = POULSBACK_BO_CLASS_2D;
    src.exa_driver_priv = &s, dst.exa_driver_priv = &d;
    src.drawable.depth = 32;
    src.drawable.width = dst.drawable.width = W;
    src.drawable.height = dst.drawable.height = H;
    src.devKind = dst.devKind = W * 4;
    CHECK(pb->twod_turn && pb->twod_over && poulsback_exa_transfers(pb, &src, &dst));
    CHECK(!poulsback_exa_transfers(pb, &src, &src));
    for (unsigned over = 0; over < 2; over++) {
        /* A 5 x 9 rectangle at (3, 2) from (7, 4), turned or not; an Over also reads outside. */
        const BoxRec box = {3, 2, 8, 11};
        const int sx = over ? -2 : 7, sy = 4, submits = submits_2d;
        for (int i = 0; i < W * H; i++) {
            /* nothing, opaque, and every alpha between */
            const uint32_t a = i % 5 ? (uint32_t)i * 29 & 255 : 255;
            from[i] = !(i % 3) ? 0u
                      : over   ? a << 24 | (a / 2) << 16 | (a / 3) << 8 | a
                               : 0xff000000u | (uint32_t)i * 0x010305u;
            to[i] = want[i] = 0xff000000u | (uint32_t)i * 0x050301u;
        }
        for (int y = 0; y < 9; y++)
            for (int x = 0; x < 5; x++) {
                const int u = sx + (over ? x : 4 - x), v = sy + (over ? y : 8 - y);
                if (u < 0)
                    continue;
                const uint32_t s4 = from[v * W + u], rest = over ? 255 - (s4 >> 24) : 0;
                uint32_t *const at = &want[(2 + y) * W + 3 + x], under = *at;
                *at = s4;
                for (int c = 0; c < 24; c += 8) { /* each product to the nearest, as pixman */
                    const uint32_t t = (under >> c & 255) * rest + 128;
                    *at += ((t + (t >> 8)) >> 8) << c;
                }
            }
        src.drawable.depth = over ? 32 : 24;
        poulsback_exa_transfer(pb, &src, &dst, over ? POULSBACK_2D_OVER : POULSBACK_2D_COPY,
                               over ? 0 : POULSBACK_2D_TURN_180, &box, sx, sy);
        CHECK(job.op_count == 1 && job.surface_count == 2 && s.queued && d.queued);
        const struct poulsback_2d_op *o = &job.ops[0];
        CHECK(o->kind == (over ? POULSBACK_2D_OVER : POULSBACK_2D_COPY) &&
              o->flags == (over ? 0 : POULSBACK_2D_TURN_180) && o->rop == (over ? 0 : GXcopy) &&
              !o->pixel);
        CHECK(job.surfaces[o->src].format == POULSBACK_2D_ARGB8888 &&
              job.surfaces[o->dst].format == POULSBACK_2D_ARGB8888);
        poulsback_exa_flush(pb); /* no dma-buf: the job is not submitted */
        CHECK(submits_2d == submits && !job.op_count && pb->accel);
        for (int i = 0; i < W * H; i++)
            CHECK(!((to[i] ^ want[i]) & 0xffffffu));
    }
    /* A large one goes in strips that the kernel takes and one job holds. */
    static uint32_t large[2][512 * 300];
    s.map = large[0], d.map = large[1];
    src.drawable.width = dst.drawable.width = 512;
    src.drawable.height = dst.drawable.height = 300;
    src.devKind = dst.devKind = 512 * 4;
    for (int i = 0; i < 512 * 300; i++)
        large[0][i] = 0xff000000u | (uint32_t)i;
    for (unsigned over = 0; over < 2; over++) {
        const BoxRec all = {0, 0, 512, 300};
        const int flushed = submits_2d;
        poulsback_exa_transfer(pb, &src, &dst, over ? POULSBACK_2D_OVER : POULSBACK_2D_COPY,
                               over ? 0 : POULSBACK_2D_TURN_180, &all, 0, 0);
        CHECK(job.op_count == 3 && submits_2d == flushed);
        for (uint32_t i = 0; i < job.op_count; i++)
            CHECK(job.ops[i].rect.width * job.ops[i].rect.height <= POULSBACK_2D_MAX_SLOW_PIXELS);
        poulsback_exa_flush(pb);
        for (int i = 0; i < 512 * 300; i++)
            CHECK(!((large[1][i] ^ large[0][over ? i : 512 * 300 - 1 - i]) & 0xffffffu));
    }
}

/* SUBMIT_2D's results as the UAPI classes them: invalid (ENOENT) is drawn by fb once,
 * "possibly queued" (EFAULT) is pending and never drawn twice, unavailable (EBUSY) turns 2D off. */
static void check_submit_classes(struct poulsback *pb)
{
    static uint32_t store[64];
    static struct poulsback_pixmap own = {.map = store, .handle = 91};
    own.fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(own.fd >= 0);
    int submits = submits_2d, before = solids;
    submit_errno = ENOENT;
    open_fill_job(&own, own.handle);
    poulsback_exa_flush(pb);
    CHECK(submits_2d == submits + 1 && solids == before + 1 && !own.pending && pb->accel);
    CHECK(own.fd == -1); /* refused: its fence went back */
    own.fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    submit_errno = EFAULT;
    open_fill_job(&own, own.handle);
    poulsback_exa_flush(pb);
    CHECK(submits_2d == submits + 2 && solids == before + 1 && own.pending && pb->accel);
    own.pending = FALSE;
    submit_errno = EBUSY;
    CHECK(own.fd >= 0); /* possibly queued: its fence stays */
    open_fill_job(&own, own.handle);
    poulsback_exa_flush(pb);
    CHECK(submits_2d == submits + 3 && solids == before + 2 && !own.pending && !pb->accel);
    CHECK(pb->lost && own.fd == -1);
    submit_errno = 0;
    pb->accel = TRUE;
    pb->lost = FALSE;
    /* a refused job's new fence goes back at once (no fd left on a BO no job holds) */
    own.fd = -1;
    prime_next = open("/dev/null", O_RDONLY | O_CLOEXEC);
    const int refused_fence = prime_next;
    submit_errno = ENOENT;
    open_fill_job(&own, own.handle);
    poulsback_exa_flush(pb);
    CHECK(own.fd == -1 && !own.pending && fcntl(refused_fence, F_GETFD) == -1 && errno == EBADF);
    submit_errno = 0;
    /* capacity, then a retry: its wait finds the earlier job done and gives the fence back, so the
     * retry exports it again before submitting (a pending BO always has a fence) */
    int fence[2];
    CHECK(pipe(fence) == 0);
    own.fd = fence[1]; /* room: idle */
    own.pending = TRUE;
    prime_next = open("/dev/null", O_RDONLY | O_CLOEXEC);
    const int retry_fence = prime_next;
    submits = submits_2d;
    submit_errno_once = ENOSPC;
    open_fill_job(&own, own.handle);
    poulsback_exa_flush(pb);
    CHECK(submits_2d == submits + 2 && own.pending && own.fd == retry_fence);
    CHECK(fcntl(fence[1], F_GETFD) == -1 && errno == EBADF);
    close(own.fd);
    own.fd = -1;
    own.pending = FALSE;
    close(fence[0]);
}

/* X's own WB pixmap moves to a WC SCANOUT BO (NO_WAIT asked, not kept) with its pixels, a new
 * generation and the old BO recycled; a refused BO leaves it, asked for again after a capacity
 * error (ENOSPC, ENOMEM) and never after another refusal; a client's buffer never moves. */
static void check_promote(struct poulsback *pb)
{
    static uint32_t old_pixels[64], new_pixels[64];
    static struct poulsback_pixmap own = {
        .map = old_pixels, .fd = -1, .size = sizeof(old_pixels), .bo_class = POULSBACK_BO_CLASS_2D};
    PixmapRec p = pixmap;
    const uint32_t generation = own.generation;
    p.exa_driver_priv = &own;
    for (unsigned i = 0; i < 64; i++)
        old_pixels[i] = 0x01020304u * i;
    bo_errno = ENOSPC;
    CHECK(!poulsback_exa_promote_scanout(pb, &p));
    CHECK(bo_flags == (POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC | POULSBACK_BO_NO_WAIT));
    CHECK(own.map == old_pixels && !own.flags && !own.fb_refused && !own.promoted && !recycled);
    bo_errno = ENOMEM; /* the kernel's memory after the charge: asked again later */
    CHECK(!poulsback_exa_promote_scanout(pb, &p));
    CHECK(own.map == old_pixels && !own.flags && !own.fb_refused && !own.promoted && !recycled);
    bo_errno = EINVAL;
    CHECK(!poulsback_exa_promote_scanout(pb, &p));
    CHECK(own.map == old_pixels && !own.flags && own.fb_refused && !own.promoted && !recycled);
    own.fb_refused = FALSE;
    bo_create_map = new_pixels;
    CHECK(poulsback_exa_promote_scanout(pb, &p));
    CHECK(own.map == new_pixels && own.flags == (POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC) &&
          own.promoted);
    CHECK(own.handle == 77 && own.gpu_va == 0x1000 && own.generation == generation + 1);
    CHECK(recycled == &own && !memcmp(new_pixels, old_pixels, sizeof(new_pixels)));
    /* scanout already, or a client's buffer: nothing moves */
    recycled = NULL;
    bo_create_map = new_pixels; /* a BO is to be had, and not asked for */
    CHECK(!poulsback_exa_promote_scanout(pb, &p) && !recycled && bo_create_map);
    own.flags = 0;
    own.shared = TRUE;
    CHECK(!poulsback_exa_promote_scanout(pb, &p) && !recycled && bo_create_map);
    bo_create_map = NULL;
}

/* A client's buffer marks what it is copied or composited into, and so does a pixmap marked within
 * POULSBACK_CLIENT_PIXELS_MS; X's own unmarked pixmaps, and older marks, mark nothing. */
static void check_client_pixels(void)
{
    static struct poulsback_pixmap client = {.fd = -1, .shared = TRUE}, window_px = {.fd = -1},
                                   root = {.fd = -1}, other = {.fd = -1};
    PixmapRec c = pixmap, w = pixmap, r = pixmap, o = pixmap;
    c.exa_driver_priv = &client;
    w.exa_driver_priv = &window_px;
    r.exa_driver_priv = &root;
    o.exa_driver_priv = &other;
    poulsback_exa_pass_client_pixels(&o, &r, 100);
    poulsback_exa_pass_client_pixels(NULL, &r, 100);
    CHECK(!root.client_pixels && !other.client_pixels);
    poulsback_exa_pass_client_pixels(&c, &w, 100);
    CHECK(window_px.client_pixels && window_px.client_ms == 100 && !client.client_pixels);
    /* a marked pixmap passes the client's time, not its own copy's */
    poulsback_exa_pass_client_pixels(&w, &r, 100 + POULSBACK_CLIENT_PIXELS_MS);
    CHECK(root.client_pixels && root.client_ms == 100);
    CHECK(poulsback_exa_client_pixels(&root, 100 + POULSBACK_CLIENT_PIXELS_MS));
    CHECK(!poulsback_exa_client_pixels(&root, 101 + POULSBACK_CLIENT_PIXELS_MS));
    /* a newer client frame renews it; an older or self copy does not */
    poulsback_exa_pass_client_pixels(&c, &w, 500);
    poulsback_exa_pass_client_pixels(&w, &r, 600);
    CHECK(root.client_ms == 500);
    window_px.client_ms = 200;
    poulsback_exa_pass_client_pixels(&w, &r, 600);
    poulsback_exa_pass_client_pixels(&r, &r, 700);
    CHECK(root.client_ms == 500);
    /* the window's mark is too old to pass on */
    poulsback_exa_pass_client_pixels(&w, &o, 201 + POULSBACK_CLIENT_PIXELS_MS);
    CHECK(!other.client_pixels);
    /* A stale mark 2^31 ms or more old (the u32 clock's half) gives way to a new frame */
    {
        const uint32_t later = 500u + (UINT32_C(1) << 31) + 1000u;
        poulsback_exa_pass_client_pixels(&c, &w, later);
        poulsback_exa_pass_client_pixels(&w, &r, later);
        CHECK(root.client_ms == later && poulsback_exa_client_pixels(&root, later));
    }
}

/* A promoted pixmap without recent client pixels moves back to a WB BO: one 2D copy into a new WB
 * pixmap whose BO it takes over with the copy's fence pending, its own released; unless a CRTC
 * on either pipe shows it (its id for that pipe), its id for either pipe is in the pending flip,
 * what an enabled CRTC shows is unknown, a client may hold it, its mark is recent, or no WB pixmap
 * is had. */
static uint32_t wb_pixels[64];
static struct poulsback_pixmap wb_priv;
static PixmapRec wb_pixmap;
static int wb_creates, wb_releases, wb_destroys;

static PixmapPtr create_wb(ScreenPtr s, int width, int height, int depth, unsigned hint)
{
    (void)s;
    (void)hint;
    wb_creates++;
    if (!wb_pixmap.drawable.pScreen)
        return NULL;
    wb_priv = (struct poulsback_pixmap){.map = wb_pixels,
                                        .fd = -1,
                                        .size = sizeof(wb_pixels),
                                        .handle = 78,
                                        .bo_class = POULSBACK_BO_CLASS_2D};
    wb_pixmap.exa_driver_priv = &wb_priv;
    wb_pixmap.refcnt = 1;
    wb_pixmap.drawable.width = (unsigned short)width;
    wb_pixmap.drawable.height = (unsigned short)height;
    wb_pixmap.drawable.depth = (unsigned char)depth;
    return &wb_pixmap;
}

void exa_pixmap_destroyed(PixmapPtr p)
{
    if (p == &wb_pixmap)
        wb_releases++;
    else
        driver->DestroyPixmap(&screen, p->exa_driver_priv);
    p->exa_driver_priv = NULL;
}

static Bool destroy_wb(PixmapPtr p)
{
    CHECK(p == &wb_pixmap && p->refcnt == 1 && !p->exa_driver_priv);
    wb_destroys++;
    return TRUE;
}

static void check_demote(struct poulsback *pb)
{
    wb_creates = wb_releases = wb_destroys = 0;
    render_count = 0;
    static uint32_t wc_pixels[64];
    static struct poulsback_pixmap own;
    own = (struct poulsback_pixmap){.map = wc_pixels,
                                    .fd = -1,
                                    .size = sizeof(wc_pixels),
                                    .handle = 79,
                                    .flags = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC,
                                    .bo_class = POULSBACK_BO_CLASS_2D,
                                    .promoted = TRUE,
                                    .fb = {5, 6},
                                    .client_pixels = TRUE,
                                    .client_ms = 1000};
    PixmapRec p = pixmap;
    p.drawable.width = 32;
    p.drawable.height = 2;
    p.devKind = 128;
    p.exa_driver_priv = &own;
    wb_pixmap = p;
    wb_pixmap.exa_driver_priv = &wb_priv;
    screen.CreatePixmap = create_wb;
    screen.DestroyPixmap = destroy_wb;
    const uint32_t stale = 1001 + POULSBACK_CLIENT_PIXELS_MS;
    recycled = NULL;
    struct poulsback_crtc *a = &crtc_private[0], *b = &crtc_private[1];
    crtc_records[0].enabled = crtc_records[1].enabled = TRUE;
    a->shown = 5; /* shown on pipe 0 */
    b->shown = 9;
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale));
    a->shown = 0; /* unknown on an enabled CRTC */
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale));
    a->shown = 9;
    b->shown = 6; /* the other pipe shows it */
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale));
    b->shown = 0; /* unknown on the other enabled CRTC */
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale));
    crtc_records[1].enabled = FALSE;
    b->front = 7; /* off, but its front stayed */
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale));
    b->front = 0;
    a->shown = 0; /* nothing shown is known */
    crtc_records[0].enabled = FALSE;
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale));
    crtc_records[0].enabled = TRUE;
    a->shown = 9;
    for (uint32_t pipe = 0; pipe < POULSBACK_PIPES; pipe++) {
        pb->flip.pending = 1u << pipe; /* in flight on either pipe of the group, to its id */
        pb->flip.fb[pipe] = 5 + pipe;
        CHECK(!poulsback_exa_demote_scanout(pb, &p, stale));
    }
    pb->flip.pending = 0;
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale - 1)); /* recent */
    own.listed = TRUE;                                       /* a client may hold it */
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale));
    own.listed = FALSE;
    own.shared = TRUE;
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale));
    own.shared = FALSE;
    CHECK(!wb_creates && !recycled && own.promoted && own.map == wc_pixels);
    wb_pixmap.drawable.pScreen = NULL; /* no WB pixmap */
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale) && wb_creates == 1 && !recycled);
    wb_pixmap.drawable.pScreen = &screen;
    /* no dma-buf for the copy's fence: nothing moves */
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale) && wb_destroys == 1 && wb_releases == 1 &&
          !recycled);
    int fence[2];
    CHECK(pipe(fence) == 0);
    close(fence[1]);
    prime_next = fence[0];
    const int source_fence = open("/dev/null", O_RDONLY | O_CLOEXEC); /* the copy's source's */
    CHECK(source_fence >= 0);
    own.fd = source_fence;
    const int submits = submits_2d;
    CHECK(poulsback_exa_demote_scanout(pb, &p, stale));
    close(source_fence);
    CHECK(submits_2d == submits + pb->twod && render_count == !pb->twod && wb_creates == 3 &&
          wb_destroys == 2 && wb_releases == 2 && own.fd == fence[0] && !wb_priv.map &&
          wb_priv.fd == -1);
    CHECK(recycled == &own && own.map == wb_pixels && own.handle == 78 && !own.flags &&
          !own.promoted && !poulsback_fb_any(own.fb) && own.pending && !own.queued);
    CHECK(!poulsback_exa_demote_scanout(pb, &p, stale)); /* WB already */
    close(own.fd);
    own.fd = -1;
    a->shown = 0;
    crtc_records[0].enabled = FALSE;
    recycled = NULL;
    screen.CreatePixmap = NULL;
    screen.DestroyPixmap = NULL;
}

/* Fills of a whole pixmap of X's own WB memory wait: the last one's pixel is what a reader finds,
 * one that a whole overwrite follows is never drawn, and one that leaves a pixel, reads, or lands
 * on memory others reach is drawn at once. */
static void check_fills(void)
{
    static uint32_t store[8 * 4];
    static struct poulsback_pixmap own = {.map = store, .fd = -1};
    PixmapRec p = pixmap;
    GCRec gc = {.pScreen = &screen, .alu = GXcopy, .planemask = ~0ul, .fgPixel = 0x11111111};
    xRectangle all = {0, 0, 6, 4}, part = {0, 0, 5, 4};
    const uint32_t generation = own.generation;
    p.exa_driver_priv = &own;
    p.devPrivate.ptr = NULL;
    p.drawable.width = 6; /* narrower than the row: the padding stays */
    p.drawable.height = 4;
    gc_clip.extents = (BoxRec){0, 0, 6, 4};
    pixman_fills = fb_fill_rects = 0;
    PolyFillRect(&p.drawable, &gc, 1, &all);
    gc.fgPixel = 0x22222222;
    PolyFillRect(&p.drawable, &gc, 1, &all);
    CHECK(own.fill_pending && !pixman_fills && !fb_fill_rects && !store[0]);
    CHECK(own.generation == generation + 2); /* a staged GetImage copy is stale already */
    CHECK(driver->PrepareAccess(&p, EXA_PREPARE_SRC));
    CHECK(!own.fill_pending && pixman_fills == 1);
    PolyFillRect(&p.drawable, &gc, 1, &all); /* EXA holds the access open */
    CHECK(!own.fill_pending && fb_fill_rects == 1);
    p.devPrivate.ptr = NULL;
    CHECK(store[0] == 0x22222222 && store[3 * 8 + 5] == 0x22222222 && !store[6] && !store[7]);
    /* dropped by a whole overwrite: no reader draws it later */
    PolyFillRect(&p.drawable, &gc, 1, &all);
    poulsback_exa_drop_fill(&p);
    poulsback_exa_settle(&p);
    CHECK(!own.fill_pending && pixman_fills == 1);
    /* a fill of a part draws the whole one under it first */
    PolyFillRect(&p.drawable, &gc, 1, &all);
    PolyFillRect(&p.drawable, &gc, 1, &part);
    CHECK(!own.fill_pending && pixman_fills == 2 && fb_fill_rects == 2);
    /* a 2D job and a move to scanout memory read the BO */
    PolyFillRect(&p.drawable, &gc, 1, &all);
    CHECK(surface(&p) >= 0 && !own.fill_pending && pixman_fills == 3);
    memset(&job, 0, sizeof(job));
    own.queued = FALSE;
    /* drawn at once: a clip, an operation that reads, a planemask, two rectangles, and memory a
     * client holds or a CRTC can show */
    gc_clip.extents.x1 = 1;
    PolyFillRect(&p.drawable, &gc, 1, &all);
    gc_clip.extents.x1 = 0;
    gc.alu = GXxor;
    PolyFillRect(&p.drawable, &gc, 1, &all);
    gc.alu = GXcopy;
    gc.planemask = 0xff;
    PolyFillRect(&p.drawable, &gc, 1, &all);
    gc.planemask = ~0ul;
    PolyFillRect(&p.drawable, &gc, 2, (xRectangle[]){all, all});
    own.listed = TRUE;
    PolyFillRect(&p.drawable, &gc, 1, &all);
    own.listed = FALSE;
    own.flags = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC;
    PolyFillRect(&p.drawable, &gc, 1, &all);
    own.flags = 0;
    CHECK(!own.fill_pending && pixman_fills == 3 && fb_fill_rects == 8);
}

#define BIG_W 512
#define BIG_H 300

static uint32_t big[3][BIG_W * BIG_H];

/* A GXcopy between idle WB pixmaps is made in the copy hooks with no job; another function, a
 * write-combined target is left to fb, a busy operand to the 2D core. A postponed fill
 * is drawn under a part and dropped under the whole. Images and large frames drawn bottom row
 * first go the same way; pixmaps a client holds are refused. */
static void check_cpu_copies(struct poulsback *pb)
{
    static struct poulsback_pixmap a = {
        .map = big[0], .fd = -1, .handle = 81, .bo_class = POULSBACK_BO_CLASS_2D};
    static struct poulsback_pixmap b = {
        .map = big[1], .fd = -1, .handle = 82, .bo_class = POULSBACK_BO_CLASS_2D};
    PixmapRec src = pixmap, dst;
    GCRec gc = {.pScreen = &screen, .alu = GXcopy, .planemask = ~0ul, .fgPixel = 0x33333333};
    xRectangle all = {0, 0, BIG_W, BIG_H};
    const int jobs_before = submits_2d;
    src.drawable.width = BIG_W;
    src.drawable.height = BIG_H;
    src.devKind = BIG_W * 4;
    src.devPrivate.ptr = NULL;
    dst = src;
    src.exa_driver_priv = &a;
    dst.exa_driver_priv = &b;
    for (unsigned i = 0; i < BIG_W * BIG_H; i++)
        big[0][i] = big[2][i] = i + 1;
    gc_clip.extents = (BoxRec){0, 0, BIG_W, BIG_H};
    pixman_fills = 0;

    PolyFillRect(&dst.drawable, &gc, 1, &all);
    uint32_t generation = b.generation;
    CHECK(driver->PrepareCopy(&src, &dst, 1, 1, GXcopy, ~0ul));
    driver->Copy(&dst, 3, 2, 10, 20, 7, 5);
    driver->DoneCopy(&dst);
    /* the whole fill under the part, drawn past the cache (614,400 bytes), not by pixman */
    CHECK(pixman_fills == 0 && b.generation == generation + 1);
    CHECK(big[1][20 * BIG_W + 10] == big[0][2 * BIG_W + 3] &&
          big[1][24 * BIG_W + 16] == big[0][6 * BIG_W + 9]);
    CHECK(big[1][20 * BIG_W + 9] == 0x33333333 && big[1][25 * BIG_W + 10] == 0x33333333);

    PolyFillRect(&dst.drawable, &gc, 1, &all);
    CHECK(driver->PrepareCopy(&src, &dst, 1, 1, GXcopy, ~0ul));
    driver->Copy(&dst, 0, 0, 0, 0, BIG_W, BIG_H);
    driver->DoneCopy(&dst);
    CHECK(pixman_fills == 0 && !b.fill_pending && !memcmp(big[0], big[1], sizeof(big[0])));
    CHECK(submits_2d == jobs_before && !job.op_count);

    CHECK(!driver->PrepareCopy(&src, &dst, 1, 1, GXxor, ~0ul));
    CHECK(!driver->PrepareCopy(&src, &dst, 1, 1, GXcopy, 0xff));
    pb->copies = POULSBACK_COPIES_NONE;
    CHECK(!driver->PrepareCopy(&src, &dst, 1, 1, GXcopy, ~0ul));
    pb->copies = POULSBACK_COPIES_EQUAL;
    CHECK(driver->PrepareCopy(&dst, &dst, 1, 1, GXcopy, ~0ul)); /* EXA doubles a tile */
    driver->Copy(&dst, 0, 0, 0, 1, BIG_W, BIG_H - 1);
    driver->DoneCopy(&dst);
    CHECK(big[1][BIG_W + 5] == big[0][5] && big[1][2 * BIG_W] == big[0][BIG_W]);
    b.flags = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC;
    CHECK(!driver->PrepareCopy(&src, &dst, 1, 1, GXcopy, ~0ul));
    b.flags = 0;
    a.shared = TRUE; /* a client's jobs are not X's to see: a job orders after them */
    CHECK(driver->PrepareCopy(&src, &dst, 1, 1, GXcopy, ~0ul) && !op.cpu);
    driver->DoneCopy(&dst);
    CHECK(!poulsback_exa_copy_whole(&src, &dst, 0, BIG_H - 1, TRUE, FALSE));
    CHECK(!driver->UploadToScreen(&src, 0, 0, BIG_W, BIG_H, (char *)big[2], BIG_W * 4));
    a.shared = a.queued = b.queued = FALSE;
    memset(&job, 0, sizeof(job));

    memset(big[1], 0, sizeof(big[1]));
    generation = b.generation;
    CHECK(driver->UploadToScreen(&dst, 1, 1, 2, 1, (char *)big[2], BIG_W * 4));
    CHECK(big[1][BIG_W + 1] == big[2][0] && big[1][BIG_W + 2] == big[2][1] && !big[1][BIG_W + 3]);
    CHECK(driver->UploadToScreen(&dst, 0, 0, BIG_W, BIG_H, (char *)big[2], BIG_W * 4));
    CHECK(!memcmp(big[2], big[1], sizeof(big[1])) && b.generation == generation + 2);

    CHECK(poulsback_exa_copy_whole(&src, &dst, 0, BIG_H - 1, TRUE, FALSE));
    CHECK(big[1][0] == big[0][(BIG_H - 1) * BIG_W] &&
          big[1][BIG_W * BIG_H - 1] == big[0][BIG_W - 1]);
    CHECK(!poulsback_exa_opaque(&dst));
    /* An xRGB frame in row order onto ARGB: each alpha byte set, and the pixmap opaque until X
     * writes it again. */
    CHECK(poulsback_exa_copy_whole(&src, &dst, 0, 0, FALSE, TRUE));
    CHECK(big[1][0] == (big[0][0] | 0xff000000u) &&
          big[1][BIG_W * BIG_H - 1] == (big[0][BIG_W * BIG_H - 1] | 0xff000000u));
    CHECK(poulsback_exa_opaque(&dst));
    CHECK(driver->UploadToScreen(&dst, 1, 1, 2, 1, (char *)big[2], BIG_W * 4));
    CHECK(!poulsback_exa_opaque(&dst));
    CHECK(poulsback_exa_copy_whole(&src, &dst, 0, 0, FALSE, TRUE) && poulsback_exa_opaque(&dst));
    PolyFillRect(&dst.drawable, &gc, 1, &all); /* a postponed clear of it */
    CHECK(!poulsback_exa_opaque(&dst));
    poulsback_exa_settle(&dst);
    CHECK(poulsback_exa_copy_whole(&src, &dst, 0, 0, FALSE, TRUE));
    b.shared = TRUE;
    CHECK(!poulsback_exa_opaque(&dst));
    b.shared = FALSE;
    CHECK(driver->PrepareAccess(&dst, EXA_PREPARE_DEST));
    CHECK(!poulsback_exa_opaque(&dst));
    dst.devPrivate.ptr = NULL;

    /* A region's boxes from another pixmap, at an offset: refused below the streaming size, out of
     * either pixmap, or onto a pixmap a client holds. */
    RegionRec region = {.extents = {10, 20, BIG_W, BIG_H}};
    generation = b.generation;
    CHECK(poulsback_exa_copy_region(&src, &dst, &region, 10, 20));
    CHECK(big[1][20 * BIG_W + 10] == big[0][0] &&
          big[1][BIG_W * BIG_H - 1] == big[0][(BIG_H - 21) * BIG_W + BIG_W - 11] &&
          b.generation == generation + 1);
    region.extents = (BoxRec){0, 0, 100, 100};
    CHECK(!poulsback_exa_copy_region(&src, &dst, &region, 0, 0));
    region.extents = (BoxRec){0, 0, BIG_W, BIG_H};
    CHECK(!poulsback_exa_copy_region(&src, &dst, &region, 1, 0));
    CHECK(!poulsback_exa_copy_region(&src, &dst, &region, 0, -1));
    b.shared = TRUE;
    CHECK(!poulsback_exa_copy_region(&src, &dst, &region, 0, 0));
    b.shared = FALSE;

    /* Two boxes over a postponed fill: the fill is drawn where they are not. */
    BoxRec boxes[2] = {{0, 0, BIG_W, 200}, {0, 200, 300, BIG_H}};
    region = (RegionRec){{0, 0, BIG_W, BIG_H}, boxes, 2};
    PolyFillRect(&dst.drawable, &gc, 1, &all);
    CHECK(b.fill_pending);
    CHECK(poulsback_exa_copy_region(&src, &dst, &region, 0, 0));
    CHECK(!b.fill_pending && big[1][0] == big[0][0] &&
          big[1][199 * BIG_W + 511] == big[0][199 * BIG_W + 511] &&
          big[1][250 * BIG_W + 10] == big[0][250 * BIG_W + 10] &&
          big[1][250 * BIG_W + 299] == big[0][250 * BIG_W + 299] &&
          big[1][250 * BIG_W + 300] == 0x33333333u && big[1][BIG_W * BIG_H - 1] == 0x33333333u);
    boxes[1].x2 = 200; /* 520 KiB less a few rows: below the streaming size */
    boxes[0].y2 = 150;
    boxes[1].y1 = 150;
    CHECK(!poulsback_exa_copy_region(&src, &dst, &region, 0, 0));
    CHECK(pb->accel && submits_2d == jobs_before);
}

/* A postponed fill drawn around a box its caller writes next; a large one past the cache, without
 * pixman. */
static void check_fill_outside(void)
{
    static struct poulsback_pixmap c = {
        .map = big[1], .fd = -1, .handle = 83, .bo_class = POULSBACK_BO_CLASS_2D};
    PixmapRec p = pixmap;
    GCRec gc = {.pScreen = &screen, .alu = GXcopy, .planemask = ~0ul, .fgPixel = 0x44444444};
    xRectangle all = {0, 0, BIG_W, BIG_H};
    p.drawable.width = BIG_W;
    p.drawable.height = BIG_H;
    p.devKind = BIG_W * 4;
    p.devPrivate.ptr = NULL;
    p.exa_driver_priv = &c;
    gc_clip.extents = (BoxRec){0, 0, BIG_W, BIG_H};
    memset(big[1], 0, sizeof(big[1]));
    PolyFillRect(&p.drawable, &gc, 1, &all);
    CHECK(c.fill_pending);
    poulsback_exa_settle_outside(&p, &(BoxRec){100, 50, BIG_W + 9, 200});
    size_t wrong = 0;
    for (int y = 0; y < BIG_H; y++)
        for (int x = 0; x < BIG_W; x++)
            wrong += big[1][y * BIG_W + x] != (x >= 100 && y >= 50 && y < 200 ? 0 : 0x44444444u);
    CHECK(!wrong && !c.fill_pending);
    poulsback_exa_settle_outside(&p, &(BoxRec){0, 0, 1, 1}); /* nothing pending: nothing drawn */
    CHECK(!big[1][50 * BIG_W + 100]);
    pixman_fills = 0;
    PolyFillRect(&p.drawable, &gc, 1, &all);
    poulsback_exa_settle(&p);
    CHECK(!pixman_fills && big[1][50 * BIG_W + 100] == 0x44444444u &&
          big[1][BIG_W * BIG_H - 1] == 0x44444444u);

    /* A box at the streaming size is postponed too; the next one draws it only where it is not. */
    memset(big[1], 0, sizeof(big[1]));
    xRectangle upper = {0, 0, BIG_W, BIG_H - 10}, lower = {0, 10, BIG_W, BIG_H - 10};
    PolyFillRect(&p.drawable, &gc, 1, &upper);
    CHECK(c.fill_pending && !big[1][0]);
    gc.fgPixel = 0x55555555;
    PolyFillRect(&p.drawable, &gc, 1, &lower);
    CHECK(c.fill_pending && big[1][0] == 0x44444444u && big[1][9 * BIG_W + 7] == 0x44444444u &&
          !big[1][10 * BIG_W]);
    poulsback_exa_settle(&p);
    CHECK(!c.fill_pending && big[1][10 * BIG_W] == 0x55555555u &&
          big[1][BIG_W * BIG_H - 1] == 0x55555555u && big[1][9 * BIG_W + 7] == 0x44444444u);
    /* A box inside the one a caller writes next is dropped; a small one is drawn at once. */
    PolyFillRect(&p.drawable, &gc, 1, &upper);
    gc.fgPixel = 0x66666666;
    poulsback_exa_settle_outside(&p, &(BoxRec){0, 0, BIG_W, BIG_H});
    CHECK(!c.fill_pending && big[1][0] == 0x44444444u);
    const int rects = fb_fill_rects;
    PolyFillRect(&p.drawable, &gc, 1, &(xRectangle){1, 1, 4, 4});
    CHECK(!c.fill_pending && fb_fill_rects == rects + 1);

    /* The GC's clip bounds the area; a box partly inside it leaves the rest of the area drawn and
     * every pixel outside the area as it was. */
    memset(big[1], 0, sizeof(big[1]));
    gc_clip.extents = (BoxRec){0, 0, BIG_W, BIG_H - 10};
    gc.fgPixel = 0x77777777;
    PolyFillRect(&p.drawable, &gc, 1, &all);
    CHECK(c.fill_pending && c.fill_area.y2 == BIG_H - 10);
    poulsback_exa_settle_outside(&p, &(BoxRec){100, BIG_H - 40, BIG_W + 9, BIG_H + 5});
    wrong = 0;
    for (int y = 0; y < BIG_H; y++)
        for (int x = 0; x < BIG_W; x++)
            wrong += big[1][y * BIG_W + x] !=
                     (y >= BIG_H - 10 || (x >= 100 && y >= BIG_H - 40) ? 0 : 0x77777777u);
    CHECK(!wrong && !c.fill_pending);
    gc_clip.extents = (BoxRec){0, 0, BIG_W, BIG_H};
}

/* Writes from the CPU onto a postponed box: a large one (512 KiB or more) draws the box only where
 * it does not write, one that covers the box drops it, a small one draws all of it first; a fill
 * over a pending one counts that one dropped when it covers it. */
static void check_partial_fill_writes(void)
{
    static struct poulsback_pixmap s = {
        .map = big[0], .fd = -1, .handle = 84, .bo_class = POULSBACK_BO_CLASS_2D};
    static struct poulsback_pixmap c = {
        .map = big[1], .fd = -1, .handle = 85, .bo_class = POULSBACK_BO_CLASS_2D};
    PixmapRec src = pixmap, p = pixmap;
    GCRec gc = {.pScreen = &screen, .alu = GXcopy, .planemask = ~0ul, .fgPixel = 0x88888888};
    xRectangle area = {0, 0, BIG_W, BIG_H - 10};
    p.drawable.width = src.drawable.width = BIG_W;
    p.drawable.height = src.drawable.height = BIG_H;
    p.devKind = src.devKind = BIG_W * 4;
    p.devPrivate.ptr = src.devPrivate.ptr = NULL;
    p.exa_driver_priv = &c;
    src.exa_driver_priv = &s;
    gc_clip.extents = (BoxRec){0, 0, BIG_W, BIG_H};
    for (unsigned i = 0; i < BIG_W * BIG_H; i++)
        big[0][i] = big[2][i] = 0x01000000u + i;
    size_t wrong;

    /* An upload of rows 40 to the bottom (520 KiB) onto the box of rows 0-289 */
    memset(big[1], 0, sizeof(big[1]));
    unsigned long dropped = fills_dropped, postponed = fills_postponed;
    PolyFillRect(&p.drawable, &gc, 1, &area);
    CHECK(c.fill_pending && fills_postponed == postponed + 1);
    CHECK(driver->UploadToScreen(&p, 0, 40, BIG_W, BIG_H - 40, (char *)big[2], BIG_W * 4));
    wrong = 0;
    for (int y = 0; y < BIG_H; y++)
        for (int x = 0; x < BIG_W; x++)
            wrong += big[1][y * BIG_W + x] != (y < 40 ? 0x88888888u : big[2][(y - 40) * BIG_W + x]);
    CHECK(!wrong && !c.fill_pending && fills_dropped == dropped);

    /* An upload of the whole pixmap covers the box: it is dropped, never drawn */
    PolyFillRect(&p.drawable, &gc, 1, &area);
    CHECK(driver->UploadToScreen(&p, 0, 0, BIG_W, BIG_H, (char *)big[2], BIG_W * 4));
    CHECK(!c.fill_pending && fills_dropped == dropped + 1 &&
          !memcmp(big[1], big[2], sizeof(big[1])));

    /* A small upload draws the whole box first */
    PolyFillRect(&p.drawable, &gc, 1, &area);
    CHECK(driver->UploadToScreen(&p, 3, 5, 2, 1, (char *)big[2], BIG_W * 4));
    CHECK(!c.fill_pending && fills_dropped == dropped + 1 && big[1][5 * BIG_W + 3] == big[2][0] &&
          big[1][5 * BIG_W + 5] == 0x88888888u && big[1][(BIG_H - 11) * BIG_W] == 0x88888888u &&
          big[1][(BIG_H - 10) * BIG_W] == big[2][(BIG_H - 10) * BIG_W]);

    /* The CPU copy of rows 0-259 to rows 40-299: the box is drawn in rows 0-39 only */
    memset(big[1], 0, sizeof(big[1]));
    PolyFillRect(&p.drawable, &gc, 1, &area);
    CHECK(driver->PrepareCopy(&src, &p, 1, 1, GXcopy, ~0ul) && op.cpu);
    driver->Copy(&p, 0, 0, 0, 40, BIG_W, BIG_H - 40);
    driver->DoneCopy(&p);
    wrong = 0;
    for (int y = 0; y < BIG_H; y++)
        for (int x = 0; x < BIG_W; x++)
            wrong += big[1][y * BIG_W + x] != (y < 40 ? 0x88888888u : big[0][(y - 40) * BIG_W + x]);
    CHECK(!wrong && !c.fill_pending && fills_dropped == dropped + 1);

    /* A fill over a pending box it covers drops it; one over part of it draws the rest */
    PolyFillRect(&p.drawable, &gc, 1, &area);
    gc.fgPixel = 0x99999999;
    PolyFillRect(&p.drawable, &gc, 1, &(xRectangle){0, 0, BIG_W, BIG_H});
    CHECK(c.fill_pending && fills_dropped == dropped + 2 && c.fill_pixel == 0x99999999u);
    poulsback_exa_settle(&p);
    CHECK(big[1][0] == 0x99999999u && big[1][BIG_W * BIG_H - 1] == 0x99999999u);
}

/* For a composite that is a copy the 2D core takes a depth-32 pixmap into a depth-24 one: the
 * surfaces the job names must be of one format, or the encoder (and the kernel) refuses it, and that
 * format must be ARGB, which has bits 18:15 at 12 and takes a fill's pixel as it is. Depth 24 into
 * 32 is no copy: its alpha would be the undefined top byte. */
static void check_depth_copies(struct poulsback *pb)
{
    static struct poulsback_pixmap a = {
        .map = big[0], .handle = 95, .bo_class = POULSBACK_BO_CLASS_2D, .shared = TRUE};
    static struct poulsback_pixmap b = {
        .map = big[1], .handle = 96, .bo_class = POULSBACK_BO_CLASS_2D, .shared = TRUE};
    const uint32_t stride = BIG_W * 4u, argb = 12u << 15, format = 15u << 15;
    PixmapRec argb32 = pixmap, rgb24;
    argb32.drawable.width = BIG_W;
    argb32.drawable.height = BIG_H;
    argb32.devKind = (int)stride;
    argb32.devPrivate.ptr = NULL;
    rgb24 = argb32;
    argb32.drawable.depth = 32;
    argb32.exa_driver_priv = &a;
    rgb24.exa_driver_priv = &b;
    a.fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    b.fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(a.fd >= 0 && b.fd >= 0);
    encode_jobs = TRUE;
    twod_count = 0;
    CHECK(!driver->PrepareCopy(&argb32, &rgb24, 1, 1, GXcopy, ~0ul)); /* only for a composite */
    pb->copies = POULSBACK_COPIES_NARROWER;
    CHECK(driver->PrepareCopy(&argb32, &rgb24, 1, 1, GXcopy, ~0ul) && !op.cpu);
    driver->Copy(&rgb24, 3, 2, 10, 20, 7, 5);
    driver->DoneCopy(&rgb24);
    CHECK(driver->PrepareCopy(&rgb24, &rgb24, 1, 1, GXcopy, ~0ul) && !op.cpu);
    driver->Copy(&rgb24, 0, 0, 0, 1, 7, 5);
    driver->DoneCopy(&rgb24);
    CHECK(driver->PrepareSolid(&rgb24, GXcopy, ~0ul, 0x00123456));
    driver->Solid(&rgb24, 1, 2, 4, 6);
    driver->DoneSolid(&rgb24);
    poulsback_exa_flush(pb);
    CHECK(twod_count == 3);
    /* words 1 and 3 of a copy, 1 of a fill: a surface's format and stride */
    CHECK((twod_words[0][1] & format) == argb && (twod_words[0][3] & format) == argb);
    CHECK((twod_words[0][1] & 0x7fffu) == stride && (twod_words[0][3] & 0x7fffu) == stride);
    CHECK(twod_words[0][2] != twod_words[0][4]); /* two BOs */
    CHECK((twod_words[0][5] & 0xffffffu) == (3u << 12 | 2u) &&
          twod_words[0][8] == (10u << 12 | 20u) && twod_words[0][9] == (7u << 12 | 5u));
    CHECK((twod_words[1][1] & format) == argb && twod_words[1][1] == twod_words[0][1] &&
          (twod_words[1][3] & format) == argb && twod_words[1][2] == twod_words[1][4]);
    CHECK((twod_words[2][1] & format) == argb && twod_words[2][4] == 0x00123456u);
    CHECK(!driver->PrepareCopy(&rgb24, &argb32, 1, 1, GXcopy, ~0ul));
    pb->copies = POULSBACK_COPIES_EQUAL;
    encode_jobs = FALSE;
    close(a.fd);
    close(b.fd);
}

/* One copy through EXA's hooks. */
static void copy(PixmapPtr src, PixmapPtr dst, int sx, int sy, int dx, int dy, int w, int h)
{
    CHECK(driver->PrepareCopy(src, dst, 1, 1, GXcopy, ~0ul) && !op.cpu);
    driver->Copy(dst, sx, sy, dx, dy, w, h);
    driver->DoneCopy(dst);
}

/* A fill through EXA's hooks. */
static void fill(PixmapPtr dst, int alu, uint32_t pixel, int x1, int y1, int x2, int y2)
{
    CHECK(driver->PrepareSolid(dst, alu, ~0ul, pixel));
    driver->Solid(dst, x1, y1, x2, y2);
    driver->DoneSolid(dst);
}

/* The 3D core fills a pixmap the CPU would wait for, a run of one pixel's rectangles at a time and
 * in the open job's order, where the fill reads nothing of the target; never an idle one. */
static void check_fills_3d(struct poulsback *pb, PixmapPtr busy1, PixmapPtr busy2)
{
    render_count = 0;
    fill(busy1, GXcopy, 0x11223344, 1, 2, 11, 5);
    fill(busy1, GXcopy, 0x11223344, 0, 0, 4, 4);
    fill(busy1, GXcopyInverted, 0x0f0f0f0f, 0, 0, 1, 1);
    copy(busy1, busy2, 0, 0, 0, 0, 4, 4);
    fill(busy2, GXclear, 5, 0, 0, 2, 2);
    fill(busy2, GXset, 5, 0, 0, 1, 1);
    CHECK(!driver->PrepareSolid(busy1, GXxor, ~0ul, 1));
    CHECK(!driver->PrepareSolid(busy1, GXcopy, 0xff, 1));
    poulsback_exa_flush(pb);
    CHECK(render_count == 5 && !render_calls[0].src && render_calls[0].dst == busy1 &&
          render_calls[0].count == 2 && render_calls[0].ops[0].pixel == 0x11223344 &&
          render_calls[0].ops[0].rect.x == 1 && render_calls[0].ops[0].rect.y == 2 &&
          render_calls[0].ops[0].rect.width == 10 && render_calls[0].ops[0].rect.height == 3);
    CHECK(render_calls[1].count == 1 && render_calls[1].ops[0].pixel == 0xf0f0f0f0);
    CHECK(render_calls[2].src == busy1 && render_calls[2].dst == busy2);
    CHECK(!render_calls[3].src && render_calls[3].dst == busy2 && !render_calls[3].ops[0].pixel);
    CHECK(render_calls[4].ops[0].pixel == ~0u);
    /* a refused one is fb's */
    const int before = solids;
    render_take = 0;
    fill(busy1, GXcopy, 7, 0, 3, 1, 4);
    poulsback_exa_flush(pb);
    render_take = UINT32_MAX;
    CHECK(solids == before + 1 &&
          solid_row == (FbBits *)((struct poulsback_pixmap *)busy1->exa_driver_priv)->map + 3 * 64);

    static uint32_t store[64 * 32];
    static struct poulsback_pixmap own = {
        .map = store, .fd = -1, .handle = 110, .bo_class = POULSBACK_BO_CLASS_2D};
    PixmapRec idle = *busy1;
    idle.exa_driver_priv = &own;
    CHECK(!driver->PrepareSolid(&idle, GXcopy, ~0ul, 1));
}

/* Out of idle write-combined memory the CPU copies an operation's rectangles, at once and in order,
 * while they are few pixels together: from the one that is too many the operation is the open job's. */
static void check_small_copies(struct poulsback *pb, PixmapPtr like)
{
    enum { W = 64, H = 70 };
    static uint32_t store[2][W * H];
    static struct poulsback_pixmap rec[2];
    PixmapRec p[2];
    for (int i = 0; i < 2; i++) {
        rec[i] = (struct poulsback_pixmap){.map = store[i],
                                           .fd = -1,
                                           .handle = 120u + (uint32_t)i,
                                           .flags = i ? 0 : POULSBACK_BO_CPU_WC,
                                           .bo_class = POULSBACK_BO_CLASS_2D};
        p[i] = *like;
        p[i].drawable.height = H;
        p[i].exa_driver_priv = &rec[i];
        for (uint32_t k = 0; k < W * H; k++)
            store[i][k] = (uint32_t)(i + 1) << 24 | k;
    }
    render_count = 0;
    const uint32_t generation = rec[1].generation;
    CHECK(driver->PrepareCopy(&p[0], &p[1], 1, 1, GXcopy, ~0ul));
    driver->Copy(&p[1], 1, 2, 3, 4, 8, 5);
    CHECK(!rec[0].queued && !rec[1].queued && rec[1].generation == generation + 1);
    for (int y = 0; y < 5; y++)
        for (int x = 0; x < 8; x++)
            CHECK(store[1][(4 + y) * W + 3 + x] == (1u << 24 | (uint32_t)((2 + y) * W + 1 + x)));
    CHECK(store[1][4 * W + 2] >> 24 == 2 && store[1][4 * W + 11] >> 24 == 2);
    CHECK(route_px == 40 && route_band_px == 32 * 32);
    driver->Copy(&p[1], 0, 0, 20, 0, 1, 1); /* one pixel too many */
    driver->Copy(&p[1], 0, 0, 20, 1, 1, 1); /* small, after the job's */
    driver->DoneCopy(&p[1]);
    CHECK(rec[0].queued && rec[1].queued && !render_count && store[1][20] >> 24 == 2 &&
          store[1][W + 20] >> 24 == 2);
    /* and so is the next operation, whose pixmaps the open job names */
    CHECK(driver->PrepareCopy(&p[0], &p[1], 1, 1, GXcopy, ~0ul));
    driver->Copy(&p[1], 0, 0, 0, 0, 1, 1);
    driver->DoneCopy(&p[1]);
    poulsback_exa_flush(pb);
    CHECK(render_count == 1 && render_calls[0].count == 3 && store[1][0] >> 24 == 2);
    /* a job, or a client's use, of either pixmap alone makes a small copy the open job's */
    for (unsigned i = 0; i < 4; i++) {
        rec[0].pending = i == 0;
        rec[1].pending = i == 1;
        rec[0].shared = i == 2;
        rec[1].shared = i == 3;
        copy(&p[0], &p[1], 0, 0, 0, 0, 1, 1);
        CHECK(rec[0].queued && rec[1].queued && store[1][0] >> 24 == 2);
        poulsback_exa_flush(pb);
        CHECK(render_count == i + 2);
    }
    rec[0].pending = rec[1].pending = rec[1].shared = FALSE;
    /* each operation counts for itself, its band from its first pixel to its last, whole groups each
     * way */
    CHECK(driver->PrepareCopy(&p[0], &p[1], 1, 1, GXcopy, ~0ul));
    driver->Copy(&p[1], 0, 0, 0, 40, 5, 4);
    CHECK(route_px == 20 && route_band_px == 32 * 32);
    driver->Copy(&p[1], 0, 0, 0, 66, 1, 4);
    CHECK(route_px == 24 && route_band_px == (H - 32) * 32);
    driver->Copy(&p[1], 0, 0, 40, 5, 4, 4);
    CHECK(route_px == 40 && route_band_px == H * W && !rec[1].queued);
    driver->DoneCopy(&p[1]);
    /* a scroll within the pixmap, in the direction that reads before it writes */
    CHECK(driver->PrepareCopy(&p[0], &p[0], 1, 1, GXcopy, ~0ul));
    driver->Copy(&p[0], 0, 10, 0, 11, 4, 3);
    CHECK(route_px == 12 && route_band_px == 32 * 32);
    driver->DoneCopy(&p[0]);
    for (uint32_t y = 0; y < 3; y++)
        CHECK(store[0][(11 + y) * W] == (1u << 24 | (10 + y) * W));
    /* with a 2D core every one is its job's */
    pb->twod = TRUE;
    CHECK(driver->PrepareCopy(&p[0], &p[1], 1, 1, GXcopy, ~0ul) && rec[0].queued);
    driver->DoneCopy(&p[1]);
    pb->twod = FALSE;
    poulsback_exa_flush(pb);
    CHECK(render_count == 5);
}

/* Without a 2D core: no 2D context and no SUBMIT_2D; Render copies and fills, in the job's order, and
 * fb draws exactly what is known not to be submitted. */
static void check_no_twod(struct poulsback *pb)
{
    enum { W = 64, H = 32 };
    static uint32_t store[3][W * H];
    static struct poulsback_pixmap rec[3];
    PixmapRec p[3];
    const int submits = submits_2d, creates = context_creates;
    pb->twod = FALSE;
    for (int i = 0; i < 3; i++) {
        /* a client's buffer counts as busy: a copy of it is the GPU's */
        rec[i] = (struct poulsback_pixmap){.map = store[i],
                                           .handle = 101u + (uint32_t)i,
                                           .bo_class = POULSBACK_BO_CLASS_2D,
                                           .shared = TRUE};
        rec[i].fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        CHECK(rec[i].fd >= 0);
        p[i] = pixmap;
        p[i].drawable.width = W;
        p[i].drawable.height = H;
        p[i].devKind = W * 4;
        p[i].devPrivate.ptr = NULL;
        p[i].exa_driver_priv = &rec[i];
        for (uint32_t k = 0; k < W * H; k++)
            store[i][k] = (uint32_t)(i + 1) << 24 | k;
    }

    check_fills_3d(pb, &p[0], &p[1]);
    check_small_copies(pb, &p[0]);

    /* other functions are not the 3D core's */
    CHECK(!driver->PrepareCopy(&p[0], &p[1], 1, 1, GXxor, ~0ul));
    PixmapRec front = p[0];
    struct poulsback_pixmap wc = rec[0];
    front.exa_driver_priv = &wc;
    wc.flags = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC;
    front.drawable.height = 2048;
    /* and neither is a surface past its size or off its pitch, which the 2D core takes */
    CHECK(poulsback_exa_copies(&front));
    front.drawable.height = 2049;
    CHECK(!poulsback_exa_copies(&front) && !driver->PrepareCopy(&front, &p[1], 1, 1, 3, ~0ul));
    pb->twod = TRUE;
    CHECK(poulsback_exa_copies(&front));
    pb->twod = FALSE;
    front.drawable.height = H;
    front.devKind += 128;
    CHECK(!poulsback_exa_copies(&front));

    /* a run for each pair of pixmaps, all of them in order */
    render_count = 0;
    copy(&p[0], &p[1], 0, 0, 8, 8, 4, 4);
    copy(&p[0], &p[1], 1, 2, 9, 9, 5, 6);
    copy(&p[1], &p[2], 8, 8, 0, 0, 4, 4);
    copy(&p[1], &p[1], 8, 8, 9, 9, 4, 4);
    copy(&p[1], &p[1], 9, 9, 10, 10, 4, 4);
    copy(&p[0], &p[1], 3, 3, 3, 3, 1, 1);
    CHECK(!render_count && rec[0].queued && rec[2].queued);
    poulsback_exa_flush(pb);
    CHECK(render_count == 4 && !blits && !job.op_count && !job.surface_count);
    CHECK(render_calls[0].src == &p[0] && render_calls[0].dst == &p[1] &&
          render_calls[0].count == 2 && render_calls[0].ops[1].src_x == 1 &&
          render_calls[0].ops[1].src_y == 2 && render_calls[0].ops[1].rect.x == 9);
    CHECK(render_calls[1].src == &p[1] && render_calls[1].dst == &p[2] &&
          render_calls[1].count == 1);
    CHECK(render_calls[2].src == &p[1] && render_calls[2].dst == &p[1] &&
          render_calls[2].count == 2 && render_calls[2].ops[0].src_x == 8 &&
          render_calls[2].ops[1].src_x == 9);
    CHECK(render_calls[3].src == &p[0] && render_calls[3].count == 1);
    CHECK(!rec[0].queued && !rec[1].queued && !rec[2].queued && rec[1].pending);
    for (int i = 0; i < 3; i++)
        CHECK(store[i][8 * W + 8] == ((uint32_t)(i + 1) << 24 | (8 * W + 8)));

    /* refused after the first of three: fb draws the others, a scroll in the safe direction */
    render_count = 0;
    render_take = 1;
    unsigned long refused = refused_ops;
    copy(&p[1], &p[1], 0, 0, 0, 1, 8, 4);
    copy(&p[1], &p[1], 0, 10, 0, 11, 8, 4);
    copy(&p[1], &p[1], 0, 11, 16, 20, 8, 1);
    poulsback_exa_flush(pb);
    CHECK(render_count == 1 && blits == 2 && refused_ops == refused + 2 && pb->accel);
    CHECK(store[1][1 * W] == (2u << 24 | 1 * W)); /* the GPU's, which the stand-in left undrawn */
    for (uint32_t y = 0; y < 4; y++)
        CHECK(store[1][(11 + y) * W + 3] == (2u << 24 | ((10 + y) * W + 3)));
    CHECK(store[1][20 * W + 16] == (2u << 24 | 10 * W));

    /* an unknown result: nothing of that run is drawn again; what follows it was never submitted
     * and is fb's */
    render_count = 0;
    render_take = UINT32_MAX;
    render_lost = TRUE;
    blits = 0;
    copy(&p[0], &p[2], 0, 0, 0, 0, 1, 1);
    copy(&p[0], &p[2], 1, 0, 1, 0, 1, 1);
    copy(&p[0], &p[1], 5, 5, 5, 5, 1, 1);
    poulsback_exa_flush(pb);
    CHECK(render_count == 1 && blits == 1 && pb->lost && !pb->accel);
    CHECK(store[2][0] == 3u << 24 && store[2][1] == (3u << 24 | 1));
    CHECK(store[1][5 * W + 5] == (1u << 24 | (5 * W + 5)));
    pb->lost = render_lost = FALSE;
    pb->accel = TRUE;

    /* CloseScreen's flush: EXA's records are gone, the job's are not */
    render_count = 0;
    blits = 0;
    copy(&p[0], &p[2], 7, 7, 7, 7, 1, 1);
    pb->closing = TRUE;
    poulsback_exa_flush(pb);
    pb->closing = FALSE;
    CHECK(!render_count && blits == 1 && store[2][7 * W + 7] == (1u << 24 | (7 * W + 7)));

    check_demote(pb);
    CHECK(submits_2d == submits && context_creates == creates);
    for (int i = 0; i < 3; i++)
        close(rec[i].fd);
    pb->twod = TRUE;
}

int main(void)
{
    struct poulsback pb = {.fd = -1, .accel = TRUE, .twod = TRUE};
    RegionRec region = {.extents = {0, 0, 8, 4}};
    DDXPointRec origin = {0, 4};
    uint32_t generation;
    int fds[2];

    /* The BO's dma-buf: readable (its writers are done), not writable (a reader is left). */
    CHECK(pipe(fds) == 0);
    CHECK(write(fds[1], "r", 1) == 1);
    priv.fd = fds[0];
    scrn.driverPrivate = &pb;
    screen.GetWindowPixmap = window_pixmap;
    screen.CopyWindow = exa_copy_window;
    const ScreenRec fresh = screen;
    /* Each feature by its own bit; a kernel from before them has neither. */
    static const uint64_t features[] = {
        0, POULSBACK_BO_FEATURE_2D_TURN, POULSBACK_BO_FEATURE_2D_OVER,
        POULSBACK_BO_FEATURE_2D_TURN | POULSBACK_BO_FEATURE_2D_OVER};
    for (int i = 0; i < 4; i++) {
        screen = fresh;
        bo_features = features[i];
        CHECK(poulsback_exa_init(&screen, &pb));
        CHECK(pb.twod_turn == (i & 1) && pb.twod_over == i >> 1);
    }
    /* and none is the 3D core's */
    pb.twod = FALSE;
    screen = fresh;
    CHECK(poulsback_exa_init(&screen, &pb) && !pb.twod_turn && !pb.twod_over);
    pb.twod = TRUE;
    screen = fresh;
    CHECK(poulsback_exa_init(&screen, &pb));
    CHECK(driver && driver->PrepareAccess);

    check_client_pixels();
    check_read();
    generation = priv.generation;
    screen.CopyWindow(&window, origin, &region);
    CHECK(fallbacks == 1);
    CHECK(syncs == 1 && sync_flags == (DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW));
    CHECK(!priv.pending);
    CHECK(priv.generation == generation + 1);
    /* idle: X's own BO gave back its dma-buf; the next job exports it again */
    CHECK(priv.fd == -1 && fcntl(fds[0], F_GETFD) == -1 && errno == EBADF);
    CHECK(pipe(fds) == 0);
    CHECK(write(fds[1], "r", 1) == 1);
    priv.fd = fds[0];
    /* The screen's CopyWindow is the DDX's again, and the next prepares are reads. */
    CHECK(screen.CopyWindow != exa_copy_window);
    check_read();
    screen.CopyWindow(&window, origin, &region);
    CHECK(fallbacks == 2 && syncs == 2 && priv.generation == generation + 2);
    check_read();
    check_absent_engine(&pb);
    check_job_fences(&pb);
    check_submit_classes(&pb);
    check_sync_fences(&pb);
    check_transfers(&pb);
    check_promote(&pb);
    check_fills();
    check_cpu_copies(&pb);
    check_fill_outside();
    check_partial_fill_writes();
    check_depth_copies(&pb);

    check_demote(&pb);
    check_no_twod(&pb);
    check_staging_replaced(&pb);
    pb.twod = FALSE;
    check_staging_replaced(&pb);
    pb.twod = TRUE;
    check_free_wrapped(&pb);
    check_jobs_failed(&pb);
    check_staged_destroy();
    poulsback_exa_close_screen(&screen, &pb);
    CHECK(screen.CopyWindow == exa_copy_window);
    poulsback_exa_free(&pb);
    close(fds[0]);
    close(fds[1]);
    puts("exa access OK");
    return 0;
}
