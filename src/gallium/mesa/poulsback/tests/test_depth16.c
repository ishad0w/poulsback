// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The conversions behind a Z16 resource's CPU map (poulsback_resource.c): a read
 * rounds each D24S8 word's depth to 16 bits, a write rounds back and keeps the
 * stencil byte; and those of a float depth, as the SGX545 stores it. The source is
 * included for its static functions. The map itself, on a fake depth BO, is
 * test_private_mip.c's. */
#include "poulsback_resource.c"
#include <math.h>
#include <stdio.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* The planes: WORDS wide (a 32-aligned stride), HEIGHT rows; the region is 256x256, one
 * 16-bit value in each pixel. */
enum { WORDS = 320, HEIGHT = 300, SIDE = 256 };
static const struct pipe_box region = {.x = 32, .y = 17, .width = SIDE, .height = SIDE, .depth = 1};

typedef void (*read_fn)(void *, uint32_t, const struct pipe_box *, uint16_t *);
typedef void (*write_fn)(void *, uint32_t, const struct pipe_box *, const uint16_t *);

#define Z16_MAX 65535u

/* The nearest 16-bit depth of a 24-bit one and the other way, in floating point; the
 * rounded 64-bit quotients are the same (no depth is half-way: 257 and 65793 are odd). */
static uint16_t nearest16(uint32_t z24)
{
    const uint16_t exact = (uint16_t)(((uint64_t)z24 * Z16_MAX + Z24_MAX / 2u) / Z24_MAX);
    CHECK(exact == (uint16_t)llround(z24 * (double)Z16_MAX / Z24_MAX));
    return exact;
}
static uint32_t nearest24(unsigned z16)
{
    const uint32_t exact = (uint32_t)(((uint64_t)z16 * Z24_MAX + Z16_MAX / 2u) / Z16_MAX);
    CHECK(exact == (uint32_t)llround(z16 * (double)Z24_MAX / Z16_MAX));
    return exact;
}

/* Every depth reads as the nearest 16-bit one, every 16-bit value writes as the nearest
 * 24-bit one and survives the trip back; the clear values read as GL says. */
static void scalar(void)
{
    static const unsigned named[] = {0, 1, 0x7fff, 0x8000, 0xffff};
    for (uint32_t z24 = 0; z24 <= Z24_MAX; z24++)
        CHECK(z16_of_z24(z24) == nearest16(z24));
    for (unsigned z16 = 0; z16 <= Z16_MAX; z16++)
        CHECK(z24_of_z16((uint16_t)z16) == nearest24(z16) &&
              z16_of_z24(z24_of_z16((uint16_t)z16)) == z16);
    for (unsigned i = 0; i < ARRAY_SIZE(named); i++)
        CHECK(z16_of_z24(z24_of_z16((uint16_t)named[i])) == named[i]);
    /* a clear to 1.0 stores all ones; one to 0.5 stores either half-way depth */
    for (uint32_t z24 = 0; z24 <= Z24_MAX; z24++)
        CHECK(z24_of_float(float_of_z24(z24)) == z24);
    CHECK(float_of_z24(0) == 0.0f && float_of_z24(Z24_MAX) == 1.0f);
    CHECK(!z24_of_float(-1.0f) && !z24_of_float(NAN) && z24_of_float(2.0f) == Z24_MAX);
    CHECK(z16_of_z24(Z24_MAX) == 0xffff && z24_of_z16(0xffff) == Z24_MAX && !z24_of_z16(0));
    CHECK(abs((int)z16_of_z24(0x7fffff) - 0x8000) <= 1 &&
          abs((int)z16_of_z24(0x800000) - 0x8000) <= 1);
}

/* The box functions under test or a mutant of them: read, write and (for the planes) the
 * result must be the nearest values with the stencil untouched, outside the region too. */
