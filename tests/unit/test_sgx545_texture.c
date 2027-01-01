// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The memory layout and the four texture words of an SGX545: level starts, texel places and words
 * worked out by hand, and a model of the tiles that shares no code with the driver. The numbers
 * that a program read back from the chip are marked. */
#include "sgx545_texture_words.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT(a) (sizeof(a) / sizeof(*(a)))
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

enum { D2 = SGX535_TEXTURE_2D, CUBE = SGX535_TEXTURE_CUBE, D3 = SGX535_TEXTURE_3D };
#define BGRA SGX535_TEXEL_B8G8R8A8_UNORM
#define U8 SGX535_TEXEL_U8
#define DXT1 SGX535_TEXEL_DXT1

static struct sgx535_texture_layout layout(int target, int format, uint32_t w, uint32_t h,
                                           uint32_t d, uint32_t last_level)
{
    struct sgx535_texture_layout l;
    CHECK(sgx545_texture_layout_init(&l, (enum sgx535_texture_target)target,
                                     (enum sgx535_texel_format)format, w, h, d, last_level,
                                     false) == SGX535_TEXTURE_OK);
    return l;
}

static uint32_t minify(uint32_t size, uint32_t level)
{
    return size >> level ? size >> level : 1u;
}

/* Where each level starts, in elements, and the end of the chain. */
static void level_starts(void)
{
    static const struct {
        uint32_t target, format, w, h, d, last, start[10];
    } cases[] = {
        {D2,
         BGRA,
         100,
         60,
         1,
         6,
         {0, 7168, 9216, 9728, 9856, 9888, 9891, 9892}}, /* from the chip */
        {D2, BGRA, 32, 8, 1, 5, {0, 256, 320, 336, 340, 342, 343}},
        {D2,
         BGRA,
         256,
         256,
         1,
         8,
         {0, 65536, 81920, 86016, 87040, 87296, 87360, 87376, 87380, 87381}},
        {D3, BGRA, 16, 16, 4, 4, {0, 1024, 1152, 1168, 1172, 1173}},
        /* 5 x 3, 3 x 2, 2 x 1, 1 x 1 and 1 x 1 blocks: tiles of 4, 2, 1, 1 and 1 */
        {D2, DXT1, 20, 12, 1, 4, {0, 32, 40, 42, 43, 44}},
    };
    for (uint32_t i = 0; i < COUNT(cases); i++) {
        const struct sgx535_texture_layout l =
            layout((int)cases[i].target, (int)cases[i].format, cases[i].w, cases[i].h, cases[i].d,
                   cases[i].last);
        CHECK(l.levels == cases[i].last + 1u && l.logical_width == l.width &&
              l.width == cases[i].w);
        for (uint32_t level = 0; level <= l.levels; level++)
            CHECK((level < l.levels ? l.level_offset[level] : l.face_bytes) ==
                  cases[i].start[level] * l.element_bytes);
    }
    /* From one face to the next, as the chip steps: rounded to 2048 bytes above a side of 8 (16 for
     * one byte), but for a single level, and to 4 bytes below. */
    CHECK(layout(CUBE, BGRA, 12, 12, 1, 0).face_bytes == 256u * 4u);
    CHECK(layout(CUBE, BGRA, 12, 12, 1, 3).face_bytes == 512u * 4u);
    CHECK(layout(CUBE, BGRA, 64, 64, 1, 6).face_bytes == 0x5800u);
    CHECK(layout(CUBE, BGRA, 8, 8, 1, 3).face_bytes == 85u * 4u);
    CHECK(layout(CUBE, U8, 16, 16, 1, 4).face_bytes == 344u);
    CHECK(layout(CUBE, U8, 1, 1, 1, 0).face_bytes == 1u);
    CHECK(layout(CUBE, SGX535_TEXEL_B5G6R5_UNORM, 1, 1, 1, 0).face_bytes == 2u);
    /* sides of 1 to 8 with all levels: 1, 5, 17, 21, 69, 81, 81 and 85 texels a face */
    static const uint8_t step[] = {2, 12, 36, 44, 140, 164, 164, 172};
    for (uint32_t side = 1; side <= COUNT(step); side++) {
        uint32_t last = 0;
        while (side >> (last + 1u))
            last++;
        const struct sgx535_texture_layout l =
            layout(CUBE, SGX535_TEXEL_B5G6R5_UNORM, side, side, 1, last);
        CHECK(l.face_bytes == step[side - 1u] && l.plane_bytes >= 6u * l.face_bytes);
        CHECK(sgx535_texture_offset(&l, 0, 5, 0) == 5u * step[side - 1u]);
    }
}

