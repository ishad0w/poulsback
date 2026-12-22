// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The geometry of the DDX's Xv adaptor (src/xorg/poulsback_video_layout.c): what
 * QueryImageAttributes answers per format, which pixmaps a frame is uploaded to, which
 * requests PutImage accepts, and the source corners of each clip box. The expected values are
 * written out from the conventional textured-adaptor layout (planar pitches rounded to four
 * bytes, chroma at half size, packed pitch of two bytes per pixel) and from the frozen oracle
 * of 2d-x11.xv-textured (nearest sampling at output pixel centres:
 * s = src_x + (x - drw_x + 0.5) * src_w / drw_w, luma texel floor(s), chroma texel floor(s / 2),
 * a packed pair's Y0 or Y1 by the parity of floor(s)); the sampler side is modelled from the
 * quad alone. CPU only. */
#include "poulsback_video_layout.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

struct attributes {
    enum poulsback_video_format format;
    unsigned in_width, in_height, width, height;
    int pitch[3], offset[3], size;
    unsigned from[3], count, depth, plane_width[3], plane_height[3];
    uint8_t source;
};

#define PLANAR SGX535_RENDER_YUV_PLANAR
/* The answers, derived by hand: Y pitch (w + 3) & ~3, chroma ((w / 2) + 3) & ~3, the second plane
 * in memory after the luma rows and the third after the second's rows (YV12 puts V second, I420
 * U), and a packed pitch of 2 w. */
static const struct attributes table[] = {
    /* 64 x 48: 64 * 48 = 3072 luma bytes, two 32 * 24 = 768 byte chroma planes. */
    {POULSBACK_VIDEO_YV12,
     64,
     48,
     64,
     48,
     {64, 32, 32},
     {0, 3072, 3840},
     4608,
     {0, 2, 1},
     3,
     8,
     {64, 32, 32},
     {48, 24, 24},
     PLANAR},
    {POULSBACK_VIDEO_I420,
     64,
     48,
     64,
     48,
     {64, 32, 32},
     {0, 3072, 3840},
     4608,
     {0, 1, 2},
     3,
     8,
     {64, 32, 32},
     {48, 24, 24},
     PLANAR},
    /* Odd sizes round up to even. */
    {POULSBACK_VIDEO_YV12,
     63,
     47,
     64,
     48,
     {64, 32, 32},
     {0, 3072, 3840},
     4608,
     {0, 2, 1},
     3,
     8,
     {64, 32, 32},
     {48, 24, 24},
     PLANAR},
    /* 6 x 4: Y pitch 9 & ~3 = 8 (32 bytes), chroma pitch 6 & ~3 = 4 and 2 rows (8 bytes each). */
    {POULSBACK_VIDEO_YV12,
     5,
     3,
     6,
     4,
     {8, 4, 4},
     {0, 32, 40},
     48,
     {0, 2, 1},
     3,
     8,
     {6, 3, 3},
     {4, 2, 2},
     PLANAR},
    {POULSBACK_VIDEO_I420,
     5,
     3,
     6,
     4,
     {8, 4, 4},
     {0, 32, 40},
     48,
     {0, 1, 2},
     3,
     8,
     {6, 3, 3},
     {4, 2, 2},
     PLANAR},
    /* 2 x 2: pitch 5 & ~3 = 4 for Y (8 bytes), chroma pitch 4 and one row. */
    {POULSBACK_VIDEO_I420,
     1,
     1,
     2,
     2,
     {4, 4, 4},
     {0, 8, 12},
     16,
     {0, 1, 2},
     3,
     8,
     {2, 1, 1},
     {2, 1, 1},
     PLANAR},
    /* The largest: 2049 x 2047 is capped to the encoding's 2048 x 2048. */
    {POULSBACK_VIDEO_YV12,
     2049,
     2047,
     2048,
     2048,
     {2048, 1024, 1024},
     {0, 4194304, 5242880},
     6291456,
     {0, 2, 1},
     3,
     8,
     {2048, 1024, 1024},
     {2048, 1024, 1024},
     PLANAR},
    {POULSBACK_VIDEO_YV12,
     65535,
     65535,
     2048,
     2048,
     {2048, 1024, 1024},
     {0, 4194304, 5242880},
     6291456,
     {0, 2, 1},
     3,
     8,
     {2048, 1024, 1024},
     {2048, 1024, 1024},
     PLANAR},
    /* Nothing to upload. */
    {POULSBACK_VIDEO_YV12,
     0,
     0,
     0,
     0,
     {0, 0, 0},
     {0, 0, 0},
     0,
     {0, 2, 1},
     3,
     8,
     {0, 0, 0},
     {0, 0, 0},
     PLANAR},
    /* NV12 (the overlay adaptor's fallback): Y rows of (w + 3) & ~3, then half as many chroma
     * rows of the same pitch, a U, V pair per two pixels; two 8-bit pixmaps, the chroma one of
     * the luma's width in bytes. 721 x 481 rounds to 722 x 482, rows of 724. */
    {POULSBACK_VIDEO_NV12,
     721,
     481,
     722,
     482,
     {724, 724, 0},
     {0, 348968, 0},
     523452,
     {0, 1, 0},
     2,
     8,
     {722, 722, 0},
     {482, 241, 0},
     SGX535_RENDER_YUV_NV12},
    {POULSBACK_VIDEO_NV12,
     5,
     3,
     6,
     4,
     {8, 8, 0},
     {0, 32, 0},
     48,
     {0, 1, 0},
     2,
     8,
     {6, 6, 0},
     {4, 2, 0},
     SGX535_RENDER_YUV_NV12},
    /* Packed: one texel of four bytes per pixel pair, pitch 2 w. */
    {POULSBACK_VIDEO_YUY2,
     64,
     48,
     64,
     48,
     {128, 0, 0},
     {0, 0, 0},
     6144,
     {0, 0, 0},
     1,
     32,
     {32, 0, 0},
     {48, 0, 0},
     SGX535_RENDER_YUV_YUY2},
    {POULSBACK_VIDEO_UYVY,
     63,
     47,
     64,
     48,
     {128, 0, 0},
     {0, 0, 0},
     6144,
     {0, 0, 0},
     1,
     32,
     {32, 0, 0},
     {48, 0, 0},
     SGX535_RENDER_YUV_UYVY},
    {POULSBACK_VIDEO_YUY2,
     3,
     1,
     4,
     2,
     {8, 0, 0},
     {0, 0, 0},
     16,
     {0, 0, 0},
     1,
     32,
     {2, 0, 0},
     {2, 0, 0},
     SGX535_RENDER_YUV_YUY2},
    {POULSBACK_VIDEO_UYVY,
     4000,
     4000,
     2048,
     2048,
     {4096, 0, 0},
     {0, 0, 0},
     8388608,
     {0, 0, 0},
     1,
     32,
     {1024, 0, 0},
     {2048, 0, 0},
     SGX535_RENDER_YUV_UYVY},
};

static void attributes(void)
{
    for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        const struct attributes *e = &table[i];
        struct poulsback_video_layout l;
        memset(&l, 0x55, sizeof(l));
        poulsback_video_layout(e->format, e->in_width, e->in_height, &l);
        CHECK(l.width == e->width && l.height == e->height);
        CHECK(l.size == e->size);
        CHECK(l.source == e->source);
        CHECK(l.planes.count == e->count && l.planes.depth == e->depth);
        for (unsigned k = 0; k < e->count; k++) {
            CHECK(l.pitch[k] == e->pitch[k] && l.offset[k] == e->offset[k]);
            CHECK(l.from[k] == e->from[k]);
            CHECK(l.planes.width[k] == e->plane_width[k] &&
                  l.planes.height[k] == e->plane_height[k]);
        }
        /* The answer is the rounded size's again: asking for it twice changes nothing. */
        struct poulsback_video_layout again;
        poulsback_video_layout(e->format, l.width, l.height, &again);
        CHECK(!memcmp(&l, &again, sizeof(l)));
    }
}