static bool box(read_fn read, write_fn write)
{
    static uint32_t planes[WORDS * HEIGHT], before[WORDS * HEIGHT];
    static uint16_t rows[SIDE * SIDE], back[SIDE * SIDE];
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < WORDS; x++)
            planes[y * WORDS + x] = (((x * 7u + y * 13u) & 0xffu) << 24) |
                                    (((x * 2654435761u + y * 40503u) ^ (y << 11)) & Z24_MAX);
    memcpy(before, planes, sizeof(planes));
    read(planes, WORDS * 4u, &region, rows);
    if (memcmp(planes, before, sizeof(planes)))
        return false;
    for (unsigned y = 0; y < SIDE; y++)
        for (unsigned x = 0; x < SIDE; x++)
            if (rows[y * SIDE + x] !=
                nearest16(planes[(region.y + y) * WORDS + region.x + x] & Z24_MAX))
                return false;
    for (unsigned i = 0; i < SIDE * SIDE; i++)
        rows[i] = (uint16_t)i;
    write(planes, WORDS * 4u, &region, rows);
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < WORDS; x++) {
            const bool in = x >= (unsigned)region.x && x < region.x + SIDE &&
                            y >= (unsigned)region.y && y < region.y + SIDE;
            const uint32_t old = before[y * WORDS + x];
            const unsigned i = (y - region.y) * SIDE + x - region.x;
            if (planes[y * WORDS + x] != (in ? (old & ~Z24_MAX) | nearest24(i) : old))
                return false;
        }
    read(planes, WORDS * 4u, &region, back);
    return !memcmp(rows, back, sizeof(rows));
}

/* Mutants: each breaks one rule of the conversion, so box() must refuse it. */
static uint16_t (*through)(uint32_t);
static uint16_t truncated(uint32_t word)
{
    return (uint16_t)((uint64_t)(word & Z24_MAX) * Z16_MAX / Z24_MAX);
}
static uint16_t unmasked(uint32_t word)
{
    return z16_of_z24(word);
}
static void read_through(void *planes, uint32_t stride, const struct pipe_box *b, uint16_t *rows)
{
    for (int y = 0; y < b->height; y++)
        for (int x = 0; x < b->width; x++)
            *rows++ = through(plane_row(planes, stride, b, y)[x]);
}
static void write_truncating(void *planes, uint32_t stride, const struct pipe_box *b,
                             const uint16_t *rows)
{
    for (int y = 0; y < b->height; y++)
        for (int x = 0; x < b->width; x++, rows++) {
            uint32_t *word = plane_row(planes, stride, b, y) + x;
            *word = (*word & ~Z24_MAX) | (uint32_t)((uint64_t)*rows * Z24_MAX / Z16_MAX);
        }
}
static void write_dropping_stencil(void *planes, uint32_t stride, const struct pipe_box *b,
                                   const uint16_t *rows)
{
    depth16_write(planes, stride, b, rows);
    for (int y = 0; y < b->height; y++)
        for (int x = 0; x < b->width; x++)
            plane_row(planes, stride, b, y)[x] &= Z24_MAX;
}
static void write_from_column_zero(void *planes, uint32_t stride, const struct pipe_box *b,
                                   const uint16_t *rows)
{
    struct pipe_box moved = *b;
    moved.x = 0;
    depth16_write(planes, stride, &moved, rows);
}

int main(void)
{
    scalar();
    CHECK(box(depth16_read, depth16_write));
    through = truncated;
    CHECK(!box(read_through, depth16_write));
    through = unmasked;
    CHECK(!box(read_through, depth16_write));
    CHECK(!box(depth16_read, write_truncating));
    CHECK(!box(depth16_read, write_dropping_stencil));
    CHECK(!box(depth16_read, write_from_column_zero));
    /* a Z16 resource is created like the Z24 ones, within their size class */
    {
        struct pipe_resource t = {.format = PIPE_FORMAT_Z16_UNORM, .width0 = 2048, .height0 = 2048};
        CHECK(depth_format(PIPE_FORMAT_Z16_UNORM) && normal_depth_class(&t));
        t.width0 = 2049;
        CHECK(!normal_depth_class(&t) && !depth_format(PIPE_FORMAT_Z32_FLOAT));
    }
    printf(
        "poulsback-depth16: the conversions are the nearest values over all 2^24 depths and 2^16 "
        "values, the stencil byte and the words outside the box untouched; 5 mutants refused\n");
    return 0;
}