/* The number of element (x, y, z) in a level of GX x GY x GZ, one bit at a time. */
static uint32_t model(uint32_t most, bool volume, uint32_t gx, uint32_t gy, uint32_t gz, uint32_t x,
                      uint32_t y, uint32_t z)
{
    uint32_t least = gx < gy ? gx : gy, side = 1, inside = 0, bit = 0;
    if (volume && gz < least)
        least = gz;
    while (side < least && side < most)
        side *= 2u;
    for (uint32_t k = 1; k < side; k *= 2u) {
        inside += (y / k % 2u) << bit++;
        inside += (x / k % 2u) << bit++;
        if (volume)
            inside += (z / k % 2u) << bit++;
    }
    const uint32_t across = (gx + side - 1u) / side, down = (gy + side - 1u) / side;
    return (z / side * down * across + y / side * across + x / side) * (1u << bit) + inside;
}

/* Every level of L and a box inside it, up and down again by the driver, against the model. */
static void moves(const struct sgx535_texture_layout *l)
{
    static uint8_t linear[1u << 22], back[1u << 22], stored[6u << 20];
    static uint32_t tx[SGX535_TEXTURE_MAX_SIZE], ty[SGX535_TEXTURE_MAX_SIZE],
        tz[SGX535_TEXTURE_MAX_SIZE_3D];
    const uint32_t bytes = l->element_bytes;
    const bool volume = l->target == SGX535_TEXTURE_3D;
    CHECK(l->size <= sizeof(stored));
    for (uint32_t level = 0; level < l->levels; level++) {
        const uint32_t w = minify(l->width, level), h = minify(l->height, level),
                       d = volume ? minify(l->depth, level) : l->faces,
                       gx = (w + l->block - 1u) / l->block, gy = (h + l->block - 1u) / l->block,
                       row = gx * bytes, slice = row * gy;
        const struct sgx535_texture_box box = {0, 0, 0, w, h, d};
        CHECK(slice * d <= sizeof(linear));
        for (uint32_t k = 0; k < slice * d; k++)
            linear[k] = (uint8_t)(k * 31u + (k >> 8) * 7u + 1u);
        memset(stored, 0, l->size);
        CHECK(sgx535_texture_upload(l, stored, level, &box, l->format, linear, row, slice) ==
              SGX535_TEXTURE_OK);
        const bool axes = sgx535_texture_axes(l, level, tx, ty, tz);
        CHECK(axes == (l->block == 1u));
        for (uint32_t z = 0; z < d; z++)
            for (uint32_t y = 0; y < gy; y++)
                for (uint32_t x = 0; x < gx; x++) {
                    const uint32_t at = model(16u / l->block, volume, gx, gy, volume ? d : 1u, x, y,
                                              volume ? z : 0u) *
                                            bytes +
                                        (volume ? 0u : z * l->face_bytes);
                    CHECK(at + bytes <= l->level_bytes[level] + (volume ? 0 : z * l->face_bytes));
                    CHECK(!memcmp(stored + l->level_offset[level] + at,
                                  linear + z * slice + y * row + x * bytes, bytes));
                    CHECK(!axes || tx[x] + ty[y] + tz[z] == at);
                }
        /* a corner that starts inside a tile */
        const uint32_t x0 = w / 2u / l->block, y0 = h / 3u / l->block, z0 = d / 2u;
        const struct sgx535_texture_box part = {x0 * l->block,     y0 * l->block,     z0,
                                                w - x0 * l->block, h - y0 * l->block, d - z0};
        CHECK(sgx535_texture_readback(l, stored, level, &part, l->format, back, row, slice) ==
              SGX535_TEXTURE_OK);
        for (uint32_t z = z0; z < d; z++)
            for (uint32_t y = y0; y < gy; y++)
                CHECK(!memcmp(back + (z - z0) * slice + (y - y0) * row,
                              linear + z * slice + y * row + x0 * bytes, (gx - x0) * bytes));
    }
}
static void texels(void)
{
    static const struct {
        int target, format;
        uint32_t w, h, d, last;
    } cases[] = {{D2, BGRA, 8, 8, 1, 3},     {D2, BGRA, 24, 16, 1, 4},  {D2, BGRA, 100, 60, 1, 6},
                 {D2, U8, 13, 200, 1, 7},    {D2, DXT1, 20, 12, 1, 4},  {CUBE, BGRA, 12, 12, 1, 3},
                 {D3, BGRA, 16, 16, 4, 4},   {D3, BGRA, 12, 12, 5, 3},  {D3, U8, 33, 7, 18, 5},
                 {D2, BGRA, 2048, 3, 1, 11}, {CUBE, DXT1, 40, 40, 1, 5}};
    static uint32_t tx[SGX535_TEXTURE_MAX_SIZE], ty[SGX535_TEXTURE_MAX_SIZE],
        tz[SGX535_TEXTURE_MAX_SIZE_3D];
    struct sgx535_texture_layout l;
    for (uint32_t i = 0; i < COUNT(cases); i++) {
        l = layout(cases[i].target, cases[i].format, cases[i].w, cases[i].h, cases[i].d,
                   cases[i].last);
        moves(&l);
    }
    /* every pair of sides that are powers of two, with all levels: beyond one tile the order is not
     * the SGX535's */
    for (uint32_t w = 8; w <= SGX535_TEXTURE_MAX_SIZE; w *= 2u)
        for (uint32_t h = 8; h <= SGX535_TEXTURE_MAX_SIZE; h *= 2u) {
            uint32_t last = 0;
            while ((w > h ? w : h) >> (last + 1u))
                last++;
            l = layout(D2, U8, w, h, 1, last);
            moves(&l);
        }
    /* by hand: (20, 9) of 24 x 16, and (5, 6, 2) of 16 x 16 x 4 */
    l = layout(D2, BGRA, 24, 16, 1, 0);
    CHECK(sgx535_texture_axes(&l, 0, tx, ty, tz) && tx[20] + ty[9] == 353u * 4u);
    l = layout(D3, BGRA, 16, 16, 4, 0);
    CHECK(sgx535_texture_axes(&l, 0, tx, ty, tz) && tx[5] + ty[6] + tz[2] == 362u * 4u);
}

