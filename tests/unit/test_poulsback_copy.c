// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's CPU copies (src/xorg/poulsback_copy.c): every pixel of the rectangle arrives, as it was
 * or with its alpha byte set, in rows walked up or down, at each alignment of either side, below
 * and above the size that writes past the cache, and nothing beside it is written; within one
 * buffer as memmove orders it; a fill past the cache sets every pixel of its rectangle and nothing
 * beside it, and leaves one below that size to the caller; and which picture transforms only
 * reverse the rows. CPU only. */
#include "poulsback_copy.h"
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

#define STRIDE 544u /* pixels */
#define GUARD 0xdeadbeefu

static void copy(size_t width, size_t rows, unsigned dx, unsigned sx, bool up, bool opaque)
{
    const size_t total = (size_t)STRIDE * (rows + 2);
    uint32_t *src = aligned_alloc(64, total * 4), *dst = aligned_alloc(64, total * 4);
    CHECK(src && dst);
    for (size_t i = 0; i < total; i++) {
        src[i] = (uint32_t)i * 2654435761u;
        dst[i] = GUARD;
    }
    const ptrdiff_t pitch = STRIDE * 4;
    (opaque ? poulsback_copy_rows_opaque : poulsback_copy_rows)(dst + STRIDE + dx, pitch,
                                                                src + (up ? rows : 1) * STRIDE + sx,
                                                                up ? -pitch : pitch, width, rows);
    size_t wrong = 0;
    for (size_t y = 0; y < rows + 2; y++)
        for (size_t x = 0; x < STRIDE; x++) {
            const bool in = y >= 1 && y <= rows && x >= dx && x < dx + width;
            const size_t from = up ? rows + 1 - y : y;
            const uint32_t set = opaque ? 0xff000000u : 0;
            wrong += dst[y * STRIDE + x] != (in ? src[from * STRIDE + x - dx + sx] | set : GUARD);
        }
    CHECK(!wrong);
    free(src);
    free(dst);
}

static void copies(void)
{
    const size_t tall = POULSBACK_COPY_STREAM_MIN / (500 * 4) + 1;
    for (unsigned dx = 0; dx < 5; dx++)
        for (unsigned sx = 0; sx < 5; sx++)
            for (unsigned up = 0; up < 2; up++)
                for (unsigned opaque = 0; opaque < 2; opaque++) {
                    copy(500 + dx, tall, dx, sx, up, opaque);
                    copy(512 + sx, tall, dx, sx, up, opaque);
                    copy(1 + dx, 3, dx, sx, up, opaque);
                    copy(33, 7, dx, sx, up, opaque);
                }
    copy(1, POULSBACK_COPY_STREAM_MIN / 4, 3, 0, false, false); /* narrower than one store */
    copy(1, POULSBACK_COPY_STREAM_MIN / 4, 3, 0, false, true);
    copy(0, 4, 0, 0, false, false);
    copy(4, 0, 0, 0, false, true);
}

static void fill(size_t width, size_t rows, unsigned dx)
{
    const size_t total = (size_t)STRIDE * (rows + 2);
    uint32_t *dst = aligned_alloc(64, total * 4);
    CHECK(dst);
    for (size_t i = 0; i < total; i++)
        dst[i] = GUARD;
    const bool large = width * 4 * rows >= POULSBACK_COPY_STREAM_MIN;
    CHECK(poulsback_fill_rows(dst + STRIDE + dx, STRIDE * 4, width, rows, 0x80ff0102u) == large);
    size_t wrong = 0;
    for (size_t y = 0; y < rows + 2; y++)
        for (size_t x = 0; x < STRIDE; x++) {
            const bool in = large && y >= 1 && y <= rows && x >= dx && x < dx + width;
            wrong += dst[y * STRIDE + x] != (in ? 0x80ff0102u : GUARD);
        }
    CHECK(!wrong);
    free(dst);
}

static void fills(void)
{
    const size_t tall = POULSBACK_COPY_STREAM_MIN / (500 * 4) + 1;
    for (unsigned dx = 0; dx < 5; dx++) {
        fill(500 + dx, tall, dx);
        fill(17 + dx, POULSBACK_COPY_STREAM_MIN / 4 / 17 + 1, dx);
        fill(500, 3, dx); /* below the size: the caller's */
    }
    fill(1, POULSBACK_COPY_STREAM_MIN / 4, 3);
}