/* Whatever the size, the client's planes follow one another without overlap, each row fits its
 * pitch and the pixmaps hold exactly the rows the client sent. */
static void tiling(void)
{
    for (unsigned format = POULSBACK_VIDEO_YV12; format <= POULSBACK_VIDEO_UYVY; format++)
        for (unsigned w = 0; w <= 70; w++)
            for (unsigned h = 0; h <= 9; h++) {
                struct poulsback_video_layout l;
                poulsback_video_layout((enum poulsback_video_format)format, w, h, &l);
                const bool planar = format < POULSBACK_VIDEO_YUY2;
                CHECK(l.width == ((w + 1) & ~1u) && l.height == ((h + 1) & ~1u));
                CHECK(l.planes.count == (planar ? 3u : 1u));
                int end = 0;
                for (unsigned m = 0; m < l.planes.count; m++) {
                    /* The pixmap that takes memory plane m, and its rows in bytes. */
                    unsigned k = 0;
                    while (l.from[k] != m)
                        k++;
                    CHECK(k < l.planes.count);
                    CHECK(l.offset[m] == end);
                    CHECK(l.pitch[m] >= (int)(l.planes.width[k] * l.planes.depth / 8));
                    CHECK(planar ? l.pitch[m] % 4 == 0 : l.pitch[m] == (int)(2 * l.width));
                    end += l.pitch[m] * (int)l.planes.height[k];
                }
                CHECK(l.size == end);
                CHECK(l.planes.height[0] == l.height);
                CHECK(l.planes.width[0] == (planar ? l.width : l.width / 2));
                CHECK(!planar ||
                      (l.planes.width[1] == l.width / 2 && l.planes.height[1] == l.height / 2));
            }
}