enum { NONE = SGX535_MIP_NONE, NEAR = SGX535_MIP_NEAREST, BLEND = SGX535_MIP_LINEAR };
static const struct sgx535_texture_sampler repeat = {.min_filter = 1,
                                                     .mag_filter = 1,
                                                     .mip_filter = BLEND},
                                           clamp = {.wrap = {2, 2, 2},
                                                    .min_filter = 1,
                                                    .mag_filter = 1,
                                                    .mip_filter = BLEND};

static bool words(const struct sgx535_texture_layout *l, struct sgx535_texture_sampler s,
                  uint32_t first, uint32_t last, struct sgx_texture_words *out)
{
    const struct sgx535_texture_view view = {first, last, 0};
    return sgx545_texture_words(l, &s, &view, 0xf0100000u, out) == SGX535_TEXTURE_OK;
}

static bool are(const struct sgx535_texture_layout *l, struct sgx535_texture_sampler s,
                uint32_t first, uint32_t last, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
    struct sgx_texture_words w;
    CHECK(words(l, s, first, last, &w));
    if (w.word[0] == w0 && w.word[1] == w1 && w.word[2] == w2 && w.word[3] == w3)
        return true;
    fprintf(stderr, "%08x %08x %08x %08x\n", w.word[0], w.word[1], w.word[2], w.word[3]);
    return false;
}

