// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Render onto a target over the 3D core's size (src/xorg/poulsback_render_tile.c): the extent of a
 * batch's rectangles within the target (parts outside cut, empty ones skipped), its cut in tiles of
 * at most the 3D maximum each way, in rows, the last ones short, and each tile's parts of the
 * rectangles with their operands' origins and texel corners moved with them (exact for Render's
 * integer corners, in proportion for scaled ones), their extent, and every pixel of every
 * rectangle in exactly one tile's part. A job's band and its cut to columns. Expected values are
 * written out by hand. CPU only. */
#include "poulsback_render_tile.h"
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

/* A Render rectangle: source at SX,SY and mask at MX,MY drawn at DX,DY, W x H. */
static struct poulsback_render_rect rect(int sx, int sy, int mx, int my, int dx, int dy, int w,
                                         int h)
{
    struct poulsback_render_rect q = {
        .sx = sx, .sy = sy, .mx = mx, .my = my, .dx = dx, .dy = dy, .width = w, .height = h};
    const int origin[2][2] = {{sx, sy}, {mx, my}};
    for (unsigned t = 0; t < 2; t++)
        for (unsigned axis = 0; axis < 2; axis++) {
            q.tc[t][0][axis] = (float)origin[t][axis];
            q.tc[t][1][axis] = (float)(origin[t][axis] + (axis ? h : w));
        }
    return q;
}

static int same_box(struct poulsback_render_box b, int x1, int y1, int x2, int y2)
{
    return b.x1 == x1 && b.y1 == y1 && b.x2 == x2 && b.y2 == y2;
}

static void test_extent(void)
{
    struct poulsback_render_rect q[3] = {rect(0, 0, 0, 0, 1900, 100, 300, 40),
                                         rect(0, 0, 0, 0, -20, 1070, 50, 30),
                                         rect(0, 0, 0, 0, 3300, 0, 10, 10)};
    struct poulsback_render_box e;
    /* The third lies right of a 3200x1080 target; the second's parts left and below are cut. */
    CHECK(poulsback_render_extent(q, 3, 3200, 1080, &e) && same_box(e, 0, 100, 2200, 1080));
    CHECK(poulsback_render_extent(q, 1, 3200, 1080, &e) && same_box(e, 1900, 100, 2200, 140));
    CHECK(!poulsback_render_extent(q + 2, 1, 3200, 1080, &e));
    q[0].width = 0;
    CHECK(!poulsback_render_extent(q, 1, 3200, 1080, &e) &&
          !poulsback_render_extent(q, 0, 1, 1, &e));
}

static void test_tiles(void)
{
    const struct poulsback_render_box whole = {0, 0, 3200, 1080}, tall = {100, 50, 1100, 4145};
    struct poulsback_render_box t;
    /* 3200x1080: two tiles across, one down; the second 1152 wide. */
    CHECK(poulsback_render_tile(&whole, 2048, 0, &t) && same_box(t, 0, 0, 2048, 1080));
    CHECK(poulsback_render_tile(&whole, 2048, 1, &t) && same_box(t, 2048, 0, 3200, 1080));
    CHECK(!poulsback_render_tile(&whole, 2048, 2, &t));
    /* 1000x4095 from 100,50: one across, three down, in rows. */
    CHECK(poulsback_render_tile(&tall, 2048, 0, &t) && same_box(t, 100, 50, 1100, 2098));
    CHECK(poulsback_render_tile(&tall, 2048, 1, &t) && same_box(t, 100, 2098, 1100, 4145));
    CHECK(!poulsback_render_tile(&tall, 2048, 2, &t));
    /* 5x5 in tiles of 2: rows of three, the last short each way. */
    const struct poulsback_render_box small = {0, 0, 5, 5};
    CHECK(poulsback_render_tile(&small, 2, 4, &t) && same_box(t, 2, 2, 4, 4));
    CHECK(poulsback_render_tile(&small, 2, 8, &t) && same_box(t, 4, 4, 5, 5));
    CHECK(!poulsback_render_tile(&small, 2, 9, &t));
    const struct poulsback_render_box empty = {7, 7, 7, 9};
    CHECK(!poulsback_render_tile(&empty, 2048, 0, &t));
}

