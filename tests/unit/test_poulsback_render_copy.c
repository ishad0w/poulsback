// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* X's copies and fills without a 2D core: poulsback_exa.c's open job and poulsback_render.c's
 * drawing of it together, on an engine that draws each submitted job's quads on the pixmaps' memory.
 * The pixels are those of the operations made one after another, within one pixmap too, whatever fb
 * draws of them; an open job goes before a composite or a video frame sets its samplers. All of it
 * runs once for each core, whose record alone may say how a pixmap is sampled and whether a job orders
 * its tiles. */
#include "poulsback_exa.c"
#include "poulsback_render.c"

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* What no case here may reach: the composites' drawing. An optimised build drops the calls, one with
 * sanitizers keeps them. */
static __attribute__((used)) void unreached(void)
{
    fprintf(stderr, "FAIL: a call that no case here may make\n");
    exit(1);
}
#define UNREACHED(name) __asm__(".globl " #name "\n.set " #name ", unreached")
UNREACHED(fbComposite);
UNREACHED(sgx535_render_footprint_inside);
UNREACHED(sgx535_render_key_inside);

static ScreenRec screen;
static struct poulsback pb;
static ScrnInfoRec scrn = {.driverPrivate = &pb};
static struct poulsback_render render;

ScrnInfoPtr xf86ScreenToScrn(ScreenPtr s)
{
    CHECK(s == &screen);
    return &scrn;
}
void *exaGetPixmapDriverPrivate(PixmapPtr pixmap)
{
    return pixmap->exa_driver_priv;
}

/* The engine of the copies: a job's target size, quads and source, drawn at its submit. */
#define JOB_QUADS 8
static struct {
    uint32_t width, height, count, bos, source, colour;
    float quad[JOB_QUADS][6][POULSBACK_VIDEO_DRAW_FLOATS];
} open_job;
static struct sgx535_render_key drawn_key;
static struct sgx535_fs_epilogue_key drawn_epilogue;
/* The submit that fails (from 1; 0: none), how, and how many follow it with the same result. */
static unsigned submit_at, submit_repeats, submits, idles;
static int submit_error;
static enum poulsback_publication submit_publication;

#define REACH 0xf0000000u /* the stand-in SGX545 samples from here on */
#define COPY_W 64
#define COPY_H 64
struct canvas {
    PixmapRec pixmap;
    struct poulsback_pixmap priv;
    uint32_t bits[COPY_W * COPY_H];
};
static struct canvas canvases[3]; /* two of the test's and the stage */

static struct canvas *canvas_of(uint32_t handle)
{
    CHECK(handle >= 1 && handle <= 3);
    return &canvases[handle - 1];
}
static PixmapPtr canvas(uint32_t handle, int width, int height)
{
    struct canvas *c = canvas_of(handle);
    *c = (struct canvas){.pixmap = {.drawable = {.type = DRAWABLE_PIXMAP,
                                                 .depth = 24,
                                                 .bitsPerPixel = 32,
                                                 .width = (unsigned short)width,
                                                 .height = (unsigned short)height,
                                                 .pScreen = &screen},
                                    .devKind = COPY_W * 4},
                         .priv = {.fd = -1,
                                  .handle = handle,
                                  .gpu_va = REACH + (handle << 20),
                                  .size = sizeof(c->bits),
                                  .bo_class = POULSBACK_BO_CLASS_2D}};
    c->pixmap.exa_driver_priv = &c->priv;
    c->priv.map = c->bits;
    for (uint32_t i = 0; i < COPY_W * COPY_H; i++)
        c->bits[i] = handle << 28 | i * 0x10101u;
    return &c->pixmap;
}
static PixmapPtr create_stage(ScreenPtr s, int width, int height, int depth, unsigned hint)
{
    (void)hint;
    CHECK(s == &screen && width <= COPY_W && height <= COPY_H && depth == 24);
    return canvas(3, width, height);
}
void exa_pixmap_destroyed(PixmapPtr p)
{
    p->exa_driver_priv = NULL;
}
static Bool destroy_stage(PixmapPtr p)
{
    CHECK(p == &canvases[2].pixmap);
    return TRUE;
}

