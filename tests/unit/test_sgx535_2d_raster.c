// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Source-derived literals plus independent CPU pixel oracle; no GPU access. */
#include "sgx535_2d_encoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks, pixels, operations;
#define CHECK(e)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(e)) {                                                                                \
            fprintf(stderr, "FAIL line%d: %s\n", __LINE__, #e);                                    \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

enum { GUARD = 32, BYTES = 4096, WORDS = 16 };
static const struct sgx535_2d_raster_surface base = {
    1, 0x1000, BYTES, 24, 24, 128, SGX535_2D_RASTER_ARGB8888};
static uint32_t random_state = UINT32_C(0x5010d00d);
static uint32_t random_word(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static uint32_t read_pixel(const unsigned char *p, unsigned bpp)
{
    uint32_t v = p[0] | ((uint32_t)p[1] << 8);
    if (bpp == 4)
        v |= ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return v;
}
static void write_pixel(unsigned char *p, unsigned bpp, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    if (bpp == 4) {
        p[2] = (unsigned char)(v >> 16);
        p[3] = (unsigned char)(v >> 24);
    }
}
static uint32_t logic(unsigned op, uint32_t s, uint32_t d)
{
    switch (op) {
    case 0:
        return 0;
    case 1:
        return s & d;
    case 2:
        return s & ~d;
    case 3:
        return s;
    case 4:
        return ~s & d;
    case 5:
        return d;
    case 6:
        return s ^ d;
    case 7:
        return s | d;
    case 8:
        return ~(s | d);
    case 9:
        return ~(s ^ d);
    case 10:
        return ~d;
    case 11:
        return s | ~d;
    case 12:
        return ~s;
    case 13:
        return ~s | d;
    case 14:
        return ~(s & d);
    case 15:
        return UINT32_MAX;
    default:
        abort();
    }
}

static int contains(const struct sgx535_2d_raster_rect *r, int64_t x, int64_t y)
{
    return x >= r->x && y >= r->y && x < (int64_t)r->x + r->width && y < (int64_t)r->y + r->height;
}

/* Decode the emitted truth table per bit, independently of production tables.
 */
static uint32_t truth_table(uint32_t code, uint32_t s, uint32_t d, int fill)
{
    uint32_t v = 0;
    unsigned bit;
    for (bit = 0; bit < 32; ++bit) {
        unsigned sb = (s >> bit) & 1u, db = (d >> bit) & 1u;
        unsigned index = fill ? (sb * 4u + db) : (sb * 2u + db);
        v |= ((code >> index) & 1u) << bit;
    }
    return v;
}

/* Software interpreter of this bounded stream. Does not emulate SGX timing. */
static void interpret(const uint32_t *w, size_t n, unsigned char *src, unsigned char *dst,
                      unsigned bpp)
{
    unsigned dx, dy, sx = 0, sy = 0, width, height, ix, iy;
    unsigned source_stride = 0, destination_stride = w[1] & 0x7fffu;
    unsigned code, order = 0;
    uint32_t color = 0;
    CHECK(w[0] == 0x70000000 && w[n - 1] == 0xf0000000);
    if (n == 8) {
        code = w[3] & 0xffu;
        CHECK(((w[3] >> 8) & 0xffu) == code);
        dx = (w[5] >> 12) & 4095u;
        dy = w[5] & 4095u;
        width = w[6] >> 12;
        height = w[6] & 4095u;
        color = bpp == 2 ? ((w[4] >> 19) & 31u) * 2048u + ((w[4] >> 10) & 63u) * 32u +
                               ((w[4] >> 3) & 31u)
                         : w[4];
    } else {
        CHECK(n == 11 && w[7] == UINT32_MAX);
        code = w[6] & 0xffu;
        CHECK(((w[6] >> 8) & 0xffu) == code);
        order = (w[6] >> 23) & 3u;
        source_stride = w[3] & 0x7fffu;
        sx = (w[5] >> 12) & 4095u;
        sy = w[5] & 4095u;
        dx = (w[8] >> 12) & 4095u;
        dy = w[8] & 4095u;
        width = w[9] >> 12;
        height = w[9] & 4095u;
    }
    for (iy = 0; iy < height; ++iy) {
        for (ix = 0; ix < width; ++ix) {
            unsigned x = (order == 1 || order == 2) ? dx - ix : dx + ix;
            unsigned y = (order == 1 || order == 3) ? dy - iy : dy + iy;
            unsigned char *dp = dst + y * destination_stride + x * bpp;
            uint32_t s = color, d;
            CHECK(y * destination_stride + x * bpp + bpp <= BYTES);
            if (n == 11) {
                unsigned xx = (order == 1 || order == 2) ? sx - ix : sx + ix;
                unsigned yy = (order == 1 || order == 3) ? sy - iy : sy + iy;
                CHECK(yy * source_stride + xx * bpp + bpp <= BYTES);
                s = read_pixel(src + yy * source_stride + xx * bpp, bpp);
            }
            d = read_pixel(dp, bpp);
            write_pixel(dp, bpp, truth_table(code, s, d, n == 8));
        }
    }
}

/* Iterate every destination pixel from the untouched source/destination image.
 */
static void oracle(const struct sgx535_2d_raster_surface *s, const struct sgx535_2d_raster_rect *sr,
                   const struct sgx535_2d_raster_rect *dr, const struct sgx535_2d_raster_rect *clip,
                   const unsigned char *original_source, const unsigned char *original_destination,
                   unsigned char *expected, unsigned op, uint32_t color)
{
    unsigned bpp = s->format == SGX535_2D_RASTER_RGB565 ? 2u : 4u;
    uint32_t mask = s->format == SGX535_2D_RASTER_RGB565 ? 0xffffu : UINT32_MAX;
    unsigned x, y;
    memcpy(expected, original_destination, BYTES);
    for (y = 0; y < s->height; ++y) {
        for (x = 0; x < s->width; ++x) {
            int64_t sx, sy;
            unsigned offset = y * s->stride_bytes + x * bpp;
            uint32_t source = color;
            if (!contains(dr, x, y) || (clip != NULL && !contains(clip, x, y)))
                continue;
            if (sr != NULL) {
                sx = (int64_t)sr->x + (int64_t)x - dr->x;
                sy = (int64_t)sr->y + (int64_t)y - dr->y;
                if (sx < 0 || sy < 0 || sx >= s->width || sy >= s->height)
                    continue;
                source = read_pixel(
                    original_source + (size_t)sy * s->stride_bytes + (size_t)sx * bpp, bpp);
            }
            write_pixel(expected + offset, bpp,
                        logic(op, source, read_pixel(original_destination + offset, bpp)) & mask);
            ++pixels;
        }
    }
}

static void words_equal(const uint32_t *got, const uint32_t *literal, size_t n)
{
    size_t i;
    for (i = 0; i < n; ++i)
        CHECK(got[i] == literal[i]);
}

static void literal_vectors(void)
{
    struct sgx535_2d_raster_surface s = {1, 0x1000, 8192, 64, 32, 256, SGX535_2D_RASTER_ARGB8888};
    struct sgx535_2d_raster_rect dr = {3, 5, 17, 9}, sr;
    uint32_t w[WORDS];
    size_t n = 0;
    unsigned i;
    static const uint32_t fill[] = {0x70000000, 0xa0060100, 0x1000,  0x8000f0f0,
                                    0xff336699, 0x3005,     0x11009, 0xf0000000};
    static const uint32_t copies[4][11] = {
        {0x70000000, 0xa0060100, 0x1000, 0x90060100, 0x1000, 0x30004006, 0x8000cccc, 0xffffffff,
         0x2003, 0x7005, 0xf0000000},
        {0x70000000, 0xa0060100, 0x1000, 0x90060100, 0x1000, 0x30008006, 0x8100cccc, 0xffffffff,
         0xa003, 0x7005, 0xf0000000},
        {0x70000000, 0xa0060100, 0x1000, 0x90060100, 0x1000, 0x30004007, 0x8180cccc, 0xffffffff,
         0x200a, 0x7005, 0xf0000000},
        {0x70000000, 0xa0060100, 0x1000, 0x90060100, 0x1000, 0x30008007, 0x8080cccc, 0xffffffff,
         0xa00a, 0x7005, 0xf0000000}};
    CHECK(sgx535_2d_raster_fill(&s, &dr, NULL, 0xff336699, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
              SGX535_2D_RASTER_OK &&
          n == 8);
    words_equal(w, fill, 8);
    for (i = 0; i < 4; ++i) {
        sr = (struct sgx535_2d_raster_rect){i & 1u ? 2 : 4, i & 2u ? 3 : 6, 7, 5};
        dr = (struct sgx535_2d_raster_rect){i & 1u ? 4 : 2, i & 2u ? 6 : 3, 7, 5};
        CHECK(sgx535_2d_raster_copy(&s, &sr, &s, &dr, NULL, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
                  SGX535_2D_RASTER_OK &&
              n == 11);
        words_equal(w, copies[i], 11);
    }
    dr = (struct sgx535_2d_raster_rect){0, 0, 1, 1};
    s.format = SGX535_2D_RASTER_RGB565;
    CHECK(sgx535_2d_raster_fill(&s, &dr, NULL, 0xa55a, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
          SGX535_2D_RASTER_OK);
    CHECK(w[1] == 0xa0050100 && w[4] == 0xffa0a8d0);
    s.format = SGX535_2D_RASTER_XRGB8888;
    CHECK(sgx535_2d_raster_fill(&s, &dr, NULL, 0x12336699, SGX535_2D_RASTER_XOR, w, WORDS, &n) ==
          SGX535_2D_RASTER_OK);
    CHECK(w[1] == 0xa0058100 && w[3] == 0x80005a5a && w[4] == 0xff336699);
}

static void memory_cases(void)
{
    unsigned char a[BYTES + GUARD * 2], b[BYTES + GUARD * 2], oa[BYTES], ob[BYTES], expected[BYTES];
    unsigned char ga[GUARD * 2], gb[GUARD * 2];
    struct sgx535_2d_raster_surface s = base, d;
    struct sgx535_2d_raster_rect sr, dr, clip;
    uint32_t w[WORDS], before[WORDS];
    unsigned format, op, iteration, index, self, is_copy;
    size_t n;
    for (format = 1; format <= 3; ++format) {
        s.format = (enum sgx535_2d_raster_format)format;
        for (op = 0; op < 16; ++op) {
            for (iteration = 0; iteration < 180; ++iteration) {
                unsigned bpp = format == 3 ? 2u : 4u;
                uint32_t color = random_word();
                if (format == 3)
                    color &= 0xffffu;
                for (index = 0; index < sizeof(a); ++index) {
                    a[index] = (unsigned char)random_word();
                    b[index] = (unsigned char)random_word();
                }
                memcpy(oa, a + GUARD, BYTES);
                memcpy(ob, b + GUARD, BYTES);
                memcpy(ga, a, GUARD);
                memcpy(ga + GUARD, a + GUARD + BYTES, GUARD);
                memcpy(gb, b, GUARD);
                memcpy(gb + GUARD, b + GUARD + BYTES, GUARD);
                self = iteration < 8 || iteration % 3u == 0;
                is_copy = iteration < 8 || iteration % 2u == 0;
                d = s;
                if (!self) {
                    d.storage_id = 2;
                    d.offset_bytes = 0x8000;
                }
                sr = (struct sgx535_2d_raster_rect){(int32_t)(random_word() % 45u) - 10,
                                                    (int32_t)(random_word() % 45u) - 10,
                                                    random_word() % 30u, random_word() % 30u};
                dr = (struct sgx535_2d_raster_rect){(int32_t)(random_word() % 45u) - 10,
                                                    (int32_t)(random_word() % 45u) - 10, sr.width,
                                                    sr.height};
                clip = (struct sgx535_2d_raster_rect){(int32_t)(random_word() % 35u) - 5,
                                                      (int32_t)(random_word() % 35u) - 5,
                                                      random_word() % 30u, random_word() % 30u};
                if (iteration < 8) {
                    sr = (struct sgx535_2d_raster_rect){iteration & 1u ? 2 : 4,
                                                        iteration & 2u ? 3 : 6, 7, 5};
                    dr = (struct sgx535_2d_raster_rect){iteration & 1u ? 4 : 2,
                                                        iteration & 2u ? 6 : 3, 7, 5};
                    clip = (struct sgx535_2d_raster_rect){0, 0, 24, 24};
                    if (iteration == 4 || iteration == 5)
                        dr.y = sr.y;
                    if (iteration == 6 || iteration == 7)
                        dr.x = sr.x;
                }
                for (index = 0; index < WORDS; ++index)
                    w[index] = 0xdeadbeef;
                memcpy(before, w, sizeof(w));
                n = 123;
                if (is_copy) {
                    enum sgx535_2d_raster_status status = sgx535_2d_raster_copy(
                        &s, &sr, &d, &dr, &clip, (enum sgx535_2d_raster_rop)op, w, WORDS, &n);
                    CHECK(status == SGX535_2D_RASTER_OK);
                    oracle(&s, &sr, &dr, &clip, oa, self ? oa : ob, expected, op, 0);
                    if (n != 0)
                        interpret(w, n, a + GUARD, self ? a + GUARD : b + GUARD, bpp);
                } else {
                    CHECK(sgx535_2d_raster_fill(&d, &dr, &clip, color,
                                                (enum sgx535_2d_raster_rop)op, w, WORDS,
                                                &n) == SGX535_2D_RASTER_OK);
                    oracle(&s, NULL, &dr, &clip, oa, self ? oa : ob, expected, op, color);
                    if (n != 0)
                        interpret(w, n, a + GUARD, self ? a + GUARD : b + GUARD, bpp);
                }
                /* The clip query is the command's size word (before FLUSH), and nothing exactly
                 * when it has no words. */
                struct sgx535_2d_raster_rect drawn;
                CHECK(sgx535_2d_raster_clipped(is_copy ? &s : NULL, &sr, 0, &d, &dr, &clip,
                                               &drawn) == (n != 0));
                CHECK(!n || w[n - 2] == (drawn.width << 12 | drawn.height));
                for (index = 0; index < BYTES; ++index) {
                    unsigned char actual = (self ? a : b)[GUARD + index];
                    /* XRGB top bytes of touched pixels are unspecified. */
                    if (format == 2 && index % 128u < s.width * 4u && index % 4u == 3u) {
                        unsigned x = (index % 128u) / 4u, y = index / 128u;
                        int touched = contains(&dr, x, y) && contains(&clip, x, y) && y < s.height;
                        if (is_copy) {
                            int64_t xx = (int64_t)sr.x + x - dr.x, yy = (int64_t)sr.y + y - dr.y;
                            touched =
                                touched && xx >= 0 && yy >= 0 && xx < s.width && yy < s.height;
                        }
                        if (touched)
                            continue;
                    }
                    CHECK(actual == expected[index]);
                }
                for (index = 0; index < GUARD; ++index) {
                    CHECK(a[index] == ga[index] && a[GUARD + BYTES + index] == ga[GUARD + index]);
                    CHECK(b[index] == gb[index] && b[GUARD + BYTES + index] == gb[GUARD + index]);
                }
                if (!self)
                    CHECK(memcmp(a + GUARD, oa, BYTES) == 0);
                /* Interpreter bounds every write; untouched command suffix is a canary.
                 */
                for (index = (unsigned)n; index < WORDS; ++index)
                    CHECK(w[index] == before[index]);
                ++operations;
            }
        }
    }
}

static uint32_t blend(uint32_t s, uint32_t d)
{
    uint32_t v = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        uint32_t c = (s >> shift & 255u) + ((255u - (s >> 24)) * (d >> shift & 255u) + 127u) / 255u;
        v |= (c > 255u ? 255u : c) << shift;
    }
    return v;
}

/* Turned copies and Over between two objects: the words' fields read back into pixels against an
 * oracle that visits every destination pixel. */
static void turns_and_over(void)
{
    static uint32_t src[24 * 32], dst[24 * 32], want[24 * 32];
    static unsigned char seen[2];
    const struct sgx535_2d_raster_surface s = base;
    struct sgx535_2d_raster_surface d = base;
    uint32_t w[WORDS];
    d.storage_id = 2;
    d.offset_bytes = 0x8000;
    for (unsigned iteration = 0; iteration < 20000; ++iteration) {
        const unsigned over = iteration & 1u;
        const int32_t near = iteration < 64 ? 0 : 10;
        const uint32_t extent = iteration < 64 ? 12 : 30;
        struct sgx535_2d_raster_rect sr = {(int32_t)(random_word() % (extent + 10)) - near,
                                           (int32_t)(random_word() % (extent + 10)) - near,
                                           random_word() % extent, random_word() % extent};
        struct sgx535_2d_raster_rect dr = {(int32_t)(random_word() % 45u) - 10,
                                           (int32_t)(random_word() % 45u) - 10, sr.width,
                                           sr.height};
        struct sgx535_2d_raster_rect clip = {(int32_t)(random_word() % 35u) - 5,
                                             (int32_t)(random_word() % 35u) - 5,
                                             random_word() % 30u, random_word() % 30u};
        const struct sgx535_2d_raster_rect *c = iteration & 8u ? &clip : NULL;
        struct sgx535_2d_raster_rect drawn;
        size_t n = 99;
        d.format = iteration & 16u ? SGX535_2D_RASTER_ARGB8888 : SGX535_2D_RASTER_XRGB8888;
        if (!over)
            d.format = s.format;
        for (unsigned i = 0; i < 24u * 32u; ++i) {
            src[i] = random_word();
            want[i] = dst[i] = random_word();
        }
        for (int32_t y = 0; y < 24; ++y)
            for (int32_t x = 0; x < 24; ++x) {
                int64_t sx = (int64_t)x - dr.x, sy = (int64_t)y - dr.y;
                if (!contains(&dr, x, y) || (c && !contains(c, x, y)))
                    continue;
                if (!over) {
                    sx = (int64_t)sr.width - 1 - sx;
                    sy = (int64_t)sr.height - 1 - sy;
                }
                sx += sr.x;
                sy += sr.y;
                if (sx < 0 || sy < 0 || sx >= 24 || sy >= 24)
                    continue;
                want[y * 32 + x] =
                    over ? blend(src[sy * 32 + sx], dst[y * 32 + x]) : src[sy * 32 + sx];
                ++pixels;
            }
        CHECK((over ? sgx535_2d_raster_between(SGX535_2D_RASTER_OVER, &s, &sr, &d, &dr, c, w, WORDS,
                                               &n)
                    : sgx535_2d_raster_between(SGX535_2D_RASTER_TURN, &s, &sr, &d, &dr, c, w, WORDS,
                                               &n)) == SGX535_2D_RASTER_OK);
        CHECK(sgx535_2d_raster_clipped(&s, &sr, !over, &d, &dr, c, &drawn) == (n != 0));
        if (n) {
            const uint32_t at = w[n - 3], size = w[n - 2], start = w[over ? 8 : 5];
            CHECK(n == (over ? 13u : 11u) && start >> 24 == 0x30 && !(at >> 24) && !(size >> 24));
            CHECK(size == (drawn.width << 12 | drawn.height) &&
                  at == ((uint32_t)drawn.x << 12 | (uint32_t)drawn.y));
            CHECK(w[over ? 9 : 6] == (over ? 0x8003ccccu : 0x8400ccccu));
            for (unsigned iy = 0; iy < (size & 4095u); ++iy)
                for (unsigned ix = 0; ix < size >> 12; ++ix) {
                    unsigned sx = (start >> 12 & 4095u) + ix, sy = (start & 4095u) + iy;
                    uint32_t *to = &dst[((at & 4095u) + iy) * 32u + (at >> 12) + ix];
                    if (!over) {
                        sx = (start >> 12 & 4095u) - ix;
                        sy = (start & 4095u) - iy;
                    }
                    CHECK(sx < 24 && sy < 24 && (at >> 12) + ix < 24 && (at & 4095u) + iy < 24);
                    *to = over ? blend(src[sy * 32u + sx], *to) : src[sy * 32u + sx];
                }
            seen[over] = 1;
        }
        CHECK(!memcmp(dst, want, sizeof(dst)));
        ++operations;
    }
    CHECK(seen[0] && seen[1]);
}

static void turn_and_over_literals(void)
{
    static const uint32_t over[] = {0x70000000, 0xa0060100, 0x9000,    0x20000004, 0x09000000,
                                    0x09000000, 0x90060100, 0x1000,    0x30004006, 0x8003cccc,
                                    0x2003,     0x7005,     0xf0000000};
    /* A 7x5 rectangle at (4, 6): the start is its bottom right. */
    static const uint32_t turned[] = {0x70000000, 0xa0060100, 0x9000,     0x90060100,
                                      0x1000,     0x3000a00a, 0x8400cccc, 0xffffffff,
                                      0x2003,     0x7005,     0xf0000000};
    const struct sgx535_2d_raster_surface s = {
        1, 0x1000, 8192, 64, 32, 256, SGX535_2D_RASTER_ARGB8888};
    const struct sgx535_2d_raster_rect sr = {4, 6, 7, 5}, dr = {2, 3, 7, 5};
    struct sgx535_2d_raster_surface d = s;
    uint32_t w[WORDS];
    size_t n = 0;
    d.storage_id = 2;
    d.offset_bytes = 0x9000;
    CHECK(sgx535_2d_raster_between(SGX535_2D_RASTER_OVER, &s, &sr, &d, &dr, NULL, w, 13, &n) ==
              SGX535_2D_RASTER_OK &&
          n == 13);
    words_equal(w, over, 13);
    d.format = SGX535_2D_RASTER_XRGB8888; /* blended as ARGB */
    CHECK(sgx535_2d_raster_between(SGX535_2D_RASTER_OVER, &s, &sr, &d, &dr, NULL, w, 13, &n) ==
          SGX535_2D_RASTER_OK);
    words_equal(w, over, 13);
    d.format = s.format;
    CHECK(sgx535_2d_raster_between(SGX535_2D_RASTER_TURN, &s, &sr, &d, &dr, NULL, w, 11, &n) ==
              SGX535_2D_RASTER_OK &&
          n == 11);
    words_equal(w, turned, 11);
}

static void prime(uint32_t *w, size_t *n)
{
    unsigned i;
    for (i = 0; i < WORDS; ++i)
        w[i] = 0x13579bdf;
    *n = 99;
}
static void unchanged(const uint32_t *w, size_t n)
{
    unsigned i;
    CHECK(n == 99);
    for (i = 0; i < WORDS; ++i)
        CHECK(w[i] == 0x13579bdf);
}

static void rejection_and_edges(void)
{
    struct sgx535_2d_raster_surface s = base, d = base;
    struct sgx535_2d_raster_rect r = {0, 0, 7, 5}, q = r, c = {0, 0, 7, 5};
    uint32_t w[WORDS];
    size_t n;
#define REJECT_FILL(expected)                                                                      \
    do {                                                                                           \
        prime(w, &n);                                                                              \
        CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==       \
              (expected));                                                                         \
        unchanged(w, n);                                                                           \
    } while (0)
#define REJECT_COPY(expected)                                                                      \
    do {                                                                                           \
        prime(w, &n);                                                                              \
        CHECK(sgx535_2d_raster_copy(&s, &r, &d, &q, NULL, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==  \
              (expected));                                                                         \
        unchanged(w, n);                                                                           \
    } while (0)
    d.storage_id = 0;
    REJECT_FILL(SGX535_2D_RASTER_UNPROVEN_ALIAS);
    d = base;
    d.width = UINT32_MAX;
    REJECT_FILL(SGX535_2D_RASTER_OUT_OF_RANGE);
    d = base;
    d.allocation_bytes = UINT64_MAX;
    REJECT_FILL(SGX535_2D_RASTER_OUT_OF_RANGE);
    d = base;
    d.offset_bytes = UINT64_MAX;
    REJECT_FILL(SGX535_2D_RASTER_OUT_OF_RANGE);
    d = base;
    d.stride_bytes = 16384;
    REJECT_FILL(SGX535_2D_RASTER_OUT_OF_RANGE);
    d = base;
    d.stride_bytes = 132;
    REJECT_FILL(SGX535_2D_RASTER_BAD_ALIGNMENT);
    d = base;
    d.offset_bytes = 0x1004;
    REJECT_FILL(SGX535_2D_RASTER_BAD_ALIGNMENT);
    d = base;
    d.allocation_bytes = 23u * 128u + 95u;
    REJECT_FILL(SGX535_2D_RASTER_OUT_OF_RANGE);
    d = base;
    d.format = (enum sgx535_2d_raster_format)99;
    REJECT_FILL(SGX535_2D_RASTER_UNSUPPORTED);
    d = base;
    d.offset_bytes = 0x1008;
    REJECT_COPY(SGX535_2D_RASTER_UNPROVEN_ALIAS);
    d = base;
    d.stride_bytes = 256;
    d.allocation_bytes = 8192;
    REJECT_COPY(SGX535_2D_RASTER_UNPROVEN_ALIAS);
    d = base;
    d.storage_id = 2;
    REJECT_COPY(SGX535_2D_RASTER_UNPROVEN_ALIAS);
    d = base;
    d.storage_id = 2;
    d.offset_bytes = 0x8000;
    d.format = SGX535_2D_RASTER_RGB565;
    REJECT_COPY(SGX535_2D_RASTER_UNSUPPORTED);
    d = base;
    /* Width and height 8 encode like any other size (HW-2D-001). */
    r.width = 8;
    q = r;
    prime(w, &n);
    CHECK(sgx535_2d_raster_copy(&s, &r, &d, &q, NULL, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
              SGX535_2D_RASTER_OK &&
          n == SGX535_2D_RASTER_COPY_WORDS && w[9] == ((8u << 12) | r.height));
    r = (struct sgx535_2d_raster_rect){0, 0, 7, 8};
    q = r;
    prime(w, &n);
    CHECK(sgx535_2d_raster_copy(&s, &r, &d, &q, NULL, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
              SGX535_2D_RASTER_OK &&
          n == SGX535_2D_RASTER_COPY_WORDS && w[9] == ((7u << 12) | 8u));
    r = (struct sgx535_2d_raster_rect){0, 0, 7, 5};
    q = r;
    q.width = 6;
    REJECT_COPY(SGX535_2D_RASTER_UNSUPPORTED);
    q = r;
    prime(w, &n);
    CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0, (enum sgx535_2d_raster_rop) - 1, w, WORDS, &n) ==
          SGX535_2D_RASTER_UNSUPPORTED);
    unchanged(w, n);
    prime(w, &n);
    CHECK(sgx535_2d_raster_copy(&s, &r, &d, &q, NULL, (enum sgx535_2d_raster_rop)16, w, WORDS,
                                &n) == SGX535_2D_RASTER_UNSUPPORTED);
    unchanged(w, n);
    prime(w, &n);
    CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0, SGX535_2D_RASTER_COPY, w, 7, &n) ==
          SGX535_2D_RASTER_NO_SPACE);
    unchanged(w, n);
    prime(w, &n);
    CHECK(sgx535_2d_raster_copy(&s, &r, &d, &q, NULL, SGX535_2D_RASTER_COPY, w, 10, &n) ==
          SGX535_2D_RASTER_NO_SPACE);
    unchanged(w, n);
    d.format = SGX535_2D_RASTER_RGB565;
    prime(w, &n);
    CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0x10000, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
          SGX535_2D_RASTER_OUT_OF_RANGE);
    unchanged(w, n);
    d = base;
    r = (struct sgx535_2d_raster_rect){INT32_MIN, INT32_MIN, UINT32_MAX, UINT32_MAX};
    CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
              SGX535_2D_RASTER_OK &&
          n == 8 && w[5] == 0 && w[6] == 0x18018);
    r = (struct sgx535_2d_raster_rect){INT32_MAX, INT32_MAX, UINT32_MAX, UINT32_MAX};
    prime(w, &n);
    CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0, SGX535_2D_RASTER_COPY, w, 0, &n) ==
              SGX535_2D_RASTER_OK &&
          n == 0);
    n = 99;
    unchanged(w, n);
    r = (struct sgx535_2d_raster_rect){0, 0, 0, 1};
    prime(w, &n);
    CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0, SGX535_2D_RASTER_COPY, w, 0, &n) ==
              SGX535_2D_RASTER_OK &&
          n == 0);
    n = 99;
    unchanged(w, n);
    r = (struct sgx535_2d_raster_rect){-2, -3, 11, 9};
    c = (struct sgx535_2d_raster_rect){2, 1, 3, 4};
    CHECK(sgx535_2d_raster_fill(&d, &r, &c, 0, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
              SGX535_2D_RASTER_OK &&
          w[5] == 0x2001 && w[6] == 0x3004);
    d = (struct sgx535_2d_raster_surface){1, 0x0ffffff8, 8, 2, 1, 128, SGX535_2D_RASTER_ARGB8888};
    r = (struct sgx535_2d_raster_rect){1, 0, 1, 1};
    CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
              SGX535_2D_RASTER_OK &&
          w[2] == 0x0ffffff8);
    d.allocation_bytes = 9;
    REJECT_FILL(SGX535_2D_RASTER_OUT_OF_RANGE);
    d = base;
    prime(w, &n);
    CHECK(sgx535_2d_raster_fill(NULL, &r, NULL, 0, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
    CHECK(sgx535_2d_raster_fill(&d, NULL, NULL, 0, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
    CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0, SGX535_2D_RASTER_COPY, NULL, WORDS, &n) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
    CHECK(sgx535_2d_raster_fill(&d, &r, NULL, 0, SGX535_2D_RASTER_COPY, w, WORDS, NULL) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
    CHECK(sgx535_2d_raster_copy(NULL, &r, &d, &r, NULL, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
    CHECK(sgx535_2d_raster_copy(&d, NULL, &d, &r, NULL, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
    CHECK(sgx535_2d_raster_copy(&d, &r, NULL, &r, NULL, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
    CHECK(sgx535_2d_raster_copy(&d, &r, &d, NULL, NULL, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
    CHECK(sgx535_2d_raster_copy(&d, &r, &d, &r, NULL, SGX535_2D_RASTER_COPY, NULL, WORDS, &n) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
    CHECK(sgx535_2d_raster_copy(&d, &r, &d, &r, NULL, SGX535_2D_RASTER_COPY, w, WORDS, NULL) ==
          SGX535_2D_RASTER_INVALID_ARGUMENT);
    unchanged(w, n);
#undef REJECT_FILL
#undef REJECT_COPY
}

static void turn_and_over_rejections(void)
{
    struct sgx535_2d_raster_surface s = base, d = base;
    struct sgx535_2d_raster_rect r = {0, 0, 7, 5}, q = r;
    uint32_t w[WORDS];
    size_t n;
#define REJECT(call, expected)                                                                     \
    do {                                                                                           \
        prime(w, &n);                                                                              \
        CHECK((call) == (expected));                                                               \
        unchanged(w, n);                                                                           \
    } while (0)
#define OVER(capacity)                                                                             \
    sgx535_2d_raster_between(SGX535_2D_RASTER_OVER, &s, &r, &d, &q, NULL, w, capacity, &n)
#define TURN(capacity)                                                                             \
    sgx535_2d_raster_between(SGX535_2D_RASTER_TURN, &s, &r, &d, &q, NULL, w, capacity, &n)
    /* One object, even one view of it, and overlapping objects. */
    REJECT(OVER(WORDS), SGX535_2D_RASTER_UNPROVEN_ALIAS);
    REJECT(TURN(WORDS), SGX535_2D_RASTER_UNPROVEN_ALIAS);
    d.storage_id = 2;
    REJECT(OVER(WORDS), SGX535_2D_RASTER_UNPROVEN_ALIAS);
    d.offset_bytes = 0x8000;
    REJECT(OVER(12), SGX535_2D_RASTER_NO_SPACE);
    REJECT(TURN(10), SGX535_2D_RASTER_NO_SPACE);
    d.format = SGX535_2D_RASTER_XRGB8888;
    REJECT(TURN(WORDS), SGX535_2D_RASTER_UNSUPPORTED);
    s.format = SGX535_2D_RASTER_XRGB8888;
    REJECT(OVER(WORDS), SGX535_2D_RASTER_UNSUPPORTED);
    s.format = SGX535_2D_RASTER_ARGB8888;
    d.format = SGX535_2D_RASTER_RGB565;
    REJECT(OVER(WORDS), SGX535_2D_RASTER_UNSUPPORTED);
    d.format = SGX535_2D_RASTER_ARGB8888;
    q.width = 6;
    REJECT(OVER(WORDS), SGX535_2D_RASTER_UNSUPPORTED);
    REJECT(TURN(WORDS), SGX535_2D_RASTER_UNSUPPORTED);
    REJECT(sgx535_2d_raster_between(SGX535_2D_RASTER_OVER, NULL, &r, &d, &q, NULL, w, WORDS, &n),
           SGX535_2D_RASTER_INVALID_ARGUMENT);
    REJECT(
        sgx535_2d_raster_between((enum sgx535_2d_raster_how)0, &s, &r, &d, &q, NULL, w, WORDS, &n),
        SGX535_2D_RASTER_UNSUPPORTED);
    REJECT(sgx535_2d_raster_between(SGX535_2D_RASTER_TURN, &s, NULL, &d, &q, NULL, w, WORDS, &n),
           SGX535_2D_RASTER_INVALID_ARGUMENT);
#undef REJECT
#undef OVER
#undef TURN
}

static void rgb565_roundtrip(void)
{
    struct sgx535_2d_raster_surface s = base;
    struct sgx535_2d_raster_rect r = {0, 0, 1, 1};
    uint32_t w[WORDS], pixel;
    size_t n;
    s.format = SGX535_2D_RASTER_RGB565;
    for (pixel = 0; pixel <= 0xffffu; ++pixel) {
        CHECK(sgx535_2d_raster_fill(&s, &r, NULL, pixel, SGX535_2D_RASTER_COPY, w, WORDS, &n) ==
              SGX535_2D_RASTER_OK);
        CHECK((((w[4] >> 19) & 31u) << 11 | ((w[4] >> 10) & 63u) << 5 | ((w[4] >> 3) & 31u)) ==
              pixel);
    }
}

/* A padded scratch image copied to an exact physical 3D mip span. */
static void volume_mip_copies(void)
{
    unsigned tested = 0, tiny = 0;
    for (unsigned xb = 0; xb <= 7; xb++)
        for (unsigned yb = 0; yb <= 7; yb++)
            for (unsigned zb = 0; zb <= 7; zb++) {
                uint32_t px = 1u << xb, py = 1u << yb, pz = 1u << zb, offset = 0;
                for (;;) {
                    const uint32_t count = px * py * pz, width = count < 2048u ? count : 2048u;
                    const uint32_t height = count / width, stride = (width * 4u + 127u) & ~127u;
                    const struct sgx535_2d_raster_surface src = {
                        1,      0x01000000u, (uint64_t)stride * height, width,
                        height, stride,      SGX535_2D_RASTER_ARGB8888};
                    const struct sgx535_2d_raster_surface dst = {
                        2,      0x02000000u + offset,     (uint64_t)count * 4u, width, height,
                        stride, SGX535_2D_RASTER_ARGB8888};
                    const struct sgx535_2d_raster_rect rect = {0, 0, width, height};
                    uint32_t words[WORDS];
                    size_t written = 0;
                    CHECK(!(offset & 7u));
                    CHECK(sgx535_2d_raster_copy(&src, &rect, &dst, &rect, NULL,
                                                SGX535_2D_RASTER_COPY, words, WORDS,
                                                &written) == SGX535_2D_RASTER_OK);
                    CHECK(written == SGX535_2D_RASTER_COPY_WORDS);
                    tested++;
                    tiny += count < 32u;
                    offset += count * 4u;
                    if (px == 1 && py == 1 && pz == 1)
                        break;
                    if (px > 1)
                        px >>= 1;
                    if (py > 1)
                        py >>= 1;
                    if (pz > 1)
                        pz >>= 1;
                }
            }
    printf("volume scratch copies: %u 2D planner views, %u tiny spans; no GPU claim\n", tested,
           tiny);
}

int main(void)
{
    volume_mip_copies();
    literal_vectors();
    rejection_and_edges();
    rgb565_roundtrip();
    memory_cases();
    turn_and_over_literals();
    turn_and_over_rejections();
    turns_and_over();
    printf("PASS CPU_NATIVE2D_RASTER checks=%lu operations=%lu oracle_pixels=%lu\n", checks,
           operations, pixels);
    puts("No MMIO/submission/GPU access.");
    return EXIT_SUCCESS;
}