static void test_clip(void)
{
    /* A 3200x1080 fill across both tiles, and a glyph run inside the second. */
    const struct poulsback_render_rect q[2] = {rect(10, 20, 30, 40, 0, 0, 3200, 1080),
                                               rect(5, 6, 7, 8, 2100, 500, 64, 16)};
    const struct poulsback_render_box left = {0, 0, 2048, 1080}, right = {2048, 0, 3200, 1080};
    struct poulsback_render_rect out[2];
    struct poulsback_render_box touched;
    CHECK(poulsback_render_clip(q, 2, &left, out, &touched) == 1);
    CHECK(same_box(touched, 0, 0, 2048, 1080));
    CHECK(out[0].dx == 0 && out[0].dy == 0 && out[0].width == 2048 && out[0].height == 1080);
    CHECK(out[0].sx == 10 && out[0].sy == 20 && out[0].mx == 30 && out[0].my == 40);
    CHECK(out[0].tc[0][0][0] == 10 && out[0].tc[0][1][0] == 2058 && out[0].tc[0][1][1] == 1100);
    CHECK(out[0].tc[1][0][0] == 30 && out[0].tc[1][1][0] == 2078 && out[0].tc[1][1][1] == 1120);
    CHECK(poulsback_render_clip(q, 2, &right, out, &touched) == 2);
    CHECK(same_box(touched, 2048, 0, 3200, 1080));
    CHECK(out[0].dx == 2048 && out[0].width == 1152 && out[0].sx == 2058 && out[0].mx == 2078);
    CHECK(out[0].tc[0][0][0] == 2058 && out[0].tc[0][1][0] == 3210);
    CHECK(out[0].tc[0][0][1] == 20 && out[0].tc[0][1][1] == 1100);
    CHECK(!memcmp(&out[1], &q[1], sizeof(q[1])));
    /* The glyph run alone: its own extent. */
    CHECK(poulsback_render_clip(q + 1, 1, &right, out, &touched) == 1);
    CHECK(same_box(touched, 2100, 500, 2164, 516));
    /* Across a tile edge in y and x at once. */
    const struct poulsback_render_box tile = {2048, 2048, 4096, 4096};
    const struct poulsback_render_rect corner = rect(0, 0, 100, 200, 2000, 2040, 100, 20);
    CHECK(poulsback_render_clip(&corner, 1, &tile, out, &touched) == 1);
    CHECK(out[0].dx == 2048 && out[0].dy == 2048 && out[0].width == 52 && out[0].height == 12);
    CHECK(out[0].sx == 48 && out[0].sy == 8 && out[0].mx == 148 && out[0].my == 208);
    CHECK(out[0].tc[1][0][0] == 148 && out[0].tc[1][1][0] == 200 && out[0].tc[1][1][1] == 220);
    /* A scaled one (Xv's quads): texels in proportion, 2 per pixel across, 0.5 down. */
    struct poulsback_render_rect scaled = rect(0, 0, 0, 0, 2000, 0, 100, 40);
    scaled.tc[0][0][0] = 0, scaled.tc[0][1][0] = 200, scaled.tc[0][0][1] = 0,
    scaled.tc[0][1][1] = 20;
    const struct poulsback_render_box rows = {2048, 10, 4096, 30};
    CHECK(poulsback_render_clip(&scaled, 1, &rows, out, &touched) == 1);
    CHECK(out[0].tc[0][0][0] == 96 && out[0].tc[0][1][0] == 200);
    CHECK(out[0].tc[0][0][1] == 5 && out[0].tc[0][1][1] == 15);
    /* Outside the tile: nothing, and an empty extent. */
    CHECK(poulsback_render_clip(&corner, 1, &left, out, &touched) == 0);
    CHECK(touched.x1 >= touched.x2);
}