uint32_t poulsback_frame_load_pitch(uint32_t width, uint32_t height)
{
    return width > 2048 || height > 2048 ? 0 : ((width + 31u) & ~31u) * 4u;
}
/* A texture's words name its size and address, enough to tell two apart, and the core. */
static enum sgx535_texture_status texture_layout(struct sgx535_texture_layout *out,
                                                 enum sgx535_texture_target kind,
                                                 enum sgx535_texel_format format, uint32_t width,
                                                 uint32_t height, uint32_t depth,
                                                 uint32_t last_level, bool linear)
{
    CHECK(kind == SGX535_TEXTURE_2D && format == SGX535_TEXEL_B8G8R8A8_UNORM && depth == 1 &&
          !last_level && linear);
    *out = (struct sgx535_texture_layout){.width = width, .height = height};
    out->level_pitch[0] = ((width + 31u) & ~31u) * 4u;
    out->size = out->level_pitch[0] * height;
    return SGX535_TEXTURE_OK;
}
/* NV12's chroma alone, which no case draws. */
static enum sgx535_texture_status texture_rows(struct sgx535_texture_layout *out,
                                               enum sgx535_texel_format format, uint32_t width,
                                               uint32_t height, uint32_t pitch)
{
    (void)out, (void)format, (void)width, (void)height, (void)pitch;
    abort();
}
static enum sgx535_texture_status words_for(enum sgx_use_core core,
                                            const struct sgx535_texture_layout *layout,
                                            const struct sgx535_texture_sampler *sampler,
                                            uint32_t gpu_va, struct sgx_texture_words *words)
{
    CHECK(render.core == core && sampler->wrap[0] == SGX535_WRAP_CLAMP_TO_EDGE);
    *words = (struct sgx_texture_words){{layout->width << 16 | layout->height, gpu_va, 0, core}};
    return SGX535_TEXTURE_OK;
}
static enum sgx535_texture_status words_535(const struct sgx535_texture_layout *layout,
                                            const struct sgx535_texture_sampler *sampler,
                                            const struct sgx535_texture_view *view, uint32_t gpu_va,
                                            struct sgx_texture_words *words)
{
    (void)view;
    return words_for(SGX_USE_SGX535, layout, sampler, gpu_va, words);
}
static enum sgx535_texture_status words_545(const struct sgx535_texture_layout *layout,
                                            const struct sgx535_texture_sampler *sampler,
                                            const struct sgx535_texture_view *view, uint32_t gpu_va,
                                            struct sgx_texture_words *words)
{
    (void)view;
    return words_for(SGX_USE_SGX545, layout, sampler, gpu_va, words);
}
const struct sgx_frame_core sgx535_frame_core = {
    .texture_layout = texture_layout, .texture_rows = texture_rows, .texture_words = words_535};
const struct sgx_frame_core sgx545_frame_core = {.texture_layout = texture_layout,
                                                 .texture_rows = texture_rows,
                                                 .texture_words = words_545,
                                                 .texture_from = REACH,
                                                 .orders_tiles = true};