static const struct poulsback_video_layout *layout64(void)
{
    static struct poulsback_video_layout l;
    poulsback_video_layout(POULSBACK_VIDEO_YV12, 64, 48, &l);
    return &l;
}

static void validity(void)
{
    const struct poulsback_video_layout *l = layout64();
    struct poulsback_video_put ok = {0, 0, 64, 48, 8, 6, 64, 48};
    CHECK(poulsback_video_put_valid(&ok, l));
    struct poulsback_video_put up = {8, 4, 48, 32, 6, 6, 96, 64}; /* a source window, 2x up */
    CHECK(poulsback_video_put_valid(&up, l));
    struct poulsback_video_put one = {63, 47, 1, 1, -5, -5, 1, 1}; /* one pixel, off screen */
    CHECK(poulsback_video_put_valid(&one, l));
    struct poulsback_video_put bad[] = {
        {-1, 0, 64, 48, 0, 0, 64, 48}, /* left of the image */
        {0, -1, 64, 48, 0, 0, 64, 48}, /* above it */
        {1, 0, 64, 48, 0, 0, 64, 48},  /* 65 columns */
        {0, 1, 64, 48, 0, 0, 64, 48},  /* 49 rows */
        {0, 0, 0, 48, 0, 0, 64, 48},   /* an empty source */
        {0, 0, 64, 0, 0, 0, 64, 48},   /* an empty source */
        {0, 0, 64, 48, 0, 0, 0, 48},   /* an empty destination */
        {0, 0, 64, 48, 0, 0, 64, 0},   /* an empty destination */
        {0, 0, -3, 48, 0, 0, 64, 48},  /* negative */
        {0, 0, 64, 48, 0, 0, 64, -48}, /* negative */
        {32767, 0, 32767, 48, 0, 0, 1, 1} /* sums past the image without wrapping */,
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!poulsback_video_put_valid(&bad[i], l));
    /* The empty image accepts nothing. */
    struct poulsback_video_layout empty;
    poulsback_video_layout(POULSBACK_VIDEO_YUY2, 0, 0, &empty);
    CHECK(!poulsback_video_put_valid(&ok, &empty));
    struct poulsback_video_put corner = {0, 0, 1, 1, 0, 0, 1, 1};
    CHECK(!poulsback_video_put_valid(&corner, &empty));
}

static double abs_(double v)
{
    return v < 0 ? -v : v;
}