/* Every pixel of each rectangle is in exactly one tile's part, at the same source pixel. */
static void test_cover(void)
{
    enum { W = 37, H = 29, N = 3 };
    static unsigned char hits[N][H][W];
    const struct poulsback_render_rect q[N] = {rect(3, 4, 5, 6, -4, -3, 20, 12),
                                               rect(0, 0, 0, 0, 5, 5, 32, 24),
                                               rect(9, 9, 9, 9, 30, 20, 1, 1)};
    struct poulsback_render_box e, t;
    struct poulsback_render_rect out[N];
    memset(hits, 0, sizeof(hits));
    CHECK(poulsback_render_extent(q, N, W, H, &e) && same_box(e, 0, 0, 37, 29));
    for (uint32_t i = 0; poulsback_render_tile(&e, 8, i, &t); i++) {
        struct poulsback_render_box touched;
        const uint32_t n = poulsback_render_clip(q, N, &t, out, &touched);
        for (uint32_t k = 0; k < n; k++) {
            const struct poulsback_render_rect *p = &out[k];
            CHECK(p->dx >= t.x1 && p->dy >= t.y1 && p->dx + p->width <= t.x2 &&
                  p->dy + p->height <= t.y2);
            CHECK(p->dx >= touched.x1 && p->dy >= touched.y1 && p->dx + p->width <= touched.x2 &&
                  p->dy + p->height <= touched.y2);
            unsigned j = 0;
            while (j < N &&
                   !(p->sx - q[j].sx == p->dx - q[j].dx && p->sy - q[j].sy == p->dy - q[j].dy &&
                     p->mx - q[j].mx == p->dx - q[j].dx && p->dx >= q[j].dx &&
                     p->dx + p->width <= q[j].dx + q[j].width && p->dy >= q[j].dy &&
                     p->dy + p->height <= q[j].dy + q[j].height))
                j++;
            CHECK(j < N);
            for (int y = p->dy; y < p->dy + p->height; y++)
                for (int x = p->dx; x < p->dx + p->width; x++)
                    hits[j][y][x]++;
        }
    }
    for (unsigned j = 0; j < N; j++)
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                const int inside = x >= q[j].dx && x < q[j].dx + q[j].width && y >= q[j].dy &&
                                   y < q[j].dy + q[j].height;
                CHECK(hits[j][y][x] == inside);
            }
}

/* The staged path (poulsback_render_staged) on a model of the driver: a 2600x2200 target (over the
 * 3D core's 2048 both ways), a stage of at most 2048 each way that the GPU model draws into from
 * each part's job vertices and band (poulsback_render_vertices, poulsback_render_band_of: a quad
 * is rasterised back from its clip positions and samples the source at its texel corners), the 2D
 * copies, and fb drawing straight onto the target. Every composite is an Over of a premultiplied
 * ARGB source; the result must equal fb's composite of all rectangles onto the target, pixel for
 * pixel, whatever the GPU, the stage or a copy refuses; after a hold nothing more is drawn. */
enum { TW = 2600, TH = 2200, SW = 61, SH = 47, SMAX = POULSBACK_RENDER_STAGE_MAX, JOB = 3 };
static uint32_t *target, *reference, *stage, source[SH][SW];
static struct model {
    int stage_w, stage_h, grows, tile, stages;
    int refuse_stage_tile, refuse_in_tile, refuse_back_tile; /* tile number + 1, 0 none */
    int limit_tile, limit;                                   /* the GPU draws LIMIT parts there */
    int hold_tile; /* a hold after the tile's first part */
    bool held;
    unsigned long copies_after_hold, draws_after_hold, fb_after_hold;
} m;

/* Pixel X,Y of rows of PITCH pixels. */
static size_t at(int x, int y, int pitch)
{
    return (size_t)y * (size_t)pitch + (size_t)x;
}

static uint32_t over(uint32_t s, uint32_t d)
{
    const uint32_t a = s >> 24;
    uint32_t r = 0;
    for (unsigned c = 0; c < 32; c += 8) {
        const uint32_t sc = s >> c & 255u, dc = d >> c & 255u;
        r |= ((sc + (dc * (255u - a) + 127u) / 255u) & 255u) << c;
    }
    return r;
}