bool poulsback_video_program(enum sgx_use_core core, const struct sgx535_render_key *key,
                             const struct sgx535_fs_epilogue_key *epilogue,
                             struct sgx535_fs_variant *out)
{
    CHECK(core == render.core);
    (void)out;
    drawn_key = *key;
    drawn_epilogue = *epilogue;
    return true;
}
bool poulsback_video_fragment(const struct sgx535_fs_variant *v, uint64_t id, uint32_t generation,
                              const struct poulsback_video_sources *src, uint32_t *constants,
                              struct poulsback_frame_fragment *f)
{
    (void)v, (void)id, (void)generation, (void)constants, (void)f;
    open_job.bos = src->bo_count;
    open_job.source = src->bo_count ? src->bos[0] : 0;
    open_job.colour = 0;
    for (uint8_t c = 0; !src->bo_count && c < 4; c++) {
        const struct sgx535_fs_constant k = {.kind = SGX535_FS_CONSTANT_UNIFORM, .value = c};
        uint32_t bits;
        float value;
        CHECK(src->constant(src->user, &k, &bits));
        memcpy(&value, &bits, sizeof(value));
        open_job.colour |= (uint32_t)(value * 255.0f + .5f) << 8u * (unsigned)"\2\1\0\3"[c];
    }
    return true;
}
void poulsback_video_shape(uint32_t width, uint32_t height, struct poulsback_frame_shape *s)
{
    *s = (struct poulsback_frame_shape){.width = width, .height = height};
}
void poulsback_video_draw_init(const struct poulsback_frame_gpu_program *vertex,
                               const struct poulsback_frame_fragment *fragment_state,
                               struct poulsback_frame_gpu_draw *draw)
{
    (void)vertex, (void)fragment_state;
    memset(draw, 0, sizeof(*draw));
}
int poulsback_video_prepare(struct poulsback_engine *e, const struct poulsback_frame_shape *s,
                            const struct poulsback_frame_gpu_draw *draw, uint32_t count)
{
    (void)e, (void)s, (void)draw;
    return count > JOB_QUADS ? POULSBACK_PREPARE_NO_FIT : 0;
}
int poulsback_video_draws(struct poulsback_engine *e, const struct poulsback_frame_shape *s,
                          struct poulsback_frame_gpu_draw *draw, uint32_t count,
                          poulsback_video_vertices_fn quad, void *user)
{
    (void)e, (void)draw;
    open_job.width = s->width;
    open_job.height = s->height;
    open_job.count = count;
    for (uint32_t i = 0; i < count; i++)
        quad(user, i, open_job.quad[i]);
    return 0;
}
int poulsback_engine_create(int fd, struct poulsback_engine **out)
{
    static char engine;
    (void)fd;
    *out = (struct poulsback_engine *)(void *)&engine;
    return 0;
}
static int idle_error;
int poulsback_engine_idle(struct poulsback_engine *e)
{
    (void)e;
    idles++;
    return idle_error;
}
void poulsback_engine_abort(struct poulsback_engine *e)
{
    (void)e;
}
void poulsback_fence_reference(struct pipe_fence_handle **out, struct pipe_fence_handle *fence)
{
    *out = fence;
}
static int nearest(float positive)
{
    return (int)(positive + 0.5f);
}
static struct poulsback_render_band frame; /* the last job's box of its target */
static unsigned undrawn;                   /* the jobs without a draw */
/* A submit's end where the case makes it fail. */
static bool refused(enum poulsback_publication *publication)
{
    submits++;
    const bool fails = submit_at && submits >= submit_at && submits <= submit_at + submit_repeats;
    *publication = fails ? submit_publication : POULSBACK_PUBLICATION_CONFIRMED;
    return fails;
}
/* What D's memory has at GPU_VA, the start of one of its rows. */
static const uint32_t *pixels_at(const struct canvas *d, uint64_t gpu_va)
{
    CHECK(gpu_va >= d->priv.gpu_va && !((gpu_va - d->priv.gpu_va) % (COPY_W * 4)));
    return &d->bits[(gpu_va - d->priv.gpu_va) / 4];
}
int poulsback_engine_submit(struct poulsback_engine *e, const struct poulsback_engine_buffer *to,
                            const struct poulsback_engine_buffer *depth,
                            struct pipe_fence_handle **completion,
                            enum poulsback_publication *publication)
{
    (void)e, (void)completion;
    struct canvas *d = canvas_of(to->handle),
                  *s = open_job.source ? canvas_of(open_job.source) : NULL;
    const uint32_t skip = (uint32_t)(to->gpu_va - d->priv.gpu_va), row0 = skip / to->stride,
                   column0 = skip % to->stride / 4;
    CHECK(!depth && d != s && open_job.bos == (s != NULL) &&
          column0 + open_job.width <= d->pixmap.drawable.width &&
          row0 + open_job.height <= d->pixmap.drawable.height && to->stride == COPY_W * 4 &&
          to->size == d->priv.size - skip && !to->region_width);
    /* whole groups of 32 each way, or up to the target's edge */
    CHECK(!(column0 % 32) && !(row0 % 32) &&
          (!(open_job.width % 32) || column0 + open_job.width == d->pixmap.drawable.width) &&
          (!(open_job.height % 32) || row0 + open_job.height == d->pixmap.drawable.height));
    frame =
        (struct poulsback_render_band){(int)column0, (int)row0, open_job.width, open_job.height};
    if (refused(publication))
        return submit_error;
    /* the frame's copy of the box: loaded from the rows the background samples, drawn, stored */
    static uint32_t tiles[COPY_W * COPY_H];
    const uint32_t *const rows = pixels_at(d, to->gpu_va - (uint64_t)to->column * 4u);
    for (uint32_t y = 0; y < open_job.height; y++)
        memcpy(&tiles[y * COPY_W], &rows[y * COPY_W + to->column], open_job.width * 4u);
    for (uint32_t i = 0; i < open_job.count; i++) {
        /* vertices 0 and 2: the top left and bottom right corners */
        const float *a = open_job.quad[i][0], *b = open_job.quad[i][2];
        const float w = (float)open_job.width / 2, h = (float)open_job.height / 2;
        const int x1 = nearest((a[0] + 1) * w), x2 = nearest((b[0] + 1) * w),
                  y1 = nearest((1 - a[1]) * h), y2 = nearest((1 - b[1]) * h);
        CHECK(x1 >= 0 && y1 >= 0 && x2 <= (int)open_job.width && y2 <= (int)open_job.height);
        for (int y = y1; !s && y < y2; y++)
            for (int x = x1; x < x2; x++)
                tiles[y * COPY_W + x] = open_job.colour;
        if (!s)
            continue;
        const int sx = nearest(a[4] * s->pixmap.drawable.width),
                  sy = nearest(a[5] * s->pixmap.drawable.height);
        CHECK(sx + x2 - x1 == nearest(b[4] * s->pixmap.drawable.width) &&
              sy + y2 - y1 == nearest(b[5] * s->pixmap.drawable.height));
        for (int y = y1; y < y2; y++)
            for (int x = x1; x < x2; x++)
                tiles[y * COPY_W + x] = s->bits[(sy + y - y1) * COPY_W + sx + x - x1];
    }
    for (uint32_t y = 0; y < open_job.height; y++)
        memcpy(&d->bits[(row0 + y) * COPY_W + column0], &tiles[y * COPY_W], open_job.width * 4u);
    return 0;
}
/* A copy without a draw: exactly its pixels. Where it reads some of them, a core that orders its
 * tiles draws one tile after another, each read whole and then written. */