static void near(float got, double want)
{
    CHECK(abs_((double)got - want) <= 1e-6 * (abs_(want) + 1));
}

struct box {
    int x1, y1, x2, y2;
    float tc[2][2];
};

static void quads(void)
{
    const struct poulsback_video_layout *l = layout64();
    struct poulsback_video_layout yuy2;
    struct poulsback_video_quad q;
    poulsback_video_layout(POULSBACK_VIDEO_YUY2, 64, 48, &yuy2);
    /* Three device-check shapes: 1:1 into a window at (8, 6), 2x up from a source window,
     * 2/3 down from one. The box is the whole destination, or a clip box inside it; the corners
     * are the source positions of its top left and bottom right. */
    const struct poulsback_video_put one = {0, 0, 64, 48, 8, 6, 64, 48};
    const struct poulsback_video_put up = {8, 4, 48, 32, 6, 6, 96, 64};
    const struct poulsback_video_put down = {12, 6, 72, 36, 6, 5, 48, 24};
    const struct {
        const struct poulsback_video_put *put;
        struct box box;
    } planar[] = {
        {&one, {8, 6, 72, 54, {{0, 0}, {64, 48}}}},
        {&one, {40, 20, 72, 54, {{32, 14}, {64, 48}}}},
        {&up, {6, 6, 102, 70, {{8, 4}, {56, 36}}}},
        {&up, {10, 8, 30, 16, {{10, 5}, {20, 9}}}},
        {&down, {6, 5, 54, 29, {{12, 6}, {84, 42}}}},
        {&down, {20, 11, 30, 17, {{33, 15}, {48, 24}}}},
    };
    for (unsigned i = 0; i < sizeof(planar) / sizeof(planar[0]); i++) {
        const struct box *b = &planar[i].box;
        poulsback_video_quad_of(planar[i].put, l, 0, 0, b->x1, b->y1, b->x2, b->y2, &q);
        CHECK(q.x == b->x1 && q.y == b->y1 && q.width == b->x2 - b->x1 &&
              q.height == b->y2 - b->y1);
        for (unsigned c = 0; c < 2; c++)
            for (unsigned a = 0; a < 2; a++)
                CHECK(q.tc[c][a] == b->tc[c][a]);
        /* A packed frame samples a texture of half the luma width: x in pair texels. */
        poulsback_video_quad_of(planar[i].put, &yuy2, 0, 0, b->x1, b->y1, b->x2, b->y2, &q);
        CHECK(q.x == b->x1 && q.width == b->x2 - b->x1);
        CHECK(q.tc[0][0] == b->tc[0][0] / 2 && q.tc[1][0] == b->tc[1][0] / 2);
        CHECK(q.tc[0][1] == b->tc[0][1] && q.tc[1][1] == b->tc[1][1]);
    }
    /* A redirected window's pixmap starts at its screen origin: the box moves, the source does not. */
    poulsback_video_quad_of(&one, l, 8, 6, 40, 20, 72, 54, &q);
    CHECK(q.x == 32 && q.y == 14 && q.width == 32 && q.height == 34);
    CHECK(q.tc[0][0] == 32 && q.tc[0][1] == 14 && q.tc[1][0] == 64 && q.tc[1][1] == 48);
    poulsback_video_quad_of(&one, l, -3, -2, 8, 6, 72, 54, &q);
    CHECK(q.x == 11 && q.y == 8);
    /* A ratio that is not exact, a window left of the screen's origin. */
    const struct poulsback_video_put odd = {3, 1, 5, 7, -20, -4, 7, 11};
    poulsback_video_quad_of(&odd, l, 0, 0, -17, 0, -14, 7, &q);
    near(q.tc[0][0], 3 + 3.0 * 5 / 7);
    near(q.tc[1][0], 3 + 6.0 * 5 / 7);
    near(q.tc[0][1], 1 + 4.0 * 7 / 11);
    near(q.tc[1][1], 1 + 11.0 * 7 / 11);
    /* The box a window of the maximum size would clip to. */
    const struct poulsback_video_put max = {0, 0, 2048, 2048, 0, 0, 32767, 32767};
    poulsback_video_quad_of(&max, l, 0, 0, 0, 0, 32767, 32767, &q);
    CHECK(q.tc[0][0] == 0 && q.tc[1][0] == 2048 && q.tc[1][1] == 2048);
}

