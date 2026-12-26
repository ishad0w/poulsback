// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's Composite above EXA's (src/xorg/poulsback_render.c): a request whose source or mask has
 * a convolution filter is fb's, with every pixmap open to the CPU, whatever EXA would make of its
 * formats, repeat and size; one with a nearest, bilinear or fast filter stays EXA's. EXA's stand-in
 * takes the shortcuts of the server's exaComposite, which looks at no filter: a copy, a tile or a
 * fill with the source's texels, and no repeat where the rectangle lies inside the source. It tiles
 * a window its position off unless the driver refuses the copies, which a copy must not lose. It
 * would also copy a window's rectangle from outside its pixmap. The driver's own CheckComposite
 * takes for the 3D core a picture whose filter samples texel centres.
 * Then each operator's blend factors.
 * Then the window state of a draw and the fragment programs, compiled as the driver does.
 * Then the composites of the 2D core, from CheckComposite to what it is told to draw: which plain
 * Overs and turned copies it gets, which stay with fb, and none on a kernel without the feature. */
#include "poulsback_render.c"
#include "sgx535_scene.h"

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define SIZE 8
struct surface {
    PixmapRec pixmap;
    PictureRec picture;
    struct poulsback_pixmap priv;
    uint32_t bits[SIZE * SIZE];
    Bool written;
};

static ScreenRec screen;
static struct poulsback pb;
static ScrnInfoRec scrn = {.driverPrivate = &pb};
static struct poulsback_render render;
static unsigned by_exa, by_fb;
/* What the 2D core was told to draw, and fb's last operator when only the calls count. */
static struct {
    uint32_t kind, flags;
    BoxRec box;
    int x, y;
} to_2d[4];
static unsigned by_2d;
static Bool counting;
static int fb_op;

ScrnInfoPtr xf86ScreenToScrn(ScreenPtr s)
{
    CHECK(s == &screen);
    return &scrn;
}
void *exaGetPixmapDriverPrivate(PixmapPtr pixmap)
{
    return pixmap->exa_driver_priv;
}
/* EXA hides a pixmap's bits outside an access. */
void *poulsback_exa_cpu_access(PixmapPtr pixmap, Bool write)
{
    struct surface *s = (struct surface *)pixmap;
    void *hidden = pixmap->devPrivate.ptr;
    pixmap->devPrivate.ptr = s->bits;
    s->written |= write;
    return hidden;
}
/* What no composite here may reach: the 3D core's side of the driver, and regions. */
static __attribute__((used)) void unreached(void)
{
    fprintf(stderr, "FAIL: a call that no case here may make\n");
    exit(1);
}
#define UNREACHED(name) __asm__(".globl " #name "\n.set " #name ", unreached")
/* For the composite hook's copy of an opaque picture: poulsback_exa_opaque() below says that none is.
 * An optimised build folds that branch away, a coverage build keeps its calls. */
UNREACHED(RegionInit);
UNREACHED(RegionIntersect);
UNREACHED(RegionUninit);
UNREACHED(poulsback_engine_abort);
UNREACHED(poulsback_engine_create);
UNREACHED(poulsback_engine_draw_gpu);
UNREACHED(poulsback_engine_idle);
UNREACHED(poulsback_engine_load);
UNREACHED(poulsback_engine_prepare);
UNREACHED(poulsback_engine_sequence);
UNREACHED(poulsback_engine_stream);
UNREACHED(poulsback_engine_submit);
UNREACHED(poulsback_exa_copy);
UNREACHED(poulsback_exa_export);
UNREACHED(poulsback_exa_flush);
UNREACHED(poulsback_exa_lost);
UNREACHED(poulsback_fence_reference);
UNREACHED(poulsback_frame_fragment_init);
UNREACHED(sgx535_isp_words);
UNREACHED(sgx535_texture_layout_init);
UNREACHED(sgx535_texture_layout_pitched);
UNREACHED(sgx535_texture_words);

