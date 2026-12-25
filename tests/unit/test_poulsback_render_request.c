// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's Composite above EXA's (src/xorg/poulsback_render.c): a request whose source or mask has
 * a convolution filter is fb's, with every pixmap open to the CPU, whatever EXA would make of its
 * formats, repeat and size; one with a nearest, bilinear or fast filter stays EXA's. EXA's stand-in
 * takes the shortcuts of the server's exaComposite, which looks at no filter: a copy, a tile or a
 * fill with the source's texels, and no repeat where the rectangle lies inside the source. It tiles
 * a window its position off unless the driver refuses the copies, which a copy must not lose. It
 * would also copy a window's rectangle from outside its pixmap. The driver's own CheckComposite
 * takes for the 3D core a picture whose filter samples texel centres. */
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
    (void)op, (void)mx, (void)my;
    by_fb++;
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
    printf("PASS: DDX composite requests above EXA (%lu checks)\n", checks);
    return 0;
}