/* fb's composite of rectangle Q onto PIXELS (a target), clipped to it. */
static void fb_over(uint32_t *pixels, const struct poulsback_render_rect *q)
{
    for (int y = q->dy > 0 ? q->dy : 0; y < q->dy + q->height && y < TH; y++)
        for (int x = q->dx > 0 ? q->dx : 0; x < q->dx + q->width && x < TW; x++)
            pixels[at(x, y, TW)] =
                over(source[q->sy + y - q->dy][q->sx + x - q->dx], pixels[at(x, y, TW)]);
}

static bool model_stage(void *user, int width, int height)
{
    (void)user;
    CHECK(width > 0 && height > 0 && width <= SMAX && height <= SMAX);
    m.tile = m.stages++; /* one stage a tile */
    if (m.refuse_stage_tile == m.tile + 1)
        return false;
    if (width > m.stage_w || height > m.stage_h) {
        m.grows += m.stage_w != 0;
        m.stage_w = width > m.stage_w ? width : m.stage_w;
        m.stage_h = height > m.stage_h ? height : m.stage_h;
    }
    return true;
}

static bool model_copy(void *user, bool back, const struct poulsback_render_box *box)
{
    const int w = box->x2 - box->x1, h = box->y2 - box->y1;
    (void)user;
    m.copies_after_hold += m.held;
    CHECK(box->x1 >= 0 && box->y1 >= 0 && box->x2 <= TW && box->y2 <= TH && w > 0 && h > 0);
    CHECK(w <= m.stage_w && h <= m.stage_h);
    if (m.refuse_in_tile == m.tile + 1 && !back)
        return false;
    if (m.refuse_back_tile == m.tile + 1 && back)
        return false;
    for (int y = 0; y < h; y++)
        if (back)
            memcpy(&target[at(box->x1, box->y1 + y, TW)], &stage[at(0, y, SMAX)], (size_t)w * 4);
        else
            memcpy(&stage[at(0, y, SMAX)], &target[at(box->x1, box->y1 + y, TW)], (size_t)w * 4);
    if (back) /* What the stage holds afterwards is no later tile's business. */
        for (int y = 0; y < m.stage_h; y++)
            for (int x = 0; x < m.stage_w; x++)
                stage[at(x, y, SMAX)] = 0xdeadbeefu;
    return true;
}

/* The GPU model: jobs of up to JOB parts, each in its band of the stage, each quad rasterised from
 * its clip positions and texel corners. */
