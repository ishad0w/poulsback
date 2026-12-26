// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_copy.h"
#include <emmintrin.h>
#include <string.h>

/* ORs SET into each pixel. SSE2 is the product's baseline; the attribute lets i686 host builds
 * compile it too. */
__attribute__((target("sse2"))) static void stream_row(uint32_t *d, const uint32_t *s, size_t n,
                                                       uint32_t set)
{
    const __m128i or = _mm_set1_epi32((int)set);
    for (; n && ((uintptr_t)d & 15u); n--)
        _mm_stream_si32((int *)d++, (int)(*s++ | set));
    if ((uintptr_t)s & 15u) {
        for (; n >= 4; n -= 4, d += 4, s += 4)
            _mm_stream_si128((__m128i *)d, _mm_or_si128(_mm_loadu_si128((const __m128i *)s), or));
    } else {
        for (; n >= 16; n -= 16, d += 16, s += 16) {
            const __m128i *from = (const __m128i *)s;
            __m128i *to = (__m128i *)d;
            const __m128i p0 = _mm_load_si128(from), p1 = _mm_load_si128(from + 1),
                          p2 = _mm_load_si128(from + 2), p3 = _mm_load_si128(from + 3);
            _mm_stream_si128(to, _mm_or_si128(p0, or));
            _mm_stream_si128(to + 1, _mm_or_si128(p1, or));
            _mm_stream_si128(to + 2, _mm_or_si128(p2, or));
            _mm_stream_si128(to + 3, _mm_or_si128(p3, or));
        }
    }
    while (n--)
        _mm_stream_si32((int *)d++, (int)(*s++ | set));
}

static void cached_row(uint32_t *d, const uint32_t *s, size_t n, uint32_t set)
{
    if (!set) {
        memcpy(d, s, n * sizeof(uint32_t));
        return;
    }
    while (n--)
        *d++ = *s++ | set;
}

__attribute__((target("sse2"))) static void copy_rows(void *dst, ptrdiff_t dst_pitch,
                                                      const void *src, ptrdiff_t src_pitch,
                                                      size_t width, size_t rows, uint32_t set)
{
    const bool stream = width * sizeof(uint32_t) * rows >= POULSBACK_COPY_STREAM_MIN;
    for (size_t y = 0; y < rows; y++) {
        uint32_t *d = (uint32_t *)(void *)((uint8_t *)dst + (ptrdiff_t)y * dst_pitch);
        const uint32_t *s =
            (const uint32_t *)(const void *)((const uint8_t *)src + (ptrdiff_t)y * src_pitch);
        if (stream)
            stream_row(d, s, width, set);
        else
            cached_row(d, s, width, set);
    }
    if (stream)
        _mm_sfence(); /* before a GPU job or another process reads them */
}

void poulsback_copy_rows(void *dst, ptrdiff_t dst_pitch, const void *src, ptrdiff_t src_pitch,
                         size_t width, size_t rows)
{
    copy_rows(dst, dst_pitch, src, src_pitch, width, rows, 0);
}

void poulsback_copy_rows_opaque(void *dst, ptrdiff_t dst_pitch, const void *src,
                                ptrdiff_t src_pitch, size_t width, size_t rows)
{
    copy_rows(dst, dst_pitch, src, src_pitch, width, rows, 0xff000000u);
}

__attribute__((target("sse2"))) bool poulsback_fill_rows(void *dst, ptrdiff_t pitch, size_t width,
                                                         size_t rows, uint32_t pixel)
{
    if (width * sizeof(uint32_t) * rows < POULSBACK_COPY_STREAM_MIN)
        return false;
    const __m128i p = _mm_set1_epi32((int)pixel);
    for (size_t y = 0; y < rows; y++) {
        uint32_t *d = (uint32_t *)(void *)((uint8_t *)dst + (ptrdiff_t)y * pitch);
        size_t n = width;
        for (; n && ((uintptr_t)d & 15u); n--)
            _mm_stream_si32((int *)d++, (int)pixel);
        for (; n >= 16; n -= 16, d += 16) {
            __m128i *to = (__m128i *)d;
            _mm_stream_si128(to, p);
            _mm_stream_si128(to + 1, p);
            _mm_stream_si128(to + 2, p);
            _mm_stream_si128(to + 3, p);
        }
        for (; n >= 4; n -= 4, d += 4)
            _mm_stream_si128((__m128i *)d, p);
        while (n--)
            _mm_stream_si32((int *)d++, (int)pixel);
    }
    _mm_sfence();
    return true;
}

void poulsback_copy_within(void *map, ptrdiff_t pitch, int sx, int sy, int dx, int dy, int width,
                           int height)
{
    const bool overlap = sx < dx + width && dx < sx + width && sy < dy + height && dy < sy + height;
    const bool up = overlap && dy > sy;
    const int from = up ? height - 1 : 0;
    const ptrdiff_t pixel = sizeof(uint32_t);
    uint8_t *d = (uint8_t *)map + (ptrdiff_t)(dy + from) * pitch + dx * pixel;
    const uint8_t *s = (const uint8_t *)map + (ptrdiff_t)(sy + from) * pitch + sx * pixel;
    if (!overlap) {
        poulsback_copy_rows(d, pitch, s, pitch, (size_t)width, (size_t)height);
        return;
    }
    for (ptrdiff_t y = 0; y < height; y++)
        memmove(d + (up ? -y : y) * pitch, s + (up ? -y : y) * pitch,
                (size_t)width * sizeof(uint32_t));
}

bool poulsback_copy_turn(const int32_t m[3][3])
{
    const int32_t one = 1 << 16;
    return m[0][0] == -one && !m[0][1] && !(m[0][2] % one) && !m[1][0] && m[1][1] == -one &&
           !(m[1][2] % one) && !m[2][0] && !m[2][1] && m[2][2] == one;
}

void poulsback_copy_turned_from(const int32_t m[3][3], int width, int height, int *x, int *y)
{
    const int32_t one = 1 << 16;
    *x = m[0][2] / one - (*x + width);
    *y = m[1][2] / one - (*y + height);
}

bool poulsback_copy_flips(const int32_t m[3][3], int *rows)
{
    const int32_t one = 1 << 16;
    if (m[0][0] != one || m[0][1] || m[0][2] || m[1][0] || m[1][1] != -one || m[1][2] % one ||
        m[2][0] || m[2][1] || m[2][2] != one)
        return false;
    *rows = m[1][2] / one;
    return true;
}