/* The upload copies the data's plane from[k] row by row into the pixmap's memory (a different
 * pitch, the bytes after a row untouched): the V plane of YV12 into the second sampler and the U
 * plane of I420, not the data's second plane by position. */
static void upload(void)
{
    static const enum poulsback_video_format formats[] = {
        POULSBACK_VIDEO_YV12, POULSBACK_VIDEO_I420, POULSBACK_VIDEO_YUY2, POULSBACK_VIDEO_UYVY};
    static const unsigned sizes[][2] = {{64, 48}, {30, 22}, {7, 5}, {2048, 4}};
    for (unsigned f = 0; f < 4; f++)
        for (unsigned s = 0; s < 4; s++) {
            struct poulsback_video_layout l;
            poulsback_video_layout(formats[f], sizes[s][0], sizes[s][1], &l);
            unsigned char *data = malloc((size_t)l.size);
            CHECK(data);
            for (int i = 0; i < l.size; i++)
                data[i] = (unsigned char)(i * 7 + i / 251 + 3);
            for (unsigned k = 0; k < l.planes.count; k++) {
                const size_t row = (size_t)l.planes.width[k] * l.planes.depth / 8;
                const size_t pitch = row + 5;
                unsigned char *dst = malloc(pitch * l.planes.height[k]);
                CHECK(dst);
                memset(dst, 0xaa, pitch * l.planes.height[k]);
                poulsback_video_copy_plane(&l, k, data, dst, pitch);
                const unsigned m = l.from[k];
                for (unsigned y = 0; y < l.planes.height[k]; y++) {
                    CHECK(!memcmp(dst + y * pitch,
                                  data + l.offset[m] + (size_t)y * (size_t)l.pitch[m], row));
                    for (size_t x = row; x < pitch; x++)
                        CHECK(dst[y * pitch + x] == 0xaa);
                }
                free(dst);
            }
            free(data);
        }
    /* The orders themselves: YV12 stores V after Y, I420 U. */
    struct poulsback_video_layout yv12, i420;
    poulsback_video_layout(POULSBACK_VIDEO_YV12, 64, 48, &yv12);
    poulsback_video_layout(POULSBACK_VIDEO_I420, 64, 48, &i420);
    CHECK(yv12.from[0] == 0 && yv12.from[1] == 2 && yv12.from[2] == 1);
    CHECK(i420.from[0] == 0 && i420.from[1] == 1 && i420.from[2] == 2);
}

static double fl(double v)
{
    const long i = (long)v;
    return (double)(i > v ? i - 1 : i);
}

static uint64_t rng = UINT64_C(0x2545f4914f6cdd1d);
static int rnd(int lo, int hi)
{
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return lo + (int)((rng >> 33) % (uint64_t)(hi - lo + 1));
}

/* Models the sampler from the quad alone. The vertex stream divides a corner by the first plane's
 * size, the rasterizer interpolates at the centre of each pixel, and the program reads texel
 * floor(u * size) of a plane (a planar chroma plane has half the luma size); of a packed frame it
 * reads the pair floor(u * pairs) and takes Y1 when fract(u * pairs) >= 0.5. Each pixel must read
 * what the oracle says, except where the oracle admits either neighbour (within 1/64 of a texel
 * edge: skipped here out to 1/32 luma texel, the same bound for chroma and pairs). */