static uint32_t model_draw(void *user, struct poulsback_render_rect *parts, uint32_t n, int ox,
                           int oy)
{
    const float size[2][2] = {{SW, SH}, {0, 0}};
    uint32_t drawn = 0;
    (void)user;
    m.draws_after_hold += m.held;
    for (uint32_t first = 0; first < n; first += JOB) {
        const uint32_t count = n - first < JOB ? n - first : JOB;
        const struct poulsback_render_band band =
            poulsback_render_band_of(&parts[first], count, m.stage_w, m.stage_h, oy);
        int top = m.stage_h, bottom = 0;
        for (uint32_t i = first; i < first + count; i++) {
            top = parts[i].dy - oy < top ? parts[i].dy - oy : top;
            bottom = parts[i].dy - oy + parts[i].height > bottom
                         ? parts[i].dy - oy + parts[i].height
                         : bottom;
        }
        /* The job's rows only, in whole groups. */
        CHECK(band.x == 0 && band.width == (uint32_t)m.stage_w);
        CHECK(band.y >= 0 && band.y % POULSBACK_RENDER_BAND_ROWS == 0 && band.y <= top &&
              top - band.y < POULSBACK_RENDER_BAND_ROWS && band.y + (int)band.height >= bottom &&
              band.y + (int)band.height - bottom < POULSBACK_RENDER_BAND_ROWS &&
              band.y + (int)band.height <= m.stage_h);
        for (uint32_t i = first; i < first + count; i++) {
            if ((m.limit_tile == m.tile + 1 && drawn == (uint32_t)m.limit) ||
                (m.hold_tile == m.tile + 1 && drawn == 1)) {
                m.held = m.hold_tile == m.tile + 1;
                return drawn;
            }
            float out[6][8];
            poulsback_render_vertices(&parts[i], &band, ox, oy, size, out);
            const float fx0 = (out[0][0] + 1) / 2 * (float)m.stage_w,
                        fx1 = (out[2][0] + 1) / 2 * (float)m.stage_w;
            const float fy0 = (1 - out[0][1]) / 2 * (float)band.height + (float)band.y,
                        fy1 = (1 - out[2][1]) / 2 * (float)band.height + (float)band.y;
            const int x0 = (int)(fx0 + 0.5f), x1 = (int)(fx1 + 0.5f), y0 = (int)(fy0 + 0.5f),
                      y1 = (int)(fy1 + 0.5f);
            const int u0 = (int)(out[0][4] * SW + 0.5f), v0 = (int)(out[0][5] * SH + 0.5f);
            CHECK(x0 >= 0 && x1 <= m.stage_w && x0 < x1 && y0 >= band.y &&
                  y1 <= band.y + (int)band.height && y0 < y1);
            CHECK(x1 - x0 == parts[i].width && y1 - y0 == parts[i].height);
            CHECK((int)(out[2][4] * SW + 0.5f) == u0 + parts[i].width &&
                  (int)(out[2][5] * SH + 0.5f) == v0 + parts[i].height && out[1][6] == 0);
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++)
                    stage[at(x, y, SMAX)] =
                        over(source[v0 + y - y0][u0 + x - x0], stage[at(x, y, SMAX)]);
            drawn++;
        }
    }
    return drawn;
}

static void model_fallback(void *user, struct poulsback_render_rect *parts, uint32_t first,
                           uint32_t count)
{
    (void)user;
    m.fb_after_hold += m.held;
    for (uint32_t i = first; i < first + count; i++)
        fb_over(target, &parts[i]);
}

static bool model_held(void *user)
{
    (void)user;
    return m.held;
}

static const struct poulsback_render_stage_ops model_ops = {model_stage, model_copy, model_draw,
                                                            model_fallback, model_held};

/* Overlapping rectangles across both tile edges (x 2048, y 2048), partly outside the target, a
 * glyph-sized one, and one inside the last tile only. */
static const int RECTS[][6] = {
    {0, 0, 1900, 100, 300, 40}, {5, 3, 2030, 120, 40, 30},  {10, 10, -20, 2000, 50, 47},
    {2, 7, 2040, 2040, 20, 20}, {0, 0, 2500, 2150, 61, 47}, {30, 20, 1000, 500, 8, 12},
    {1, 1, 2047, 0, 2, 2200},   {0, 0, 2590, 2190, 61, 47}, {4, 4, 100, 2100, 2500, 30},
};
enum { NR = sizeof(RECTS) / sizeof(RECTS[0]) };
/* A glyph alone in the first tile, then larger parts in the next and the last: the stage grows. */
static const int GROWING[][6] = {
    {3, 3, 100, 100, 8, 12}, {0, 0, 2150, 50, 300, 20}, {0, 0, 2200, 2150, 390, 40}};

/* Each rectangle's source is a tile of the pattern: its columns wrap within SW, so a wide one reads
 * the source as fb does (the model's source is indexed within it). */