/* The pitch of a pixmap that create_pixmap() makes. */
uint32_t sgx535_background_stride_load_pitch(uint32_t width, uint32_t height)
{
    (void)height;
    return width * 4;
}
void *poulsback_exa_expose(PixmapPtr pixmap)
{
    void *hidden = pixmap->devPrivate.ptr;
    pixmap->devPrivate.ptr = ((struct poulsback_pixmap *)pixmap->exa_driver_priv)->map;
    return hidden;
}
uint32_t poulsback_exa_now_ms(void)
{
    return 0;
}
void poulsback_exa_pass_client_pixels(PixmapPtr src, PixmapPtr dst, uint32_t now)
{
    (void)src, (void)dst, (void)now;
}
void poulsback_exa_settle(PixmapPtr pixmap)
{
    (void)pixmap;
}
void poulsback_exa_idle(struct poulsback_pixmap *priv)
{
    (void)priv;
}
Bool poulsback_exa_queued(const struct poulsback_pixmap *priv)
{
    return priv->queued;
}
static Bool copies;
Bool poulsback_exa_copies(PixmapPtr pixmap)
{
    (void)pixmap;
    return copies;
}
Bool poulsback_exa_transfers(const struct poulsback *ddx, PixmapPtr src, PixmapPtr dst)
{
    return ddx->accel && src != dst;
}
void poulsback_exa_transfer(struct poulsback *ddx, PixmapPtr src, PixmapPtr dst, uint32_t kind,
                            uint32_t flags, const BoxRec *box, int x, int y)
{
    (void)ddx, (void)src, (void)dst;
    CHECK(by_2d < 4);
    to_2d[by_2d].kind = kind;
    to_2d[by_2d].flags = flags;
    to_2d[by_2d].box = *box;
    to_2d[by_2d].x = x;
    to_2d[by_2d++].y = y;
}
Bool poulsback_exa_opaque(PixmapPtr pixmap)
{
    (void)pixmap;
    return FALSE;
}
Bool poulsback_exa_copy_whole(PixmapPtr src, PixmapPtr dst, int sx, int top, Bool flipped,
                              Bool opaque)
{
    (void)src, (void)dst, (void)sx, (void)top, (void)flipped, (void)opaque;
    return FALSE;
}
Bool poulsback_exa_copy_region(PixmapPtr src, PixmapPtr dst, RegionPtr region, int dx, int dy)
{
    (void)src, (void)dst, (void)region, (void)dx, (void)dy;
    return FALSE;
}
void poulsback_exa_drop_fill(PixmapPtr pixmap)
{
    (void)pixmap;
}
int RegionNumRects(RegionPtr region)
{
    (void)region;
    return 1;
}
BoxPtr RegionRects(RegionPtr region)
{
    return &region->extents;
}

/* The blue byte alone: the surfaces hold grey, opaque texels. */
static int texel(const PictureRec *p, int x, int y)
{
    const struct surface *s = (const struct surface *)p->pDrawable;
    const int w = p->pDrawable->width, h = p->pDrawable->height;
    if (p->repeat) {
        x = (x % w + w) % w;
        y = (y % h + h) % h;
    } else if (x < 0 || y < 0 || x >= w || y >= h)
        return 0;
    return (int)(s->bits[y * SIZE + x] & 0xffu);
}
/* A kernel of 3 x 1, its middle on the pixel's texel, in 16.16 after its size as X keeps it. */
static int32_t kernel[] = {3 << 16, 1 << 16, 1 << 14, 1 << 14, 1 << 14};
static uint32_t grey(int v)
{
    return 0xff000000u | (uint32_t)v * 0x010101u;
}
static uint32_t sampled(const PictureRec *p, int x, int y)
{
    if (p->filter != PictFilterConvolution)
        return grey(texel(p, x, y));
    int sum = 0;
    for (int i = 0; i < 3; i++)
        sum += p->filter_params[2 + i] * texel(p, x + i - 1, y);
    return grey(sum >> 16);
}

void fbComposite(CARD8 op, PicturePtr src, PicturePtr mask, PicturePtr dst, INT16 sx, INT16 sy,
                 INT16 mx, INT16 my, INT16 dx, INT16 dy, CARD16 width, CARD16 height)
{
    struct surface *d = (struct surface *)dst->pDrawable;
    (void)mx, (void)my;
    by_fb++;
    fb_op = op;
    if (counting)
        return;
    CHECK(d->pixmap.devPrivate.ptr && d->written);
    CHECK(((PixmapPtr)src->pDrawable)->devPrivate.ptr);
    CHECK(!mask || ((PixmapPtr)mask->pDrawable)->devPrivate.ptr);
    CHECK(!src->alphaMap || ((PixmapPtr)src->alphaMap->pDrawable)->devPrivate.ptr);
    CHECK(!mask || !mask->alphaMap || ((PixmapPtr)mask->alphaMap->pDrawable)->devPrivate.ptr);
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++)
            d->bits[(dy + y) * SIZE + dx + x] = sampled(src, sx + x, sy + y);
}
static void exa_composite(CARD8 op, PicturePtr src, PicturePtr mask, PicturePtr dst, INT16 sx,
                          INT16 sy, INT16 mx, INT16 my, INT16 dx, INT16 dy, CARD16 width,
                          CARD16 height)
{
    struct surface *d = (struct surface *)dst->pDrawable;
    (void)op, (void)mask, (void)mx, (void)my;
    by_exa++;
    CHECK(!d->pixmap.devPrivate.ptr);
    const Bool inside =
        sx + width <= src->pDrawable->width && sy + height <= src->pDrawable->height;
    if (src->repeat && !inside && pb.copies != POULSBACK_COPIES_NONE) {
        sx -= dst->pDrawable->x;
        sy -= dst->pDrawable->y;
    }
    /* A copy between depths is allowed for one that EXA makes with every pixel right. */
    CHECK((pb.copies == POULSBACK_COPIES_NARROWER) == (inside && !src->clientClip));
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++)
            d->bits[(dy + y) * SIZE + dx + x] = grey(texel(src, sx + x, sy + y));
}