static void word_values(void)
{
    struct sgx535_texture_sampler aniso = repeat, flat = clamp;
    struct sgx535_texture_layout l = layout(D2, BGRA, 256, 256, 1, 8);
    aniso.max_anisotropy = 16;
    flat.mip_filter = NONE;
    CHECK(are(&l, repeat, 0, 8, 0x07f01600, 0x0c0ff0ff, 0xf0100000, 0x00000800));
    l = layout(CUBE, BGRA, 64, 64, 1, 6);
    CHECK(are(&l,
              (struct sgx535_texture_sampler){
                  .wrap = {2, 2, 0}, .min_filter = 1, .mag_filter = 1, .mip_filter = BLEND},
              0, 6, 0x07ec1690, 0x4c03f03f, 0xf0100000, 0x00000800));
    l = layout(D3, BGRA, 16, 16, 4, 4);
    CHECK(are(&l, clamp, 0, 4, 0x07e81692, 0x2c00f00f, 0xf0100000, 0x00000803));
    l = layout(D3, BGRA, 16, 16, 4, 0);
    CHECK(are(&l, flat, 0, 0, 0x07fe1492, 0x2c00f00f, 0xf0100000, 0x00000803));
    /* DXT: the second bank, sizes in texels */
    l = layout(D2, DXT1, 256, 256, 1, 8);
    CHECK(are(&l, repeat, 0, 8, 0x47f01600, 0x080ff0ff, 0xf0100000, 0x00000800));
    CHECK(are(&l, aniso, 0, 8, 0x47f12a00, 0x080ff0ff, 0xf0100000, 0x00000800));
    l = layout(D2, DXT1, 20, 12, 1, 0);
    flat.min_filter = flat.mag_filter = 0;
    CHECK(are(&l, flat, 0, 0, 0x47fe0090, 0x0801300b, 0xf0100000, 0x00000800));
}

static void rows(void)
{
    struct sgx535_texture_sampler s = clamp;
    struct sgx535_texture_layout l;
    struct sgx_texture_words w;
    s.mip_filter = NONE;
    CHECK(sgx545_texture_layout_pitched(&l, SGX535_TEXEL_B8G8R8A8_UNORM, 100, 60, 448) ==
          SGX535_TEXTURE_OK);
    CHECK(are(&l, s, 0, 0, 0x001a1e90, 0xcc06303b, 0xf0100000, 0x00000800));
    /* rows of whole tiles have no other form */
    CHECK(sgx545_texture_layout_pitched(&l, SGX535_TEXEL_B8G8R8A8_UNORM, 64, 64, 256) ==
          SGX535_TEXTURE_OK);
    CHECK(are(&l, s, 0, 0, 0x000e1e90, 0xcc03f03f, 0xf0100000, 0x00000800));
    /* NV12's chroma, 352 x 288 and 720 x 576: the pitch of the luma's bytes, not its own texels' */
    s.min_filter = s.mag_filter = 0;
    CHECK(sgx545_texture_layout_pitched(&l, SGX535_TEXEL_U8U8, 176, 144, 352) == SGX535_TEXTURE_OK);
    CHECK(are(&l, s, 0, 0, 0x00140e90, 0xc70af08f, 0xf0100000, 0x00000800));
    CHECK(sgx545_texture_layout_pitched(&l, SGX535_TEXEL_U8U8, 360, 288, 736) == SGX535_TEXTURE_OK);
    CHECK(are(&l, s, 0, 0, 0x002c0e90, 0xc716711f, 0xf0100000, 0x00000800));
    s.mag_filter = 1;
    /* the pitch leaves room for one filter */
    CHECK(sgx545_texture_layout_pitched(&l, SGX535_TEXEL_B8G8R8A8_UNORM, 100, 60, 32768) ==
          SGX535_TEXTURE_OK);
    CHECK(!words(&l, s, 0, 0, &w));
    s.mag_filter = 0;
    CHECK(are(&l, s, 0, 0, 0x07fe0e90, 0xcc06303b, 0xf0100000, 0x00000800));
    CHECK(sgx545_texture_layout_pitched(&l, SGX535_TEXEL_B8G8R8A8_UNORM, 100, 60, 32772) !=
          SGX535_TEXTURE_OK);
    CHECK(sgx545_texture_layout_pitched(&l, SGX535_TEXEL_B8G8R8A8_UNORM, 100, 60, 396) !=
          SGX535_TEXTURE_OK);
    /* a chain in rows: each level by itself */
    CHECK(sgx545_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 100, 60, 1,
                                     6, true) == SGX535_TEXTURE_OK);
    CHECK(are(&l, s, 1, 1, 0x000e0e90, 0xcc03101d, 0xf0100000 + 512 * 60, 0x00000800) &&
          l.level_pitch[1] == 256);
    s.mip_filter = NEAR;
    CHECK(!words(&l, s, 0, 6, &w));
}