int poulsback_engine_submit_copy(struct poulsback_engine *e, const struct poulsback_frame_copy *c,
                                 const struct poulsback_engine_buffer *to,
                                 struct pipe_fence_handle **completion,
                                 enum poulsback_publication *publication)
{
    (void)e, (void)completion;
    struct canvas *d = canvas_of(to->handle), *s = canvas_of(c->source);
    const uint32_t skip = (uint32_t)(to->gpu_va - d->priv.gpu_va), y0 = skip / to->stride,
                   x0 = skip % to->stride / 4;
    const int sx = nearest(c->sample.uv[0] * s->pixmap.drawable.width),
              sy = nearest(c->sample.uv[2] * s->pixmap.drawable.height);
    CHECK(to->stride == COPY_W * 4 && to->size == d->priv.size - skip && !to->region_width &&
          c->width && c->height && x0 + c->width <= d->pixmap.drawable.width &&
          y0 + c->height <= d->pixmap.drawable.height);
    CHECK(c->sample.words.word[1] == (uint32_t)s->priv.gpu_va &&
          c->sample.words.word[0] ==
              ((uint32_t)s->pixmap.drawable.width << 16 | s->pixmap.drawable.height) &&
          (uint32_t)sx + c->width ==
              (uint32_t)nearest(c->sample.uv[1] * s->pixmap.drawable.width) &&
          (uint32_t)sy + c->height ==
              (uint32_t)nearest(c->sample.uv[3] * s->pixmap.drawable.height) &&
          (uint32_t)sx + c->width <= s->pixmap.drawable.width &&
          (uint32_t)sy + c->height <= s->pixmap.drawable.height);
    const bool apart =
        s != d || abs(sx - (int)x0) >= (int)c->width || abs(sy - (int)y0) >= (int)c->height;
    CHECK(apart ? !c->order : render.core == SGX_USE_SGX545 && c->order & POULSBACK_FRAME_ORDERED);
    frame = (struct poulsback_render_band){(int)x0, (int)y0, c->width, c->height};
    if (refused(publication))
        return submit_error;
    undrawn++;
    /* the render begins at the multiple of 64 bytes before the target */
    enum { TILE_W = 32, TILE_H = 16 };
    const uint32_t left = x0 % 16u, across = (left + c->width - 1u) / TILE_W + 1u,
                   down = (c->height - 1u) / TILE_H + 1u;
    for (uint32_t i = 0; i < across * down; i++) {
        uint32_t tile[TILE_H][TILE_W], column = i % across, row = i / across;
        if (c->order & POULSBACK_FRAME_FROM_RIGHT)
            column = across - 1u - column;
        if (c->order & POULSBACK_FRAME_FROM_BOTTOM)
            row = down - 1u - row;
        for (unsigned write = 0; write < 2; write++)
            for (uint32_t y = row * TILE_H; y < min((row + 1u) * TILE_H, c->height); y++)
                for (uint32_t x = max(column * TILE_W, left);
                     x < min((column + 1u) * TILE_W, left + c->width); x++) {
                    uint32_t *const texel = &tile[y % TILE_H][x % TILE_W];
                    if (write)
                        d->bits[(y0 + y) * COPY_W + x0 + x - left] = *texel;
                    else
                        *texel = s->bits[((uint32_t)sy + y) * COPY_W + (uint32_t)sx + x - left];
                }
    }
    return 0;
}
/* No request of X's reaches the 2D core. */
int drmIoctl(int fd, unsigned long request, void *arg)
{
    (void)fd, (void)arg;
    CHECK(request == DMA_BUF_IOCTL_SYNC);
    return 0;
}
/* A dma-buf, always idle. */
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
    (void)fd, (void)handle, (void)flags;
    *prime_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    CHECK(*prime_fd >= 0);
    return 0;
}
Bool QueueWorkProc(Bool (*function)(ClientPtr, void *), ClientPtr client, void *closure)
{
    (void)function, (void)client, (void)closure;
    return TRUE;
}
void xf86Msg(MessageType type, const char *format, ...)
{
    (void)type, (void)format;
}
/* fb, which X lets touch no memory that a job still names. */
static unsigned fb_ops;
void fbSolid(FbBits *dst, FbStride stride, int x, int bpp, int width, int height, FbBits and,
             FbBits xor)
{
    CHECK(bpp == 32 && !canvases[0].priv.pending && !canvases[1].priv.pending);
    fb_ops++;
    for (int y = 0; y < height; y++)
        for (int i = 0; i < width / 32; i++)
            dst[y * stride + x / 32 + i] = (dst[y * stride + x / 32 + i] & and) ^ xor;
}
void fbBlt(FbBits *src, FbStride src_stride, int src_x, FbBits *dst, FbStride dst_stride, int dst_x,
           int width, int height, int alu, FbBits pm, int bpp, Bool reverse, Bool upsidedown)
{
    CHECK(alu == GXcopy && pm == FB_ALLONES && bpp == 32 && !canvases[0].priv.pending &&
          !canvases[1].priv.pending);
    fb_ops++;
    for (int i = 0; i < height; i++)
        for (int k = 0; k < width / 32; k++) {
            const int y = upsidedown ? height - 1 - i : i, x = reverse ? width / 32 - 1 - k : k;
            dst[y * dst_stride + dst_x / 32 + x] = src[y * src_stride + src_x / 32 + x];
        }
}