static struct surface *surface(struct surface *s, uint32_t format, int width, int height)
{
    static RegionRec clip = {.extents = {0, 0, SIZE, SIZE}};
    memset(s, 0, sizeof(*s));
    s->pixmap.drawable = (DrawableRec){.type = DRAWABLE_PIXMAP,
                                       .depth = format == PICT_a8r8g8b8 ? 32 : 24,
                                       .bitsPerPixel = 32,
                                       .width = (unsigned short)width,
                                       .height = (unsigned short)height,
                                       .pScreen = &screen};
    s->pixmap.exa_driver_priv = &s->priv;
    s->picture =
        (PictureRec){.pDrawable = &s->pixmap.drawable, .format = format, .pCompositeClip = &clip};
    for (int i = 0; i < SIZE * SIZE; i++)
        s->bits[i] = grey(i * 37 & 0xff);
    return s;
}

static struct surface source, second, target, alpha;
static int window_x, window_y; /* the target's place on the screen */
static RegionPtr source_clip;

/* Draws SOURCE with FILTER into a target of FORMAT and checks who drew it and every pixel. */
static void request(int op, uint32_t format, int filter, Bool repeat, int size, PicturePtr mask,
                    int at, int width)
{
    PicturePtr src = &surface(&source, PICT_a8r8g8b8, size, size)->picture;
    surface(&target, format, SIZE, SIZE);
    target.pixmap.drawable.x = (short)window_x;
    target.pixmap.drawable.y = (short)window_y;
    src->clientClip = source_clip;
    src->filter = filter;
    src->filter_params = kernel;
    src->filter_nparams = 5;
    src->repeat = repeat;
    src->repeatType = repeat ? RepeatNormal : RepeatNone;
    const Bool fb =
        filter == PictFilterConvolution || (mask && mask->filter == PictFilterConvolution);
    by_exa = by_fb = 0;
    CompositeRequest((CARD8)op, src, mask, &target.picture, (INT16)at, 1, 0, 0, 1, 2, (CARD16)width,
                     3);
    CHECK(by_fb == fb && by_exa == !fb);
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < width; x++)
            CHECK(target.bits[(2 + y) * SIZE + 1 + x] == sampled(src, at + x, 1 + y));
    /* and hidden from the CPU again */
    CHECK(!source.pixmap.devPrivate.ptr && !target.pixmap.devPrivate.ptr);
    CHECK(!mask || !((PixmapPtr)mask->pDrawable)->devPrivate.ptr);
    CHECK(pb.copies == POULSBACK_COPIES_EQUAL);
}

static struct surface backing; /* the window's pixmap */
static PixmapPtr window_pixmap(WindowPtr window)
{
    (void)window;
    return &backing.pixmap;
}
/* EXA may copy a window's rectangle while all of it lies in the window's pixmap. */
static void checks_window_source(void)
{
    static const struct {
        int x, y; /* the window's place on the screen; its size is SIZE x SIZE */
        int sx, sy;
        enum poulsback_copies copies;
    } cases[] = {
        {0, 0, 0, 0, POULSBACK_COPIES_NARROWER}, /* the same place as the pixmap */
        {0, 0, 4, 4, POULSBACK_COPIES_NARROWER}, /* its last pixels */
        {2, 0, 2, 0, POULSBACK_COPIES_NARROWER}, /* to the pixmap's right edge */
        {2, 0, 3, 0, POULSBACK_COPIES_NONE},     /* and past it */
        {0, 2, 0, 2, POULSBACK_COPIES_NARROWER}, /* to the bottom edge */
        {0, 2, 0, 3, POULSBACK_COPIES_NONE},     {-3, 0, 3, 0, POULSBACK_COPIES_NARROWER},
        {-3, 0, 2, 0, POULSBACK_COPIES_NONE},    {0, -3, 0, 3, POULSBACK_COPIES_NARROWER},
        {0, -3, 0, 2, POULSBACK_COPIES_NONE},
    };
    PicturePtr dst = &surface(&target, PICT_x8r8g8b8, SIZE, SIZE)->picture;
    surface(&backing, PICT_a8r8g8b8, SIZE, SIZE);
    screen.GetWindowPixmap = window_pixmap;
    /* unredirected the pixmap is the screen's; redirected it has a place of its own */
    for (int place = 0; place < 2; place++) {
        backing.pixmap.screen_x = (short)(place * 100);
        backing.pixmap.screen_y = (short)(place * 50);
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            WindowRec window = {.drawable = {.type = DRAWABLE_WINDOW,
                                             .depth = 32,
                                             .bitsPerPixel = 32,
                                             .x = (short)(cases[i].x + place * 100),
                                             .y = (short)(cases[i].y + place * 50),
                                             .width = SIZE,
                                             .height = SIZE,
                                             .pScreen = &screen}};
            PictureRec src = {.pDrawable = &window.drawable, .format = PICT_a8r8g8b8};
            CHECK(composite_copies(&src, dst, cases[i].sx, cases[i].sy, 4, 4) == cases[i].copies);
        }
    }
}