/* Which level lies at the address, and the lowest and the highest one that the words let in. */
static void levels(void)
{
    struct sgx535_texture_sampler s = repeat, none = repeat;
    struct sgx_texture_words w;
    struct sgx535_texture_layout l = layout(D2, BGRA, 100, 60, 1, 6);
    none.mip_filter = NONE;
#define LOW(w) (((w).word[2] & 3u) << 2 | ((w).word[3] >> 27 & 3u))
#define HIGH(w) ((w).word[0] >> 17 & 15u)
    CHECK(words(&l, s, 2, 5, &w) && w.word[2] == 0xf0100000u + 9216u * 4u && HIGH(w) == 3 &&
          (w.word[1] & 0xffffffu) == (24u << 12 | 14u));
    /* MIN_LOD moves the field, not the address, and not past the last level */
    s.min_lod = 1.5f;
    CHECK(words(&l, s, 2, 5, &w) && (w.word[2] & ~3u) == 0xf0100000u + 9216u * 4u && LOW(w) == 1 &&
          HIGH(w) == 3);
    l = layout(D2, BGRA, 2048, 2048, 1, 11);
    s.min_lod = 9.0f;
    CHECK(words(&l, s, 0, 11, &w) && w.word[2] == (0xf0100000u | 2u) && LOW(w) == 9 &&
          HIGH(w) == 11);
    s.min_lod = INFINITY;
    CHECK(words(&l, s, 0, 11, &w) && !LOW(w) && !HIGH(w) &&
          w.word[2] == 0xf0100000u + l.level_offset[11]);
    /* without a level filter the first level alone, whatever MIN_LOD says */
    none.min_lod = 3.0f;
    CHECK(words(&l, none, 1, 11, &w) && w.word[2] == 0xf0100000u + l.level_offset[1] && !LOW(w) &&
          !HIGH(w));
    /* A level off a word boundary, and a cube's, is named from one before it. */
    l = layout(D2, U8, 100, 60, 1, 6);
    CHECK(l.level_offset[6] == 9891 && words(&l, none, 6, 6, &w) &&
          (w.word[2] & ~3u) == 0xf0100000u + 9888u && LOW(w) == 1 && HIGH(w) == 1 &&
          (w.word[1] & 0xffffffu) == (2u << 12));
    s.min_lod = 0;
    l = layout(D2, U8, 200, 60, 1, 7);
    CHECK((l.level_offset[6] & 3u) && !(l.level_offset[5] & 3u) && words(&l, s, 5, 7, &w));
    l = layout(D2, U8, 1500, 1, 1, 10);
    CHECK((l.level_offset[2] & 3u) && !words(&l, s, 2, 10, &w));
    l = layout(CUBE, BGRA, 12, 12, 1, 3);
    CHECK(words(&l, none, 2, 2, &w) && w.word[2] == 0xf0100000u && LOW(w) == 2 && HIGH(w) == 2 &&
          (w.word[1] & 0xffffffu) == (11u << 12 | 11u));
    CHECK(!words(&l, s, 1, 3, &w));
}