static struct poulsback_2d_op copy_op(int sx, int sy, int x, int y, uint32_t w, uint32_t h)
{
    return (struct poulsback_2d_op){
        .kind = POULSBACK_2D_COPY, .rop = GXcopy, .rect = {x, y, w, h}, .src_x = sx, .src_y = sy};
}
/* The first N of OPS made one after another on copies of both memories. */
static void copies_oracle(const struct canvas *src, const struct canvas *dst,
                          const struct poulsback_2d_op *ops, uint32_t n, uint32_t *want)
{
    static uint32_t from[COPY_W * COPY_H];
    memcpy(want, dst->bits, sizeof(dst->bits));
    memcpy(from, src->bits, sizeof(from));
    for (uint32_t i = 0; i < n; i++) {
        if (src == dst)
            memcpy(from, want, sizeof(from));
        for (uint32_t y = 0; y < ops[i].rect.height; y++)
            memcpy(&want[(ops[i].rect.y + (int)y) * COPY_W + ops[i].rect.x],
                   &from[(ops[i].src_y + (int)y) * COPY_W + ops[i].src_x], ops[i].rect.width * 4);
    }
}
/* Copies OPS from canvas S to canvas D with submit AT (0: none) failing; WANT operations count as
 * done and DRAWN of them, the first ones, are in the target. */
static void copies_case(uint32_t s, uint32_t d, const struct poulsback_2d_op *ops, uint32_t count,
                        unsigned at, int error, enum poulsback_publication publication,
                        uint32_t want, uint32_t drawn, unsigned accepted)
{
    static uint32_t expected[COPY_W * COPY_H];
    unsigned long jobs = 0;
    PixmapPtr src = canvas(s, COPY_W, COPY_H), dst = s == d ? src : canvas(d, COPY_W, COPY_H);
    copies_oracle(canvas_of(s), canvas_of(d), ops, drawn, expected);
    submits = idles = 0;
    submit_at = at;
    submit_error = error;
    submit_publication = publication;
    pb.accel = TRUE;
    pb.lost = render.held = render.unknown = FALSE;
    CHECK(poulsback_render_copy(&pb, src, dst, ops, count, &jobs) == want);
    CHECK(!memcmp(canvas_of(d)->bits, expected, sizeof(expected)));
    CHECK(jobs == accepted);
    CHECK(render.unknown == (publication != POULSBACK_PUBLICATION_NOT) &&
          render.held == (render.unknown || error == -EIO || error == -ENODEV) &&
          pb.accel == !render.held);
}