/* Render's factors by operator: Fa of the source and Fb of the destination, each times its picture.
 * An operator without a pair of its own is fb's. */
static void checks_operators(void)
{
    enum {
        ZERO = SGX535_FS_ZERO,
        ONE = SGX535_FS_ONE,
        AS = SGX535_FS_SRC_ALPHA,
        AD = SGX535_FS_DST_ALPHA,
        NOT_AS = SGX535_FS_ONE_MINUS_SRC_ALPHA,
        NOT_AD = SGX535_FS_ONE_MINUS_DST_ALPHA
    };
    static const struct {
        int op;
        uint8_t fa, fb;
    } table[] = {
        {PictOpClear, ZERO, ZERO},
        {PictOpSrc, ONE, ZERO},
        {PictOpDst, ZERO, ONE},
        {PictOpOver, ONE, NOT_AS},
        {PictOpOverReverse, NOT_AD, ONE},
        {PictOpIn, AD, ZERO},
        {PictOpInReverse, ZERO, AS},
        {PictOpOut, NOT_AD, ZERO},
        {PictOpOutReverse, ZERO, NOT_AS},
        {PictOpAtop, AD, NOT_AS},
        {PictOpAtopReverse, NOT_AD, AS},
        {PictOpXor, NOT_AD, NOT_AS},
        {PictOpAdd, ONE, ONE},
    };
    for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        for (int opaque = 0; opaque < 2; opaque++) {
            struct sgx535_fs_epilogue_key key;
            CHECK(blend(table[i].op, opaque, &key));
            CHECK(key.rgb_src == table[i].fa && key.alpha_src == table[i].fa);
            CHECK(key.rgb_dst == table[i].fb && key.alpha_dst == table[i].fb);
            CHECK(key.blend == (table[i].op != PictOpSrc) && key.rgb_eq == SGX535_FS_EQ_ADD &&
                  key.alpha_eq == SGX535_FS_EQ_ADD);
            CHECK(key.rounding == SGX535_FS_ROUND_TERMS && key.colormask == 15);
            CHECK(key.target == (opaque ? SGX535_FS_TARGET_RGB8 : SGX535_FS_TARGET_B8G8R8A8));
        }
    struct sgx535_fs_epilogue_key key;
    CHECK(!blend(PictOpSaturate, FALSE, &key) && !blend(PictOpSaturate, TRUE, &key));
}

static void checks_filters(void)
{
    static const int filters[] = {PictFilterNearest, PictFilterFast, PictFilterBilinear,
                                  PictFilterConvolution};
    static PictTransform half;
    PicturePtr src = &surface(&source, PICT_a8r8g8b8, SIZE, SIZE)->picture;
    PicturePtr mask = &surface(&second, PICT_a8r8g8b8, SIZE, SIZE)->picture;
    PicturePtr dst = &surface(&target, PICT_x8r8g8b8, SIZE, SIZE)->picture;
    for (unsigned f = 0; f < 4; f++) {
        const Bool taken = filters[f] != PictFilterConvolution;
        src->filter = filters[f];
        CHECK(CheckComposite(PictOpOver, src, NULL, dst) == taken);
        /* between texel centres the filters differ */
        src->transform = &half;
        CHECK(!CheckComposite(PictOpOver, src, NULL, dst));
        src->transform = NULL;
        src->filter = PictFilterNearest;
        mask->filter = filters[f];
        CHECK(CheckComposite(PictOpOver, src, mask, dst) == taken);
    }
}

/* The 2D core's composites: a source and a target of W x H, no pixels but the source's. */
enum { W = 200, H = 100 };
static uint32_t texels[W * H];
static WindowRec window;
static PictTransform turn;

static void plain(uint32_t source_format, uint32_t target_format)
{
    surface(&source, source_format, W, H)->priv.map = texels;
    source.pixmap.devKind = W * 4;
    surface(&target, target_format, W, H)->priv.flags = POULSBACK_BO_CPU_WC;
}