static void bias(void)
{
    static const struct {
        float bias;
        uint32_t field;
    } cases[] = {{0, 127},     {1.0f, 135},  {-1.0f, 119}, {0.0625f, 128}, {-15.875f, 0},
                 {-100.0f, 0}, {16.0f, 255}, {1e30f, 255}, {NAN, 127},     {-0.05f, 127}};
    const struct sgx535_texture_layout l = layout(D2, BGRA, 64, 64, 1, 6);
    struct sgx_texture_words w;
    for (uint32_t i = 0; i < COUNT(cases); i++) {
        struct sgx535_texture_sampler s = repeat;
        s.lod_bias = cases[i].bias;
        CHECK(words(&l, s, 0, 6, &w) &&
              ((w.word[0] >> 21 & 63u) | (w.word[3] >> 11 & 3u) << 6) == cases[i].field);
        CHECK((w.word[0] & ~(63u << 21)) == 0x000c1600u);
    }
}

/* What a program that filters or decodes by itself makes of word 0: a pitch stays. */
static void own_reads(void)
{
    struct sgx535_texture_layout l;
    struct sgx535_texture_sampler s = repeat;
    struct sgx_texture_words w;
    CHECK(sgx545_texture_layout_pitched(&l, BGRA, 60, 60, 0x7ffcu) == SGX535_TEXTURE_OK);
    CHECK(words(&l, s, 0, 0, &w) && (w.word[0] >> 12 & 3u) == SGX535_FILTER_LINEAR);
    CHECK(sgx535_texture_word0_level0(&w) == (w.word[0] & ~0x3000u));
    CHECK(sgx535_texture_word0_decoded(&w, false) == (w.word[0] & ~0x3000u));
    CHECK(sgx535_texture_word0_decoded(&w, true) == w.word[0]);
    CHECK(!sgx535_texture_rows_bias(&w));
    l = layout(D2, BGRA, 64, 64, 1, 6);
    CHECK(words(&l, s, 0, 6, &w));
    CHECK(sgx535_texture_word0_level0(&w) == (w.word[0] & ~0x1e3e00u));
    CHECK(sgx535_texture_word0_decoded(&w, false) == (w.word[0] & ~0x3c00u));
}

static void refusals(void)
{
    struct sgx535_texture_layout l;
    struct sgx535_texture_sampler s = repeat;
    struct sgx_texture_words w;
    const struct sgx535_texture_view view = {0, 0, 0};
    /* an SGX535's layout is none of this core's, and rows of blocks are none at all */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 64, 64, 1,
                                     0, false) == SGX535_TEXTURE_OK);
    CHECK(!words(&l, s, 0, 0, &w));
    CHECK(sgx545_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_DXT1, 64, 64, 1, 0,
                                     true) != SGX535_TEXTURE_OK);
    CHECK(sgx545_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8, 12, 13, 1, 0,
                                     false) != SGX535_TEXTURE_OK);
    l = layout(D2, BGRA, 64, 64, 1, 6);
    CHECK(sgx545_texture_words(&l, &s, &view, 0xf0100002u, &w) != SGX535_TEXTURE_OK);
    CHECK(!words(&l, s, 7, 7, &w));
    s.srgb = 1;
    CHECK(!words(&l, s, 0, 6, &w));
}

int main(void)
{
    level_starts();
    texels();
    word_values();
    rows();
    levels();
    bias();
    own_reads();
    refusals();
    puts("sgx545 texture: OK");
    return 0;
}