static void run_staged(const int (*rects)[6], unsigned nr, struct model setup, bool fb_draws,
                       bool held, int stages)
{
    struct poulsback_render_rect q[NR * 64], parts[NR * 64];
    uint32_t count = 0;
    struct poulsback_render_staged counts = {0, 0, 0};
    for (unsigned i = 0; i < nr; i++) {
        const int *const RECT = rects[i];
        /* Wide and tall rectangles are cut in source-sized pieces, as EXA's tiling would. */
        for (int y = 0; y < RECT[5]; y += SH - RECT[1])
            for (int x = 0; x < RECT[4]; x += SW - RECT[0]) {
                const int w = RECT[4] - x < SW - RECT[0] ? RECT[4] - x : SW - RECT[0];
                const int h = RECT[5] - y < SH - RECT[1] ? RECT[5] - y : SH - RECT[1];
                CHECK(count < NR * 64);
                q[count++] = rect(RECT[0], RECT[1], 0, 0, RECT[2] + x, RECT[3] + y, w, h);
            }
    }
    for (size_t i = 0; i < (size_t)TW * TH; i++)
        target[i] = reference[i] = (uint32_t)(i * 2654435761u) | 0xff000000u;
    for (uint32_t i = 0; i < count; i++)
        fb_over(reference, &q[i]);
    m = setup;
    poulsback_render_staged(&model_ops, NULL, q, count, parts, TW, TH, &counts);
    CHECK(!memcmp(target, reference, (size_t)TW * TH * 4) == !held);
    CHECK((counts.fb != 0) == fb_draws && m.held == held && !m.copies_after_hold &&
          !m.draws_after_hold && !m.fb_after_hold);
    CHECK(m.stages == stages && m.stage_w <= SMAX && m.stage_h <= SMAX);
    CHECK(counts.tiles + (unsigned long)(setup.refuse_stage_tile || setup.refuse_in_tile) ==
          (unsigned long)stages);
}

static void test_staged(void)
{
    target = malloc((size_t)TW * TH * 4);
    reference = malloc((size_t)TW * TH * 4);
    stage = malloc((size_t)SMAX * SMAX * 4);
    CHECK(target && reference && stage);
    for (int y = 0; y < SH; y++)
        for (int x = 0; x < SW; x++) {
            const uint32_t a = (uint32_t)(x * 37 + y * 11) % 256u;
            source[y][x] = a << 24 | ((uint32_t)(x * 5) % (a + 1)) << 16 |
                           ((uint32_t)(y * 3) % (a + 1)) << 8 | ((uint32_t)(x ^ y) % (a + 1));
        }
    /* The rectangles' extent is the whole target: four tiles. */
    run_staged(RECTS, NR, (struct model){0}, false, false, 4);
    CHECK(m.stage_w == SMAX && m.stage_h == SMAX && !m.grows);
    /* The GPU draws one part of the second tile; fb the rest after the copy back. */
    run_staged(RECTS, NR, (struct model){.limit_tile = 2, .limit = 1}, true, false, 4);
    run_staged(RECTS, NR, (struct model){.refuse_stage_tile = 1}, true, false, 4);
    run_staged(RECTS, NR, (struct model){.refuse_in_tile = 3}, true, false, 4);
    run_staged(RECTS, NR, (struct model){.refuse_back_tile = 2}, true, false, 4);
    /* A hold after the second tile's first part: no copy back, no fb, no later tile. */
    run_staged(RECTS, NR, (struct model){.hold_tile = 2}, false, true, 2);
    /* 8x12, then 300x20, then 390x40 (the empty third tile skipped). */
    run_staged(GROWING, 3, (struct model){0}, false, false, 3);
    CHECK(m.grows == 2 && m.stage_w == 390 && m.stage_h == 40);
    free(target);
    free(reference);
    free(stage);
}

/* Q's box from its clip positions in BAND, in the target's pixels, exactly. */
static struct poulsback_render_box drawn_box(const struct poulsback_render_rect *q,
                                             const struct poulsback_render_band *band)
{
    static const float size[2][2] = {{64, 64}, {0, 0}};
    float out[6][8];
    int at[4];
    poulsback_render_vertices(q, band, 0, 0, size, out);
    const float edge[4] = {(out[0][0] + 1) / 2 * (float)band->width + (float)band->x,
                           (1 - out[0][1]) / 2 * (float)band->height + (float)band->y,
                           (out[2][0] + 1) / 2 * (float)band->width + (float)band->x,
                           (1 - out[2][1]) / 2 * (float)band->height + (float)band->y};
    for (unsigned i = 0; i < 4; i++) {
        at[i] = (int)(edge[i] + (edge[i] < 0 ? -0.5f : 0.5f));
        /* a sixteenth of a pixel is the raster's step */
        CHECK(edge[i] - (float)at[i] < 1.0f / 32 && (float)at[i] - edge[i] < 1.0f / 32);
    }
    return (struct poulsback_render_box){at[0], at[1], at[2], at[3]};
}