/* Draws the rectangles as EXA does. FALSE: declined, so EXA draws with fb. */
static Bool drawn(int op, PicturePtr mask, const struct poulsback_render_rect *q, unsigned n)
{
    by_2d = by_fb = 0;
    if (!CheckComposite(op, &source.picture, mask, &target.picture) ||
        !PrepareComposite(op, &source.picture, mask, &target.picture, &source.pixmap,
                          mask ? &second.pixmap : NULL, &target.pixmap))
        return FALSE;
    for (unsigned i = 0; i < n; i++)
        Composite(&target.pixmap, q[i].sx, q[i].sy, 0, 0, q[i].dx, q[i].dy, q[i].width,
                  q[i].height);
    CHECK(!by_2d && !by_fb);
    DoneComposite(&target.pixmap);
    CHECK(by_2d + by_fb == n && !render.active && !render.count);
    return TRUE;
}

/* The composite whose source, WC unless a case says otherwise, is turned by 180 degrees. */
static void turned(void)
{
    plain(PICT_x8r8g8b8, PICT_x8r8g8b8);
    source.priv.flags = POULSBACK_BO_CPU_WC;
    turn = (PictTransform){{{-65536, 0, W * 65536}, {0, -65536, H * 65536}, {0, 0, 65536}}};
    source.picture.transform = &turn;
    source.picture.filter = PictFilterNearest;
}

static void checks_turned_copies(void)
{
    /* in the middle; to the source's first pixel; past its left and its upper edge */
    static const struct poulsback_render_rect rects[] = {
        {.sx = 10, .sy = 20, .dx = 3, .dy = 4, .width = 50, .height = 30},
        {.sx = W - 8, .sy = H - 6, .width = 8, .height = 6},
        {.sx = W - 7, .sy = 0, .width = 8, .height = 6},
        {.sx = 0, .sy = H - 5, .width = 8, .height = 6}};
    turned();
    CHECK(drawn(PictOpSrc, NULL, rects, 2) && by_2d == 2);
    CHECK(to_2d[0].kind == POULSBACK_2D_COPY && to_2d[0].flags == POULSBACK_2D_TURN_180);
    CHECK(to_2d[0].box.x1 == 3 && to_2d[0].box.y1 == 4 && to_2d[0].box.x2 == 53 &&
          to_2d[0].box.y2 == 34);
    CHECK(to_2d[0].x == W - 60 && to_2d[0].y == H - 50 && !to_2d[1].x && !to_2d[1].y);
    /* None repeat writes zeros past an edge, which the 2D core would leave alone */
    CHECK(drawn(PictOpSrc, NULL, rects, 4) && by_2d == 2 && by_fb == 2 && fb_op == PictOpSrc);
    static const struct poulsback_render_rect other[] = {
        {.sx = -1, .sy = 0, .width = 8, .height = 6}, {.sx = 0, .sy = -1, .width = 8, .height = 6}};
    CHECK(drawn(PictOpSrc, NULL, other, 2) && !by_2d && by_fb == 2);
    /* fb reads an idle WB source, not one that waits for the GPU */
    source.priv.flags = 0;
    CHECK(!drawn(PictOpSrc, NULL, rects, 1));
    source.priv.queued = TRUE;
    CHECK(drawn(PictOpSrc, NULL, rects, 1) && by_2d == 1);
    /* an older kernel, or an operand the 2D core does not reach */
    turned();
    pb.twod_turn = FALSE;
    CHECK(!drawn(PictOpSrc, NULL, rects, 1));
    pb.twod_turn = TRUE;
    pb.accel = FALSE;
    CHECK(!drawn(PictOpSrc, NULL, rects, 1));
    pb.accel = TRUE;
    /* another operator, format, filter or transform */
    CHECK(!drawn(PictOpOver, NULL, rects, 1));
    source.picture.format = PICT_a8r8g8b8;
    CHECK(!drawn(PictOpSrc, NULL, rects, 1));
    turned();
    source.picture.filter = PictFilterBilinear;
    CHECK(!drawn(PictOpSrc, NULL, rects, 1));
    turned();
    turn.matrix[0][0] = 65536;
    CHECK(!drawn(PictOpSrc, NULL, rects, 1));
    /* A window has to be the whole of its pixmap. */
    static const struct {
        int x, y, width, height, screen_x, screen_y;
        Bool whole;
    } windows[] = {{0, 0, W, H, 0, 0, TRUE},      {0, 0, W - 1, H, 0, 0, FALSE},
                   {0, 0, W, H - 1, 0, 0, FALSE}, {1, 0, W, H, 0, 0, FALSE},
                   {0, 1, W, H, 0, 0, FALSE},     {0, 0, W, H, 5, 0, FALSE},
                   {0, 0, W, H, 0, 5, FALSE}};
    screen.GetWindowPixmap = window_pixmap;
    for (unsigned i = 0; i < sizeof(windows) / sizeof(windows[0]); i++) {
        turned();
        surface(&backing, PICT_x8r8g8b8, W, H);
        backing.pixmap.screen_x = (short)windows[i].screen_x;
        backing.pixmap.screen_y = (short)windows[i].screen_y;
        window = (WindowRec){.drawable = {.type = DRAWABLE_WINDOW,
                                          .depth = 24,
                                          .bitsPerPixel = 32,
                                          .x = (short)windows[i].x,
                                          .y = (short)windows[i].y,
                                          .width = (unsigned short)windows[i].width,
                                          .height = (unsigned short)windows[i].height,
                                          .pScreen = &screen}};
        source.picture.pDrawable = &window.drawable;
        CHECK(drawn(PictOpSrc, NULL, rects, 1) == windows[i].whole && by_2d == windows[i].whole);
    }
}