static void checks_copies(void)
{
    /* the second writes over a part of the first, and the last ends at both pixmaps' edges */
    const struct poulsback_2d_op apart[3] = {copy_op(0, 0, 10, 3, 20, 10),
                                             copy_op(40, 20, 15, 5, 9, 9),
                                             copy_op(32, 54, 32, 54, 32, 10)};
    /* each reads what the one before it wrote; the first and last overlap themselves: one job in
     * the order of its tiles, or two through the stage */
    const struct poulsback_2d_op within[3] = {copy_op(0, 0, 3, 2, 30, 20),
                                              copy_op(4, 4, 40, 10, 20, 20),
                                              copy_op(41, 11, 40, 10, 19, 19)};
    const enum poulsback_publication none = POULSBACK_PUBLICATION_NOT,
                                     may = POULSBACK_PUBLICATION_MAY;
    const unsigned over = render.core == SGX_USE_SGX545 ? 1 : 2; /* the jobs of such a copy */
    render.rect = render.rects;
    screen.CreatePixmap = create_stage;
    screen.DestroyPixmap = destroy_stage;
    undrawn = 0;
    copies_case(1, 2, apart, 3, 0, 0, none, 3, 3, 1);
    CHECK(submits == 1 && canvases[0].priv.pending && canvases[1].priv.pending);
    /* the word whole: no blend and no forced alpha */
    CHECK(drawn_key.source == SGX535_RENDER_ARGB && !drawn_key.target_opaque &&
          drawn_epilogue.target == SGX535_FS_TARGET_B8G8R8A8 && !drawn_epilogue.blend &&
          drawn_epilogue.colormask == 15);
    CHECK(!frame.x && !frame.y && frame.width == 64 && frame.height == 64);
    CHECK(!undrawn);
    copies_case(1, 1, within, 3, 0, 0, none, 3, 3, 2 * over + 1);
    CHECK(submits == 2 * over + 1 && undrawn == submits);
    undrawn = 0;
    /* several rectangles load and store the columns and rows that they touch */
    copies_case(1, 2, apart, 2, 0, 0, none, 2, 2, 1);
    CHECK(!frame.x && !frame.y && frame.width == 32 && frame.height == 32 && !undrawn);
    /* one alone is a job without a draw, and of its own pixels */
    copies_case(1, 2, &apart[2], 1, 0, 0, none, 1, 1, 1);
    CHECK(frame.x == 32 && frame.y == 54 && frame.width == 32 && frame.height == 10);
    copies_case(1, 2, &within[1], 1, 0, 0, none, 1, 1, 1);
    CHECK(frame.x == 40 && frame.y == 10 && frame.width == 20 && frame.height == 20);
    CHECK(undrawn == 2);
    /* within one pixmap just as far as its own size, either way, and one pixel less */
    const struct poulsback_2d_op beside[4] = {
        copy_op(1, 5, 13, 7, 12, 9), copy_op(20, 5, 21, 14, 12, 9), copy_op(1, 5, 12, 7, 12, 9),
        copy_op(20, 5, 21, 13, 12, 9)};
    for (unsigned i = 0; i < 4; i++)
        copies_case(1, 1, &beside[i], 1, 0, 0, none, 1, 1, i < 2 ? 1 : over);
    /* scrolls over their own pixels, by one and by many, in the eight directions */
    for (int by = 1; by <= 17; by += 16)
        for (int way = 0; way < 9; way++) {
            const int dx = (way % 3 - 1) * by, dy = (way / 3 - 1) * by;
            const struct poulsback_2d_op scroll = copy_op(18, 19, 18 + dx, 19 + dy, 27, 25);
            if (dx || dy)
                copies_case(1, 1, &scroll, 1, 0, 0, none, 1, 1, over);
        }
    /* refused: the rest is the caller's, whichever half of a copy through the stage it was */
    copies_case(1, 2, apart, 3, 1, -EINVAL, none, 0, 0, 0);
    copies_case(1, 1, within, 3, over + 1, -EINVAL, none, 1, 1, over);
    for (unsigned half = 0; half < over; half++)
        copies_case(1, 1, within, 3, over + 2 + half, -EINVAL, none, 2, 2, over + 1 + half);
    /* capacity: one wait and one more submit */
    copies_case(1, 2, apart, 3, 1, -ENOSPC, none, 3, 3, 1);
    CHECK(submits == 2 && idles == 1);
    copies_case(1, 2, apart, 1, 1, -ENOSPC, none, 1, 1, 1);
    CHECK(submits == 2 && idles == 1);
    submit_repeats = 1;
    copies_case(1, 2, apart, 3, 1, -ENOSPC, none, 0, 0, 0);
    CHECK(submits == 2 && idles == 1);
    copies_case(1, 2, apart, 1, 1, -ENOSPC, none, 0, 0, 0);
    CHECK(submits == 2 && idles == 1);
    submit_repeats = 0;
    /* lost and known not to be submitted: the rest is still the caller's */
    copies_case(1, 2, apart, 3, 1, -EIO, none, 0, 0, 0);
    copies_case(1, 1, within, 3, over + 2, -ENODEV, none, 2, 2, over + 1);
    /* unknown: nothing is left to draw again, nothing more is submitted, and what touches the
     * pixmaps next waits for the job */
    canvases[0].priv.pending = canvases[1].priv.pending = FALSE;
    copies_case(1, 2, apart, 3, 1, -EFAULT, may, 3, 0, 0);
    CHECK(canvases[0].priv.pending && canvases[1].priv.pending);
    copies_case(1, 1, within, 3, over + 2, -EFAULT, may, 3, 2, over + 1);
    CHECK(submits == over + 2);
    canvases[0].priv.pending = canvases[1].priv.pending = FALSE;
    copies_case(1, 2, apart, 1, 1, -EFAULT, may, 1, 0, 0);
    CHECK(submits == 1 && canvases[0].priv.pending && canvases[1].priv.pending);
    render.held = render.unknown = pb.lost = FALSE;
    pb.accel = TRUE;
    /* one BO through two pixmaps, and a target the 3D core cannot load */
    unsigned long jobs = 0;
    submit_at = submits = 0;
    PixmapPtr src = canvas(1, COPY_W, COPY_H), dst = canvas(2, COPY_W, COPY_H);
    canvases[1].priv.handle = 1;
    CHECK(!poulsback_render_copy(&pb, src, dst, apart, 3, &jobs));
    CHECK(!poulsback_render_copy(&pb, src, dst, apart, 1, &jobs));
    canvases[1].priv.handle = 2;
    dst->drawable.width = COPY_W + 1;
    CHECK(!poulsback_render_copy(&pb, src, dst, apart, 3, &jobs) && !submits && !jobs);
    CHECK(!render.submitted && !render.completed && !render.quads); /* not Render's */
}

/* The pixel whole, alpha too, over exactly the rectangles; the count as a copy's. */
static void checks_fills(void)
{
    static uint32_t want[COPY_W * COPY_H];
    struct poulsback_2d_op ops[JOB_QUADS + 1];
    unsigned long jobs = 0;
    PixmapPtr dst = canvas(2, COPY_W, COPY_H);
    memcpy(want, canvases[1].bits, sizeof(want));
    for (int i = 0; i <= JOB_QUADS; i++) {
        ops[i] = (struct poulsback_2d_op){.kind = POULSBACK_2D_FILL,
                                          .rop = GXcopy,
                                          .pixel = 0x7f01fe80,
                                          .rect = {7 * i, 6 * i, 5, 9}};
        for (int y = 0; y < 9; y++)
            for (int x = 0; x < 5; x++)
                want[(6 * i + y) * COPY_W + 7 * i + x] = 0x7f01fe80;
    }
    submits = submit_at = 0;
    CHECK(poulsback_render_fill(&pb, dst, ops, JOB_QUADS + 1, &jobs) == JOB_QUADS + 1);
    CHECK(submits == 2 && jobs == 2 && !memcmp(canvases[1].bits, want, sizeof(want)));
    CHECK(canvases[1].priv.pending && !render.submitted);
    CHECK(drawn_key.source == SGX535_RENDER_SOLID && !drawn_key.target_opaque &&
          drawn_epilogue.target == SGX535_FS_TARGET_B8G8R8A8 && !drawn_epilogue.blend);
    submits = 0;
    submit_at = 1;
    submit_error = -EINVAL;
    submit_publication = POULSBACK_PUBLICATION_NOT;
    CHECK(!poulsback_render_fill(&pb, dst, ops, 2, &jobs) && jobs == 2 && pb.accel);
    submits = 0;
    submit_error = -EFAULT;
    submit_publication = POULSBACK_PUBLICATION_MAY;
    CHECK(poulsback_render_fill(&pb, dst, ops, 2, &jobs) == 2 && jobs == 2 && !pb.accel);
    render.held = render.unknown = pb.lost = FALSE;
    pb.accel = TRUE;
    submit_at = submits = 0;
}