static void within(int sx, int sy, int dx, int dy, int width, int height)
{
    const int total = (int)STRIDE * 400;
    uint32_t *map = malloc((size_t)total * 4), *was = malloc((size_t)total * 4);
    CHECK(map && was);
    for (int i = 0; i < total; i++)
        map[i] = was[i] = (uint32_t)i * 2654435761u;
    poulsback_copy_within(map, STRIDE * 4, sx, sy, dx, dy, width, height);
    size_t wrong = 0;
    for (int y = 0; y < 400; y++)
        for (int x = 0; x < (int)STRIDE; x++) {
            const bool in = x >= dx && x < dx + width && y >= dy && y < dy + height;
            const int from = in ? (y - dy + sy) * (int)STRIDE + x - dx + sx : y * (int)STRIDE + x;
            wrong += map[y * (int)STRIDE + x] != was[from];
        }
    CHECK(!wrong);
    free(map);
    free(was);
}

static void moves(void)
{
    within(4, 0, 4, 9, 500, 380); /* a scroll down, up, right and left */
    within(4, 9, 4, 0, 500, 380);
    within(3, 5, 10, 5, 500, 380);
    within(10, 5, 3, 5, 500, 380);
    within(1, 1, 4, 3, 500, 380);
    within(0, 0, 256, 0, 256, 390); /* a tile doubled beside itself, below itself */
    within(0, 0, 0, 200, 544, 200);
}

/* A toolkit's y flip of a GL frame of 338 rows: row y reads row 337 - y. Nothing else does. */
static void flips(void)
{
    const int32_t one = 1 << 16;
    const int32_t flip[3][3] = {{one, 0, 0}, {0, -one, 338 * one}, {0, 0, one}};
    const int32_t below[3][3] = {{one, 0, 0}, {0, -one, -5 * one}, {0, 0, one}};
    int rows = 0;
    CHECK(poulsback_copy_flips(flip, &rows) && rows == 338);
    CHECK(poulsback_copy_flips(below, &rows) && rows == -5);
    for (unsigned i = 0; i < 9; i++) {
        int32_t other[3][3];
        memcpy(other, flip, sizeof(other));
        other[i / 3][i % 3] += i == 5 ? one / 2 : one; /* half a row, or another matrix */
        CHECK(!poulsback_copy_flips((const int32_t (*)[3])other, &rows));
    }
}

/* The turn: the source rectangle's corner gives every pixel of the turned one the pixel the matrix
 * does at the pixels' centres, and no other matrix is a turn. */
static void turns(void)
{
    enum { ONE = 1 << 16 };
    static const int32_t m[3][3] = {{-ONE, 0, 90 * ONE}, {0, -ONE, -7 * ONE}, {0, 0, ONE}},
                         same[3][3] = {{ONE, 0, 0}, {0, ONE, 0}, {0, 0, ONE}},
                         quarter[3][3] = {{0, ONE, 0}, {-ONE, 0, 9 * ONE}, {0, 0, ONE}};
    const int width = 5, height = 3, x0 = 11, y0 = -4;
    int left = x0, top = y0;
    CHECK(poulsback_copy_turn(m) && !poulsback_copy_turn(same) && !poulsback_copy_turn(quarter));
    for (unsigned i = 0; i < 9; i++) {
        int32_t other[3][3];
        memcpy(other, m, sizeof(other));
        other[i / 3][i % 3] += i % 3 == 2 && i < 8 ? ONE / 2 : ONE;
        CHECK(!poulsback_copy_turn((const int32_t (*)[3])other));
    }
    poulsback_copy_turned_from(m, width, height, &left, &top);
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) {
            /* Twice the centre, then back to the pixel that holds it. */
            const int sx = (2 * 90 - (2 * (x0 + x) + 1) - 1) / 2;
            const int sy = (2 * -7 - (2 * (y0 + y) + 1) - 1) / 2;
            CHECK(sx == left + width - 1 - x && sy == top + height - 1 - y);
        }
}

int main(void)
{
    copies();
    fills();
    moves();
    flips();
    turns();
    printf("PASS: DDX CPU copies (%lu checks)\n", checks);
    return 0;
}