/* One Over of WIDTH x HEIGHT from the surfaces as they are. */
static Bool over(int width, int height)
{
    const struct poulsback_render_rect q = {
        .sx = -2, .sy = 3, .dx = 5, .dy = 6, .width = width, .height = height};
    return drawn(PictOpOver, NULL, &q, 1);
}

static void checks_overs(void)
{
    for (int i = 0; i < W * H; i++)
        texels[i] = 0x80402010u;
    plain(PICT_a8r8g8b8, PICT_x8r8g8b8);
    CHECK(over(64, 60) && by_2d == 1);
    CHECK(to_2d[0].kind == POULSBACK_2D_OVER && !to_2d[0].flags && to_2d[0].x == -2 &&
          to_2d[0].y == 3);
    CHECK(to_2d[0].box.x1 == 5 && to_2d[0].box.y1 == 6 && to_2d[0].box.x2 == 69 &&
          to_2d[0].box.y2 == 66);
    /* by the measured size, unless an operand is not the CPU's */
    CHECK(over(48, 48) && by_2d == 1);
    CHECK(over(47, 47) && by_fb == 1 && fb_op == PictOpOver);
    target.priv.queued = TRUE;
    CHECK(over(4, 4) && by_2d == 1);
    target.priv.queued = FALSE;
    source.priv.queued = TRUE;
    CHECK(over(4, 4) && by_2d == 1);
    source.priv.queued = FALSE;
    source.priv.flags = POULSBACK_BO_CPU_WC;
    CHECK(over(4, 4) && by_2d == 1);
    /* a promoted root buffer: only a large one, busy or not */
    source.priv.flags = 0;
    target.priv.promoted = target.priv.queued = TRUE;
    CHECK(over(128, 128) && by_fb == 1);
    CHECK(over(129, 128) && by_2d == 1);
    /* fb copies opaque pixels */
    plain(PICT_a8r8g8b8, PICT_x8r8g8b8);
    for (int i = 0; i < W * H; i++)
        texels[i] = 0xff402010u;
    CHECK(over(128, 90) && by_fb == 1);
    /* two idle WB pixmaps are fb's */
    target.priv.flags = 0;
    CHECK(!over(128, 90));
    /* The rest is not the 2D core's however busy its operands are; the 3D core's way declines them
     * here, as these surfaces have no GPU address. */
    for (unsigned i = 0; i < 9; i++) {
        plain(i == 1 ? PICT_x8r8g8b8 : PICT_a8r8g8b8, i == 2 ? PICT_a8r8g8b8 : PICT_x8r8g8b8);
        source.priv.queued = target.priv.queued = TRUE;
        source.picture.repeat = i == 3 || i == 4;
        source.picture.repeatType = i == 3 ? RepeatNormal : i == 4 ? RepeatPad : RepeatNone;
        pb.twod_over = i != 5;
        pb.accel = i != 6;
        const struct poulsback_render_rect q = {.width = 128, .height = 90};
        PicturePtr mask = i == 7 ? &surface(&second, PICT_a8r8g8b8, W, H)->picture : NULL;
        CHECK(drawn(i == 8 ? PictOpAdd : PictOpOver, mask, &q, 1) == !i && by_2d == !i && !by_fb);
    }
    pb.accel = pb.twod_over = TRUE;
}

/* The stage of a target over the 3D core's size: one that grows and one the 2D core cannot copy go
 * with their buffers. */