/* One operation from canvas S (0: a fill) onto canvas D through EXA's hooks. */
struct x_op {
    uint32_t s, d;
    struct poulsback_2d_op o;
};
static void x_draw(const struct x_op *x)
{
    const struct poulsback_2d_rect *to = &x->o.rect;
    PixmapPtr dst = &canvas_of(x->d)->pixmap;
    if (x->s) {
        CHECK(PrepareCopy(&canvas_of(x->s)->pixmap, dst, 1, 1, GXcopy, ~0ul));
        Copy(dst, x->o.src_x, x->o.src_y, to->x, to->y, (int)to->width, (int)to->height);
        DoneCopy(dst);
    } else {
        CHECK(PrepareSolid(dst, GXcopy, ~0ul, x->o.pixel));
        Solid(dst, to->x, to->y, to->x + (int)to->width, to->y + (int)to->height);
        DoneSolid(dst);
    }
}

/* X's open job from the hooks to the pixels: two pixmaps in use, copied both ways, filled and
 * scrolled. Whichever of its submits is refused, and after a loss in the middle, the pixels are those
 * of the operations in their order. */
static void checks_x_job(void)
{
    static const struct x_op x[] = {
        {1, 2, {.rect = {10, 3, 20, 10}}},
        {1, 2, {.rect = {15, 5, 9, 9}, .src_x = 40, .src_y = 20}},
        {0, 2, {.rect = {12, 4, 9, 30}, .pixel = 0x11223344}},
        {0, 2, {.rect = {0, 60, 64, 4}, .pixel = 0x11223344}},
        {0, 2, {.rect = {14, 6, 3, 3}, .pixel = 0xff000001}},
        {2, 1, {.rect = {30, 30, 20, 20}, .src_x = 10, .src_y = 3}},
        {1, 1, {.rect = {31, 33, 25, 25}, .src_x = 28, .src_y = 28}},
        {1, 1, {.rect = {3, 2, 30, 34}, .src_x = 5, .src_y = 6}},
        {1, 2, {.rect = {0, 20, 40, 40}, .src_x = 1, .src_y = 2}},
    };
    enum { N = sizeof(x) / sizeof(x[0]) };
    const unsigned all_submits = render.core == SGX_USE_SGX545 ? 7 : 9; /* two scrolls */
    static const int errors[] = {-EINVAL, -ENOSPC, -EIO};
    static uint32_t want[2][COPY_W * COPY_H], from[COPY_W * COPY_H];
    submit_publication = POULSBACK_PUBLICATION_NOT;
    for (unsigned e = 0; e < 3; e++)
        for (unsigned at = 0; at <= all_submits; at++) {
            for (uint32_t c = 0; c < 2; c++) {
                canvas(c + 1, COPY_W, COPY_H);
                canvases[c].priv.pending = TRUE;
                memcpy(want[c], canvases[c].bits, sizeof(want[c]));
            }
            pb.accel = TRUE;
            pb.lost = render.held = render.unknown = FALSE;
            submits = fb_ops = 0;
            submit_at = at;
            submit_error = errors[e];
            const unsigned long ran = job_ops, refused = refused_ops, left = unaccelerated_ops;
            for (unsigned i = 0; i < N; i++) {
                const struct poulsback_2d_op *o = &x[i].o;
                if (x[i].s)
                    memcpy(from, want[x[i].s - 1], sizeof(from));
                for (uint32_t y = 0; y < o->rect.height; y++)
                    for (uint32_t k = 0; k < o->rect.width; k++)
                        want[x[i].d - 1][((uint32_t)o->rect.y + y) * COPY_W + (uint32_t)o->rect.x +
                                         k] =
                            x[i].s
                                ? from[((uint32_t)o->src_y + y) * COPY_W + (uint32_t)o->src_x + k]
                                : o->pixel;
                x_draw(&x[i]);
            }
            CHECK(!submits && canvases[0].priv.queued && canvases[1].priv.queued);
            poulsback_exa_flush(&pb);
            CHECK(!memcmp(canvases[0].bits, want[0], sizeof(want[0])) &&
                  !memcmp(canvases[1].bits, want[1], sizeof(want[1])));
            CHECK(!canvases[0].priv.queued && !canvases[1].priv.queued && !job.op_count);
            const Bool lost = at && errors[e] == -EIO, all = !at || errors[e] == -ENOSPC;
            CHECK(pb.lost == lost && (fb_ops == 0) == all);
            CHECK(submits == (lost ? at : at && !all ? submits : all_submits + (at != 0)));
            CHECK(job_ops - ran + fb_ops == N &&
                  (lost ? unaccelerated_ops - left : refused_ops - refused) == fb_ops);
        }
    pb.accel = TRUE;
    pb.lost = render.held = FALSE;
    submit_at = 0;
}