/* A 1366x768 target, no whole group wide: the columns are the groups that the rectangles touch, the
 * last one short, and every rectangle keeps its pixels in the narrower frame. */
static void test_columns(void)
{
    static const struct {
        int rect[2][4], x, y;
        uint32_t width, height;
    } cases[] = {
        {{{100, 90, 300, 300}, {0}}, 96, 64, 320, 352},
        {{{96, 64, 32, 32}, {0}}, 96, 64, 32, 32},
        {{{95, 63, 34, 34}, {0}}, 64, 32, 96, 96},
        {{{0, 0, 1366, 768}, {0}}, 0, 0, 1366, 768},
        {{{1360, 760, 6, 8}, {0}}, 1344, 736, 22, 32},
        {{{1344, 767, 22, 1}, {0}}, 1344, 736, 22, 32},
        {{{1365, 0, 1, 1}, {0}}, 1344, 0, 22, 32},
        {{{1330, 0, 36, 1}, {0}}, 1312, 0, 54, 32},
        {{{700, 10, 5, 5}, {30, 400, 10, 10}}, 0, 0, 736, 416},
        /* outside on one side each, and one with no pixel inside: the whole target */
        {{{-10, -10, 50, 50}, {1300, 700, 100, 100}}, 0, 0, 1366, 768},
        {{{-10, 5, 60, 10}, {0}}, 0, 0, 64, 32},
        {{{1366, 768, 5, 5}, {0}}, 0, 0, 1366, 768},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const int (*r)[4] = cases[i].rect;
        const uint32_t count = r[1][2] ? 2 : 1;
        const struct poulsback_render_rect q[2] = {
            rect(0, 0, 0, 0, r[0][0], r[0][1], r[0][2], r[0][3]),
            rect(0, 0, 0, 0, r[1][0], r[1][1], r[1][2], r[1][3])};
        struct poulsback_render_band band = poulsback_render_band_of(q, count, 1366, 768, 0);
        CHECK(!band.x && band.width == 1366 && band.y == cases[i].y &&
              band.height == cases[i].height);
        poulsback_render_band_columns(q, count, &band);
        CHECK(band.x == cases[i].x && band.width == cases[i].width && band.y == cases[i].y &&
              band.height == cases[i].height);
        for (uint32_t k = 0; k < count; k++)
            CHECK(same_box(drawn_box(&q[k], &band), q[k].dx, q[k].dy, q[k].dx + q[k].width,
                           q[k].dy + q[k].height));
    }
    /* every place and width in a row of the target */
    for (int x = 0; x < 1366; x += 7)
        for (int w = 1; x + w <= 1366; w += 37) {
            const struct poulsback_render_rect q = rect(0, 0, 0, 0, x, 5, w, 3);
            struct poulsback_render_band band = poulsback_render_band_of(&q, 1, 1366, 768, 0);
            poulsback_render_band_columns(&q, 1, &band);
            const int end = band.x + (int)band.width;
            CHECK(band.x % 32 == 0 && band.x <= x && x - band.x < 32 && end >= x + w &&
                  end - x - w < 32 && (end % 32 == 0 || end == 1366));
            CHECK(same_box(drawn_box(&q, &band), x, 5, x + w, 8));
        }
}

int main(void)
{
    test_extent();
    test_tiles();
    test_clip();
    test_cover();
    test_staged();
    test_columns();
    printf("render-tile: %lu checks, 0 failures\n", checks);
    return 0;
}