static int stages, buffers_released, stages_freed;
static PixmapPtr create_pixmap(ScreenPtr s, int width, int height, int depth, unsigned hint)
{
    struct surface *made = calloc(1, sizeof(*made));
    CHECK(made && s == &screen && !hint);
    made->priv = (struct poulsback_pixmap){.map = made->bits, .gpu_va = 0x1000, .fd = -1};
    made->pixmap = (PixmapRec){.drawable = {.type = DRAWABLE_PIXMAP,
                                            .depth = (unsigned char)depth,
                                            .bitsPerPixel = 32,
                                            .width = (unsigned short)width,
                                            .height = (unsigned short)height,
                                            .pScreen = s},
                               .refcnt = 1,
                               .devKind = width * 4,
                               .exa_driver_priv = &made->priv};
    stages++;
    return &made->pixmap;
}
void exa_pixmap_destroyed(PixmapPtr pixmap)
{
    pixmap->exa_driver_priv = NULL;
    buffers_released++;
}
static Bool destroy_pixmap(PixmapPtr pixmap)
{
    CHECK(pixmap->refcnt == 1 && !pixmap->exa_driver_priv);
    free(pixmap);
    stages_freed++;
    return TRUE;
}
static void checks_stage(void)
{
    PixmapPtr on = &surface(&target, PICT_a8r8g8b8, SIZE, SIZE)->pixmap;
    screen.CreatePixmap = create_pixmap;
    screen.DestroyPixmap = destroy_pixmap;
    copies = TRUE;
    CHECK(stage_of(&render, on, 100, 50) && stages == 1);
    CHECK(render.stage->drawable.width == 128 && render.stage->drawable.height == 64);
    CHECK(stage_of(&render, on, 128, 64) && stages == 1 && !buffers_released);
    CHECK(stage_of(&render, on, 200, 50) && stages == 2 && buffers_released == 1);
    CHECK(render.stage->drawable.width == 256 && render.stage->drawable.height == 64);
    copies = FALSE;
    CHECK(!stage_of(&render, on, 300, 50) && stages == 3 && buffers_released == 3);
    CHECK(!render.stage && !render.stage_priv && stages_freed == 3);
}

/* The window state of a target is one the scene builder takes, at the target's own size, without
 * depth and with an opaque black solid. */
static void checks_shape(void)
{
    static const uint32_t sizes[][2] = {{1, 1}, {640, 360}, {2048, 1024}};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        struct sgx535_scene scene;
        poulsback_frame_shape s;
        memset(&s, 0xa5, sizeof(s));
        shape(sizes[i][0], sizes[i][1], &s);
        CHECK(sgx535_scene_build(&s, &scene));
        CHECK(s.no_depth && !s.scene.packed_background_argb && !s.scene.foreground.cull);
        CHECK(s.scene.foreground.width == sizes[i][0] && s.scene.foreground.height == sizes[i][1]);
        float black[4];
        memcpy(black, s.scene.foreground.uniforms, sizeof(black));
        CHECK(!black[0] && !black[1] && !black[2] && black[3] == 1.0f);
    }
}

/* VARIANT holds what the compiler makes of KEY with EPILOGUE. */
static void same_program(const struct sgx535_fs_variant *variant,
                         const struct sgx535_render_key *key,
                         const struct sgx535_fs_epilogue_key *epilogue)
{
    static struct sgx535_render_ir ir;
    static struct sgx535_fs_program body;
    static struct sgx535_fs_variant want;
    CHECK(sgx535_render_ir(key, &ir) == SGX535_FS_OK);
    CHECK(sgx535_fs_compile(ir.instruction, ir.count, &ir.key, &body) == SGX535_FS_OK);
    CHECK(sgx535_fs_link(&body, epilogue, &want) == SGX535_FS_OK);
    CHECK(want.instruction_count && variant->instruction_count == want.instruction_count);
    CHECK(!memcmp(variant->words, want.words, want.instruction_count * 2 * sizeof(want.words[0])));
    CHECK(variant->constant_count == want.constant_count);
}

/* A key's program carries the epilogue it is asked for: Render's by the operator, made once for
 * each, and a video's own. One the frame writer cannot draw (a second phase, no colour) and a key
 * the family has not are refused. */