/* A client's buffer that the core's texture unit may not read whole is no source of a job: each such
 * draw is fb's and counted. Nor is it a target, which a job loads through that unit. */
static void checks_reach(void)
{
    const struct poulsback_2d_op op = copy_op(0, 0, 8, 8, 16, 16);
    const Bool far = render.core == SGX_USE_SGX545;
    const unsigned long before = render.outside;
    unsigned long jobs = 0;
    PixmapPtr from = canvas(1, COPY_W, COPY_H), to = canvas(2, COPY_W, COPY_H);
    canvases[0].priv.gpu_va = REACH - (1u << 20);
    submits = submit_at = 0;
    for (unsigned i = 0; i < 2; i++)
        CHECK(poulsback_render_copy(&pb, from, to, &op, 1, &jobs) == !far);
    CHECK(submits == (far ? 0u : 2u) && render.outside == before + (far ? 2u : 0u) && pb.accel);
    canvases[0].priv.gpu_va = REACH;
    canvases[1].priv.gpu_va = REACH - (2u << 20);
    CHECK(poulsback_render_copy(&pb, from, to, &op, 1, &jobs) == !far);
    CHECK(submits == (far ? 0u : 3u) && render.outside == before + (far ? 2u : 0u));
}

/* X's open job, where it names an operand, goes before the draw sets its samplers: without a 2D core
 * it is a copy that sets them itself. */
static void queue_copy(void)
{
    canvases[0].priv.shared = TRUE; /* no copy of it is the CPU's */
    x_draw(&(struct x_op){2, 1, {.rect = {0, 0, 4, 4}}});
    CHECK(canvases[0].priv.queued);
    submits = 0;
}
static void checks_open_job(void)
{
    PixmapPtr from = canvas(1, COPY_W, COPY_H), to = canvas(3, COPY_W, COPY_H);
    canvas(2, COPY_W, COPY_H);
    PictureRec src = {.pDrawable = &from->drawable, .format = PICT_a8r8g8b8},
               dst = {.pDrawable = &to->drawable, .format = PICT_x8r8g8b8};
    struct sgx535_texture_layout layout;
    struct sgx_texture_words words;
    CHECK(texture(&render, from, SGX535_TEXEL_B8G8R8A8_UNORM, &layout, &words));
    queue_copy();
    CHECK(prepare_composite(PictOpOver, &src, NULL, &dst, from, NULL, to));
    CHECK(submits == 1 && !canvases[0].priv.queued &&
          !memcmp(&render.texture[0], &words, sizeof(words)) && words.word[3] == render.core);
    CHECK(render.sampled[0] == from && render.target == to && open_job.source == 1);
    render.active = FALSE;

    unsigned long jobs = 0;
    const struct poulsback_video_quad quad = {0, 0, 4, 4, {{0, 0}, {4, 4}}};
    queue_copy();
    CHECK(poulsback_render_video(&pb, SGX535_RENDER_YUV_YUY2, 0,
                                 (PixmapPtr[POULSBACK_VIDEO_PLANES]){from}, to, &quad, 1,
                                 &jobs) == 1);
    CHECK(submits == 2 && jobs == 1 && open_job.source == 1);
    CHECK(!frame.x && frame.width == 32);
    /* beside a 2D core a video's job keeps the target's width */
    pb.twod = TRUE;
    CHECK(poulsback_render_video(&pb, SGX535_RENDER_YUV_YUY2, 0,
                                 (PixmapPtr[POULSBACK_VIDEO_PLANES]){from}, to, &quad, 1,
                                 &jobs) == 1);
    CHECK(submits == 3 && !frame.x && frame.width == COPY_W && frame.height == 32);
    pb.twod = FALSE;
}

/* Whether X's jobs ran: the engine's word for it, asked for only where there is one. */
static void checks_failed(void)
{
    idles = 0;
    CHECK(render.engine && !poulsback_render_jobs_failed(&pb) && idles == 1 && pb.accel);
    idle_error = -EIO;
    CHECK(poulsback_render_jobs_failed(&pb) && pb.lost && !pb.accel && render.held);
    CHECK(poulsback_render_jobs_failed(&pb) && idles == 2); /* lost stays lost */
    idle_error = 0;
    render.held = pb.lost = FALSE;
    pb.accel = TRUE;
    render.engine = NULL;
    CHECK(!poulsback_render_jobs_failed(&pb) && idles == 2);
}

int main(void)
{
    static const enum sgx_use_core cores[] = {SGX_USE_SGX535, SGX_USE_SGX545};
    pb.render = &render;
    pb.copies = POULSBACK_COPIES_EQUAL;
    for (unsigned i = 0; i < sizeof(cores) / sizeof(cores[0]); i++) {
        render.core = cores[i];
        while (render.programs) { /* a screen has one core: the other's programs are not its own */
            struct render_program *p = render.programs;
            render.programs = p->next;
            free(p);
        }
        checks_copies();
        checks_fills();
        checks_x_job();
        checks_open_job();
        checks_reach();
        checks_failed();
    }
    printf("PASS: X's copies and fills by the 3D core (%lu checks)\n", checks);
    return 0;
}