static unsigned long judged;
static void judge(const struct poulsback_video_put *put, const struct poulsback_video_layout *l,
                  int x1, int y1, int x2, int y2)
{
    struct poulsback_video_quad q;
    poulsback_video_quad_of(put, l, 0, 0, x1, y1, x2, y2, &q);
    const bool packed = l->planes.count == 1;
    const int lo[2] = {x1, y1}, hi[2] = {x2, y2};
    const int src0[2] = {put->src_x, put->src_y}, srcn[2] = {put->src_w, put->src_h};
    const int drw0[2] = {put->drw_x, put->drw_y}, drwn[2] = {put->drw_w, put->drw_h};
    for (int y = y1; y < y2; y++)
        for (int x = x1; x < x2; x++) {
            const int pos[2] = {x, y};
            for (int a = 0; a < 2; a++) {
                const double s = src0[a] + (pos[a] - drw0[a] + 0.5) * srcn[a] / drwn[a];
                if (abs_(s - fl(s + 0.5)) <= 1.0 / 32)
                    continue;
                const double t = (pos[a] + 0.5 - lo[a]) / (hi[a] - lo[a]);
                const unsigned *extent = a ? l->planes.height : l->planes.width;
                const double u =
                    (float)(q.tc[0][a] + t * (q.tc[1][a] - q.tc[0][a])) / (float)extent[0];
                if (packed && a == 0) {
                    const double v = u * extent[0];
                    CHECK(fl(v) == fl(s / 2));
                    CHECK((v - fl(v) >= 0.5) == ((long)fl(s) % 2 != 0));
                } else {
                    CHECK(fl(u * extent[0]) == fl(s));
                    if (!packed)
                        CHECK(fl(u * extent[1]) == fl(s / 2));
                }
                judged++;
            }
        }
}

static void sampling(void)
{
    /* The device-check shapes first: the whole destination and a clipped part of it. */
    const struct {
        unsigned width, height;
        struct poulsback_video_put put;
    } shapes[] = {
        {64, 48, {0, 0, 64, 48, 8, 6, 64, 48}},
        {64, 48, {8, 4, 48, 32, 6, 6, 96, 64}},
        {96, 48, {12, 6, 72, 36, 6, 5, 48, 24}},
    };
    for (unsigned format = POULSBACK_VIDEO_YV12; format <= POULSBACK_VIDEO_UYVY; format++)
        for (unsigned i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
            struct poulsback_video_layout l;
            const struct poulsback_video_put *p = &shapes[i].put;
            poulsback_video_layout((enum poulsback_video_format)format, shapes[i].width,
                                   shapes[i].height, &l);
            CHECK(poulsback_video_put_valid(p, &l));
            judge(p, &l, p->drw_x, p->drw_y, p->drw_x + p->drw_w, p->drw_y + p->drw_h);
            judge(p, &l, p->drw_x + p->drw_w / 3, p->drw_y + 1, p->drw_x + p->drw_w - 2,
                  p->drw_y + p->drw_h / 2);
        }
    /* Random images, source windows, scales (up and down) and clip boxes, some off screen. */
    for (unsigned n = 0; n < 1500; n++) {
        struct poulsback_video_layout l;
        poulsback_video_layout((enum poulsback_video_format)rnd(0, 3), (unsigned)rnd(1, 200),
                               (unsigned)rnd(1, 120), &l);
        struct poulsback_video_put p;
        p.src_x = rnd(0, (int)l.width - 1), p.src_y = rnd(0, (int)l.height - 1);
        p.src_w = rnd(1, (int)l.width - p.src_x), p.src_h = rnd(1, (int)l.height - p.src_y);
        p.drw_x = rnd(-60, 400), p.drw_y = rnd(-60, 300);
        p.drw_w = rnd(1, 160), p.drw_h = rnd(1, 120);
        CHECK(poulsback_video_put_valid(&p, &l));
        const int x1 = p.drw_x + rnd(0, p.drw_w - 1), y1 = p.drw_y + rnd(0, p.drw_h - 1);
        judge(&p, &l, x1, y1, x1 + rnd(1, p.drw_x + p.drw_w - x1),
              y1 + rnd(1, p.drw_y + p.drw_h - y1));
    }
}

int main(void)
{
    attributes();
    tiling();
    validity();
    quads();
    upload();
    sampling();
    CHECK(judged > 100000);
    printf("PASS: Xv layout (%lu checks, %lu coordinates judged)\n", checks, judged);
    return 0;
}