static void checks_programs(void)
{
    static struct sgx535_fs_variant variant;
    static struct sgx535_render_ir ir;
    static struct poulsback_render own;
    const struct sgx535_render_key argb = {.op = SGX535_RENDER_OVER,
                                           .source_repeat = SGX535_RENDER_PAD};
    const struct sgx535_render_key nv12 = {.source = SGX535_RENDER_YUV_NV12,
                                           .source_repeat = SGX535_RENDER_PAD,
                                           .target_opaque = 1,
                                           .matrix = SGX535_RENDER_BT709};
    struct sgx535_render_key none = argb;
    struct sgx535_fs_epilogue_key over, add, copy;
    CHECK(blend(PictOpOver, FALSE, &over) && blend(PictOpAdd, FALSE, &add) &&
          blend(PictOpSrc, TRUE, &copy));
    struct render_program *composed = program(&own, PictOpOver, &argb);
    CHECK(composed);
    same_program(&composed->variant, &argb, &over);
    struct render_program *sum = program(&own, PictOpAdd, &argb);
    CHECK(sum && sum != composed);
    same_program(&sum->variant, &argb, &add);
    CHECK(program(&own, PictOpOver, &argb) == composed && program(&own, PictOpAdd, &argb) == sum);
    CHECK(poulsback_video_program(&nv12, &copy, &variant));
    same_program(&variant, &nv12, &copy);
    CHECK(sgx535_render_ir(&nv12, &ir) == SGX535_FS_OK);
    memset(&variant, 0, sizeof(variant));
    CHECK(poulsback_video_program_ir(&ir, &copy, &variant));
    same_program(&variant, &nv12, &copy);

    none.source = SGX535_RENDER_YUV_NV12 + 1;
    CHECK(!poulsback_video_program(&none, &over, &variant) && !program(&own, PictOpOver, &none));
    CHECK(own.programs == sum && sum->next == composed && !composed->next);
    struct sgx535_fs_epilogue_key refused = copy;
    refused.alpha_test = 1;
    CHECK(!poulsback_video_program(&argb, &refused, &variant) && variant.phase2);
    refused = copy;
    refused.colormask = 0;
    CHECK(!poulsback_video_program(&argb, &refused, &variant) && variant.no_color);
    free(composed);
    free(sum);
}

int main(void)
{
    static const int filters[] = {PictFilterNearest, PictFilterBilinear, PictFilterFast,
                                  PictFilterConvolution};
    static const uint32_t formats[] = {PICT_a8r8g8b8, PICT_x8r8g8b8};
    pb.render = &render;
    render.composite = exa_composite;
    for (unsigned f = 0; f < 4; f++)
        for (unsigned d = 0; d < 2; d++) {
            request(PictOpSrc, formats[d], filters[f], FALSE, SIZE, NULL, 1, 6); /* a copy */
            request(PictOpSrc, formats[d], filters[f], TRUE, 4, NULL, 1, 6);     /* a tile */
            /* inside its source, whose repeat the kernel reads at the edges */
            request(PictOpSrc, formats[d], filters[f], TRUE, SIZE, NULL, 0, 6);
            request(PictOpSrc, formats[d], filters[f], TRUE, 1, NULL, 0, 6); /* a fill */
            request(PictOpOver, formats[d], filters[f], FALSE, SIZE, NULL, 1, 6);
        }
    for (unsigned at = 0; at < 4; at++) {
        window_x = at & 1 ? 5 : 0;
        window_y = at & 2 ? 3 : 0;
        request(PictOpSrc, PICT_x8r8g8b8, PictFilterNearest, TRUE, 4, NULL, 1, 6);
        request(PictOpSrc, PICT_x8r8g8b8, PictFilterNearest, TRUE, SIZE, NULL, 1, 6);
        request(PictOpSrc, PICT_x8r8g8b8, PictFilterNearest, FALSE, SIZE, NULL, 1, 6);
    }
    window_x = window_y = 0;
    static RegionRec whole = {.extents = {0, 0, SIZE, SIZE}};
    source_clip = &whole;
    request(PictOpSrc, PICT_x8r8g8b8, PictFilterNearest, FALSE, SIZE, NULL, 1, 6);
    source_clip = NULL;
    /* a kernel whose sum is not one changes a fill's colour */
    kernel[3] = 1 << 13;
    request(PictOpSrc, PICT_x8r8g8b8, PictFilterConvolution, TRUE, 1, NULL, 0, 6);
    /* the mask's filter decides too, and alpha maps are opened */
    PicturePtr mask = &surface(&second, PICT_a8r8g8b8, SIZE, SIZE)->picture;
    request(PictOpOver, PICT_a8r8g8b8, PictFilterNearest, FALSE, SIZE, mask, 1, 6);
    mask->filter = PictFilterConvolution;
    mask->alphaMap = &surface(&alpha, PICT_a8r8g8b8, SIZE, SIZE)->picture;
    request(PictOpOver, PICT_a8r8g8b8, PictFilterNearest, FALSE, SIZE, mask, 1, 6);
    CHECK(!alpha.pixmap.devPrivate.ptr);
    checks_window_source();
    checks_filters();
    checks_operators();
    checks_shape();
    checks_programs();
    checks_stage();
    render.rect = render.rects;
    counting = pb.accel = pb.twod_turn = pb.twod_over = TRUE;
    checks_turned_copies();
    checks_overs();
    printf("PASS: DDX composite requests above EXA (%lu checks)\n", checks);
    return 0;
}
