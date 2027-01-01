// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The texture words (src/raster/sgx535_texture_words.c) against EMGD-form
 * texture vectors (docs/re/findings/fragment-state-and-textures.md#textures), with GL
 * behavior selected where EMGD departs from it. CPU only. */
#include "sgx535_texture_words.h"
#include <math.h>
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

#define BASE UINT32_C(0x60340000)

struct texture {
    uint8_t target, format;
    uint16_t width, height, depth;
    uint8_t last, stride;
};
struct expected {
    const char *name;
    struct texture texture;
    struct sgx535_texture_sampler sampler;
    struct sgx535_texture_view view;
    uint32_t words[2], offset;
};

#define T2D(f, w, h, last) {SGX535_TEXTURE_2D, SGX535_TEXEL_##f, w, h, 1, last, 0}
#define W(s, t, r) {SGX535_WRAP_##s, SGX535_WRAP_##t, SGX535_WRAP_##r}
#define EDGE W(CLAMP_TO_EDGE, CLAMP_TO_EDGE, REPEAT)
#define REP W(REPEAT, REPEAT, REPEAT)
#define N SGX535_FILTER_NEAREST
#define L SGX535_FILTER_LINEAR
#define MIP(m) SGX535_MIP_##m
/* A sampler: wraps, min and mag filters, mip filter, then one more field. */
#define S(w, mn, mg, mp) {.wrap = w, .min_filter = mn, .mag_filter = mg, .mip_filter = mp}
#define SX(w, mn, mg, mp, field, value)                                                            \
    {.wrap = w, .min_filter = mn, .mag_filter = mg, .mip_filter = mp, .field = value}

static const struct expected cases[] = {
    /* formats: one level, CLAMP_TO_EDGE, NEAREST */
    {"rgba8",
     T2D(R8G8B8A8_UNORM, 32, 32, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0090, 0x0c050005},
     0},
    {"rgb565",
     T2D(B5G6R5_UNORM, 32, 32, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0090, 0x05050005},
     0},
    {"rgba4444",
     T2D(B4G4R4A4_UNORM, 16, 16, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0090, 0x02040004},
     0},
    {"rgba5551",
     T2D(B5G5R5A1_UNORM, 32, 32, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0090, 0x04050005},
     0},
    {"l8", T2D(U8, 16, 16, 0), S(EDGE, N, N, MIP(NONE)), {0, 0, 0}, {0x43fe0090, 0x00040004}, 0},
    {"la88",
     T2D(U8U8, 32, 32, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 0},
     {0x43fe0090, 0x07050005},
     0},
    {"rgba16f plane 1",
     T2D(R16G16B16A16_FLOAT, 32, 32, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 1},
     {0x03fe0090, 0x11050005},
     0x1000},
    {"rgba32f plane 3",
     T2D(R32G32B32A32_FLOAT, 32, 32, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 3},
     {0x03fe0090, 0x12050005},
     0x3000},
    {"srgb8a8",
     T2D(R8G8B8A8_UNORM, 32, 32, 0),
     SX(EDGE, N, N, MIP(NONE), srgb, 1),
     {0, 0, 0},
     {0x0bfe0090, 0x0c050005},
     0},
    {"dxt1",
     T2D(DXT1, 32, 32, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0090, 0x14050005},
     0},
    {"dxt5",
     T2D(DXT5, 32, 32, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0090, 0x16050005},
     0},
    {"dxt1-cube-16",
     {SGX535_TEXTURE_CUBE, SGX535_TEXEL_DXT1, 16, 16, 1, 4, 0},
     S(EDGE, N, N, MIP(NEAREST)),
     {0, 4, 0},
     {0x03ea0090, 0x54040004},
     0},
    {"dxt5-cube-16",
     {SGX535_TEXTURE_CUBE, SGX535_TEXEL_DXT5, 16, 16, 1, 4, 0},
     S(EDGE, N, N, MIP(NEAREST)),
     {0, 4, 0},
     {0x03ea0090, 0x56040004},
     0},
    /* filters: a 64x64 chain, REPEAT */
    {"mag-linear",
     T2D(R8G8B8A8_UNORM, 64, 64, 6),
     S(REP, L, L, MIP(NONE)),
     {0, 6, 0},
     {0x03e01400, 0x0c060006},
     0},
    {"nearest-mipmap-linear",
     T2D(R8G8B8A8_UNORM, 64, 64, 6),
     S(REP, N, N, MIP(LINEAR)),
     {0, 6, 0},
     {0x03ee0200, 0x0c060006},
     0},
    {"linear-mipmap-linear",
     T2D(R8G8B8A8_UNORM, 64, 64, 6),
     S(REP, L, L, MIP(LINEAR)),
     {0, 6, 0},
     {0x03ee1600, 0x0c060006},
     0},
    {"anisotropic-4",
     T2D(R8G8B8A8_UNORM, 64, 64, 6),
     SX(REP, L, L, MIP(LINEAR), max_anisotropy, 4),
     {0, 6, 0},
     {0x03eeaa00, 0x0c060006},
     0},
    /* EMGD copies levels 3-6 into their own allocation; ours names level 3 */
    {"min-lod-3",
     T2D(R8G8B8A8_UNORM, 64, 64, 6),
     SX(REP, N, N, MIP(NEAREST), min_lod, 3),
     {0, 6, 0},
     {0x03e80000, 0x0c030003},
     0x5400},
    /* GL: levels 1 and 2 are one level apart (EMGD 03e40000: MAX_LEVEL 2 itself) */
    {"base-1-max-2",
     T2D(R8G8B8A8_UNORM, 64, 64, 6),
     S(REP, N, N, MIP(NEAREST)),
     {1, 2, 0},
     {0x03e20000, 0x0c050005},
     0x4000},
    {"env-lod-bias-1",
     T2D(R8G8B8A8_UNORM, 64, 64, 6),
     SX(REP, N, N, MIP(NEAREST), lod_bias, 1),
     {0, 6, 0},
     {0x04ee0000, 0x0c060006},
     0},
    {"mag-nearest-mipmapped",
     T2D(R8G8B8A8_UNORM, 64, 64, 6),
     S(REP, L, N, MIP(NEAREST)),
     {0, 6, 0},
     {0x03ee0400, 0x0c060006},
     0},
    /* wrap: 32x32 */
    {"repeat",
     T2D(R8G8B8A8_UNORM, 32, 32, 0),
     S(REP, N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0000, 0x0c050005},
     0},
    {"mirrored",
     T2D(R8G8B8A8_UNORM, 32, 32, 0),
     S(W(MIRRORED_REPEAT, MIRRORED_REPEAT, REPEAT), N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0048, 0x0c050005},
     0},
    {"repeat-s-edge-t",
     T2D(R8G8B8A8_UNORM, 32, 32, 0),
     S(W(REPEAT, CLAMP_TO_EDGE, REPEAT), N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0010, 0x0c050005},
     0},
    /* mips */
    {"64x16",
     T2D(R8G8B8A8_UNORM, 64, 16, 6),
     S(REP, N, N, MIP(NEAREST)),
     {0, 6, 0},
     {0x03ee0000, 0x0c060004},
     0},
    {"128x128-max-level-2",
     T2D(R8G8B8A8_UNORM, 128, 128, 7),
     S(REP, N, N, MIP(NEAREST)),
     {0, 2, 0},
     {0x03e40000, 0x0c070007},
     0},
    {"256x8",
     T2D(R8G8B8A8_UNORM, 256, 8, 8),
     S(REP, N, N, MIP(NEAREST)),
     {0, 8, 0},
     {0x03f20000, 0x0c080003},
     0},
    /* npot: stride surfaces */
    {"100x60",
     T2D(R8G8B8A8_UNORM, 100, 60, 0),
     S(EDGE, N, N, MIP(NONE)),
     {0, 0, 0},
     {0x03fe0090, 0x6c06303b},
     0},
    {"100x60-linear",
     T2D(R8G8B8A8_UNORM, 100, 60, 0),
     S(EDGE, L, L, MIP(NONE)),
     {0, 0, 0},
     {0x03fe1490, 0x6c06303b},
     0},
    /* cube, volume */
    {"cube",
     {SGX535_TEXTURE_CUBE, SGX535_TEXEL_R8G8B8A8_UNORM, 16, 16, 1, 0, 0},
     S(EDGE, N, L, MIP(NONE)),
     {0, 0, 0},
     {0x03fe1090, 0x4c040004},
     0},
    /* a cube of side 15 is stored as the 16x16 one: its size field is log2 */
    {"cube-npot",
     {SGX535_TEXTURE_CUBE, SGX535_TEXEL_R8G8B8A8_UNORM, 15, 15, 1, 0, 0},
     S(EDGE, N, L, MIP(NONE)),
     {0, 0, 0},
     {0x03fe1090, 0x4c040004},
     0},
    {"volume",
     {SGX535_TEXTURE_3D, SGX535_TEXEL_R8G8B8A8_UNORM, 16, 16, 16, 4, 0},
     S(REP, N, N, MIP(NEAREST)),
     {0, 4, 0},
     {0x03ea0000, 0x2c044004},
     0},
    {"volume-clamp-r",
     {SGX535_TEXTURE_3D, SGX535_TEXEL_R8G8B8A8_UNORM, 16, 16, 16, 4, 0},
     S(W(CLAMP_TO_EDGE, CLAMP_TO_EDGE, CLAMP_TO_EDGE), N, N, MIP(NEAREST)),
     {0, 4, 0},
     {0x03ea0092, 0x2c044004},
     0},
};

static enum sgx535_texture_status words_of(const struct texture *t,
                                           const struct sgx535_texture_sampler *s,
                                           const struct sgx535_texture_view *v,
                                           struct sgx_texture_words *w)
{
    struct sgx535_texture_layout layout;
    CHECK(sgx535_texture_layout_init(&layout, (enum sgx535_texture_target)t->target,
                                     (enum sgx535_texel_format)t->format, t->width, t->height,
                                     t->depth, t->last, t->stride) == SGX535_TEXTURE_OK);
    return sgx535_texture_words(&layout, s, v, BASE, w);
}

static void check_vectors(const struct expected *list, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        const struct expected *c = &list[i];
        struct sgx_texture_words w = {.word = {[3] = 1}};
        CHECK(words_of(&c->texture, &c->sampler, &c->view, &w) == SGX535_TEXTURE_OK);
        if (w.word[0] != c->words[0] || w.word[1] != c->words[1] || w.word[2] != BASE + c->offset)
            fprintf(stderr, "%s: %08x %08x %08x\n", c->name, w.word[0], w.word[1], w.word[2]);
        CHECK(w.word[0] == c->words[0] && w.word[1] == c->words[1] &&
              w.word[2] == BASE + c->offset && !w.word[3]);
    }
}

static void emgd_words(void)
{
    check_vectors(cases, sizeof(cases) / sizeof(cases[0]));
}

static void refusals(void)
{
    static const struct texture
        chain = T2D(R8G8B8A8_UNORM, 64, 64, 6),
        one = T2D(R8G8B8A8_UNORM, 32, 32, 0), npot = T2D(R8G8B8A8_UNORM, 100, 60, 6),
        cube = {SGX535_TEXTURE_CUBE, SGX535_TEXEL_R8G8B8A8_UNORM, 16, 16, 1, 4, 0},
        planes = T2D(R16G16B16A16_FLOAT, 32, 32, 0);
    const struct sgx535_texture_sampler plain = S(EDGE, N, N, MIP(NONE)),
                                        no_mode = {.wrap = {SGX535_WRAP_CLAMP_TO_EDGE + 1}},
                                        aniso = SX(EDGE, L, L, MIP(LINEAR), max_anisotropy, 32);
    struct sgx535_texture_layout layout;
    struct sgx_texture_words w;
    CHECK(words_of(&chain, &plain, &(struct sgx535_texture_view){3, 2, 0}, &w) !=
          SGX535_TEXTURE_OK);
    CHECK(words_of(&planes, &plain, &(struct sgx535_texture_view){0, 0, 2}, &w) !=
          SGX535_TEXTURE_OK);
    CHECK(words_of(&cube, &plain, &(struct sgx535_texture_view){1, 4, 0}, &w) != SGX535_TEXTURE_OK);
    CHECK(words_of(&npot, &plain, &(struct sgx535_texture_view){0, 6, 0}, &w) != SGX535_TEXTURE_OK);
    CHECK(words_of(&chain, &aniso, &(struct sgx535_texture_view){0, 6, 0}, &w) !=
          SGX535_TEXTURE_OK);
    /* a wrap that has no address mode */
    CHECK(words_of(&one, &no_mode, &(struct sgx535_texture_view){0, 0, 0}, &w) ==
          SGX535_TEXTURE_INVALID);
    /* one level of a stride chain is a surface */
    CHECK(words_of(&npot, &plain, &(struct sgx535_texture_view){2, 2, 0}, &w) ==
              SGX535_TEXTURE_OK &&
          w.word[0] == 0x03fe0090 && w.word[1] == (0x6c000000u | 24u << 12 | 14u));
    CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_R8G8B8A8_UNORM, 32,
                                     32, 1, 0, false) == SGX535_TEXTURE_OK);
    CHECK(sgx535_texture_words(&layout, &plain, &(struct sgx535_texture_view){0, 0, 0}, 2, &w) !=
          SGX535_TEXTURE_OK);
    CHECK(sgx535_texture_words(NULL, &plain, &(struct sgx535_texture_view){0, 0, 0}, 0, &w) !=
          SGX535_TEXTURE_OK);
}

/* The words of a cube of a side N that is not a power of two are those of the cube of the next
 * power of two P, whatever the view's levels: a padded cube has no words of its own. */
static void padded_cube_words(void)
{
    static const struct {
        uint16_t n, p;
        uint8_t last;
    } cubes[] = {{15, 16, 0}, {15, 16, 3}, {21, 32, 0}, {21, 32, 4},
                 {50, 64, 0}, {50, 64, 5}, {63, 64, 5}};
    const struct sgx535_texture_sampler one = S(EDGE, N, L, MIP(NONE)),
                                        chain = S(EDGE, L, L, MIP(NEAREST));
    for (unsigned i = 0; i < sizeof(cubes) / sizeof(cubes[0]); i++) {
        const struct texture padded = {SGX535_TEXTURE_CUBE,
                                       SGX535_TEXEL_R8G8B8A8_UNORM,
                                       cubes[i].n,
                                       cubes[i].n,
                                       1,
                                       cubes[i].last,
                                       0},
                             pot = {SGX535_TEXTURE_CUBE,
                                    SGX535_TEXEL_R8G8B8A8_UNORM,
                                    cubes[i].p,
                                    cubes[i].p,
                                    1,
                                    cubes[i].last,
                                    0};
        const struct sgx535_texture_sampler *s = cubes[i].last ? &chain : &one;
        const struct sgx535_texture_view v = {0, cubes[i].last, 0};
        struct sgx_texture_words a, b;
        CHECK(words_of(&padded, s, &v, &a) == SGX535_TEXTURE_OK);
        CHECK(words_of(&pot, s, &v, &b) == SGX535_TEXTURE_OK);
        CHECK(!memcmp(&a, &b, sizeof(a)) && a.word[2] == BASE);
        CHECK((a.word[1] >> 16 & 15u) == (a.word[1] & 15u) &&
              1u << (a.word[1] & 15u) == cubes[i].p);
    }
}

/* LOD state past any texture's (finite floats GL passes unclamped): the
 * conversions are bounded first, so each equals the largest in range. */
static void lod_bounds(void)
{
    static const struct texture chain = T2D(R8G8B8A8_UNORM, 64, 64, 6);
    struct sgx535_texture_sampler far = S(EDGE, N, N, MIP(NEAREST)), near = far;
    struct sgx_texture_words w, v;
    far.min_lod = 1.0e30f, near.min_lod = 6.0f;
    CHECK(words_of(&chain, &far, &(struct sgx535_texture_view){0, 6, 0}, &w) == SGX535_TEXTURE_OK);
    CHECK(words_of(&chain, &near, &(struct sgx535_texture_view){0, 6, 0}, &v) == SGX535_TEXTURE_OK);
    CHECK(!memcmp(&w, &v, sizeof(w)));
    /* a first level near the integer's end with a rebase: refused, no wrap */
    CHECK(words_of(&chain, &near, &(struct sgx535_texture_view){UINT32_MAX - 2u, 6, 0}, &w) !=
          SGX535_TEXTURE_OK);
    far.min_lod = near.min_lod = 0.0f;
    far.lod_bias = 1.0e30f, near.lod_bias = 4.0f;
    CHECK(words_of(&chain, &far, &(struct sgx535_texture_view){0, 6, 0}, &w) == SGX535_TEXTURE_OK);
    CHECK(words_of(&chain, &near, &(struct sgx535_texture_view){0, 6, 0}, &v) == SGX535_TEXTURE_OK);
    CHECK(!memcmp(&w, &v, sizeof(w)) && (w.word[0] >> 21 & 63u) == 63u);
    far.lod_bias = -1.0e30f, near.lod_bias = -3.875f;
    CHECK(words_of(&chain, &far, &(struct sgx535_texture_view){0, 6, 0}, &w) == SGX535_TEXTURE_OK);
    CHECK(words_of(&chain, &near, &(struct sgx535_texture_view){0, 6, 0}, &v) == SGX535_TEXTURE_OK);
    CHECK(!memcmp(&w, &v, sizeof(w)) && !(w.word[0] >> 21 & 63u));
    far.lod_bias = NAN, near.lod_bias = 0.0f;
    CHECK(words_of(&chain, &far, &(struct sgx535_texture_view){0, 6, 0}, &w) == SGX535_TEXTURE_OK);
    CHECK(words_of(&chain, &near, &(struct sgx535_texture_view){0, 6, 0}, &v) == SGX535_TEXTURE_OK);
    CHECK(!memcmp(&w, &v, sizeof(w)));
}

/* MIPMAPCLAMP (DOUTT0 20:17) is the highest level the unit samples,
 * inclusive, counted from the first (EMGD 1.8 captures, docs/re/findings/fragment-state-and-textures.md);
 * a chain sampled to its end takes its level count. A 32x32 R5G6B5 chain of six levels: the
 * view a fractional MAX_LOD of 1.5 keeps under LINEAR mip filtering (levels 0-1) caps at 1, so
 * its blend toward level 2 needs the full view (cap 6) that the fractional colour LOD form adds;
 * the view NEAREST_MIPMAP_NEAREST keeps under MAX_LOD 1.6 (levels 0-2) caps at 2, level 2
 * readable; a view from level 1 and a MIN_LOD rebase count from their first level. */
static void fractional_lod_caps(void)
{
    static const struct texture chain = T2D(B5G6R5_UNORM, 32, 32, 5);
    const struct sgx535_texture_sampler linear = S(EDGE, N, N, MIP(LINEAR)),
                                        nearest = S(EDGE, N, N, MIP(NEAREST));
    struct sgx535_texture_sampler rebased = nearest;
    struct sgx_texture_words w;
    rebased.min_lod = 1.6f;
    CHECK(words_of(&chain, &linear, &(struct sgx535_texture_view){0, 1, 0}, &w) ==
          SGX535_TEXTURE_OK);
    CHECK((w.word[0] >> 17 & 15u) == 1u && (w.word[0] >> 9 & 1u) && (w.word[1] >> 24 & 31u) == 5u &&
          w.word[2] == BASE);
    CHECK(words_of(&chain, &linear, &(struct sgx535_texture_view){0, 5, 0}, &w) ==
          SGX535_TEXTURE_OK);
    CHECK((w.word[0] >> 17 & 15u) == 6u && (w.word[0] >> 9 & 1u) && w.word[2] == BASE);
    CHECK(words_of(&chain, &nearest, &(struct sgx535_texture_view){0, 2, 0}, &w) ==
          SGX535_TEXTURE_OK);
    CHECK((w.word[0] >> 17 & 15u) == 2u && !(w.word[0] >> 9 & 1u) && w.word[2] == BASE);
    CHECK(words_of(&chain, &nearest, &(struct sgx535_texture_view){0, 1, 0}, &w) ==
          SGX535_TEXTURE_OK);
    CHECK((w.word[0] >> 17 & 15u) == 1u);
    CHECK(words_of(&chain, &nearest, &(struct sgx535_texture_view){1, 2, 0}, &w) ==
          SGX535_TEXTURE_OK);
    CHECK((w.word[0] >> 17 & 15u) == 1u && w.word[2] != BASE);
    CHECK(words_of(&chain, &rebased, &(struct sgx535_texture_view){0, 2, 0}, &w) ==
          SGX535_TEXTURE_OK);
    CHECK((w.word[0] >> 17 & 15u) == 1u && w.word[2] != BASE);
}

/* The level (its fraction under LINEAR mip filtering) that the unit reads at LOD by words W of a
 * chain of LAST + 1 levels at BASE: it adds the bias, takes 0 for less and MIPMAPCLAMP for more,
 * and counts from the words' first level. */
static float unit_level(const struct sgx535_texture_layout *layout,
                        const struct sgx_texture_words *w, float lod, uint32_t last)
{
    uint32_t first = 0;
    while (first < last && BASE + sgx535_texture_offset(layout, 0, 0, first) != w->word[2])
        first++;
    float level = lod + ((float)(w->word[0] >> 21 & 63u) - 31.0f) / 8.0f;
    level = fmaxf(level, 0.0f), level = fminf(level, (float)(w->word[0] >> 17 & 15u));
    if (!(w->word[0] >> 9 & 1u))
        level = level > 0.5f ? ceilf(level - 0.5f) : 0.0f;
    return fminf((float)first + level, (float)last);
}

/* An explicit LOD reads GL's level (GL 2.1 3.8.8) under every whole LOD clamp, base and maximum
 * level of a 32x32 chain, with biases past the field's ends: MIN_LOD's whole part moves the words'
 * first level, so the word of such a read takes it off the bias, and is refused where the field has
 * no such bias and more than one level is left. From MIN_LOD 1 on every read is a minified one. */
static void explicit_words(void)
{
    static const struct texture chain = T2D(R8G8B8A8_UNORM, 32, 32, 5);
    struct sgx535_texture_layout layout;
    unsigned read = 0, refused = 0;
    CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, chain.format, 32, 32, 1, 5,
                                     false) == SGX535_TEXTURE_OK);
    for (uint32_t base = 0; base < 6; base++)
        for (uint32_t max_level = base; max_level < 6; max_level++)
            for (uint32_t min = 0; min < 6; min++)
                for (uint32_t max = min; max < 6; max++)
                    for (int bias = -31; bias <= 31; bias++)
                        for (unsigned linear = 0; linear < 2; linear++) {
                            struct sgx535_texture_sampler s = S(EDGE, N, L, MIP(NEAREST));
                            const struct sgx535_texture_view view = {
                                base, base + max < max_level ? base + max : max_level, 0};
                            const uint32_t left =
                                base + min < view.last_level ? view.last_level - base - min : 0u;
                            struct sgx_texture_words w;
                            s.min_lod = (float)min, s.lod_bias = (float)bias / 8.0f;
                            s.mip_filter = linear ? SGX535_MIP_LINEAR : SGX535_MIP_NEAREST;
                            CHECK(words_of(&chain, &s, &view, &w) == SGX535_TEXTURE_OK);
                            const uint32_t rebase = sgx535_texture_rebase(&layout, &s, &view);
                            CHECK(rebase == (left ? min : 0u));
                            const bool taken = sgx535_texture_word0_explicit(&w.word[0], rebase, 0);
                            CHECK(taken == (!left || bias - 8 * (int)min >= -31));
                            CHECK((w.word[0] >> 10 & 3u) == 0u &&
                                  (w.word[0] >> 12 & 3u) == (min ? 0u : 1u));
                            refused += !taken;
                            /* a quarter past the eighths, so that no level is a tie */
                            for (int k = -12; taken && k <= 28; k++) {
                                const float lod = (float)k / 4.0f + 1.0f / 32.0f;
                                float want = fmaxf(lod + s.lod_bias, (float)min);
                                want = fminf(want, (float)max);
                                if (!linear)
                                    want = want > 0.5f ? ceilf(want - 0.5f) : 0.0f;
                                want = fminf((float)base + want, (float)max_level);
                                CHECK(unit_level(&layout, &w, lod, 5) == want);
                                read++;
                            }
                        }
    CHECK(read && refused);
    printf("explicit words: %u reads, %u words refused\n", read, refused);
}

/* The filter of the unit for a read at LOD of a texture in rows, whose sides it takes for the next
 * powers of two (measured on GMA 500 and 600): the minification's above 0. */
static uint32_t rows_filter(const struct sgx_texture_words *w, float lod)
{
    float most = 0.0f;
    for (unsigned axis = 0; axis < 2; axis++) {
        const float side = (float)((w->word[1] >> (axis ? 0 : 12) & 0xfffu) + 1u);
        most = fmaxf(most, ceilf(log2f(side)) - log2f(side));
    }
    lod += most + ((float)(w->word[0] >> 21 & 63u) - 31.0f) / 8.0f;
    return lod > 0.0f ? w->word[0] >> 10 & 3u : w->word[0] >> 12 & 3u;
}

/* One level in rows under two filters: at LOD 0, where a window is drawn at its own size, the
 * read is NEAREST, and the filters change within an eighth of it. An explicit LOD gets the whole
 * bias back. Equal filters and the twiddled layout keep their words. */
static void rows_bias(void)
{
    static const uint16_t sides[] = {1,    2,    3,    20,   34,   60,   64,   65,   129,
                                     256,  480,  600,  768,  800,  899,  900,  1023, 1024,
                                     1025, 1080, 1280, 1366, 1600, 1920, 2047, 2048};
    const unsigned count = sizeof(sides) / sizeof(sides[0]);
    const struct sgx535_texture_view one = {0, 0, 0};
    unsigned moved = 0, ended = 0;
    for (unsigned i = 0; i < count * count; i++)
        for (unsigned filters = 0; filters < 4; filters++)
            for (int bias = -31; bias <= 31; bias += 31) {
                struct texture t = T2D(B8G8R8A8_UNORM, sides[i / count], sides[i % count], 0);
                struct sgx535_texture_sampler s = S(EDGE, N, N, MIP(NONE));
                struct sgx_texture_words w, given;
                t.stride = 1;
                s.min_filter = filters & 1u ? L : N, s.mag_filter = filters & 2u ? L : N;
                s.lod_bias = (float)bias / 8.0f;
                CHECK(words_of(&t, &s, &one, &w) == SGX535_TEXTURE_OK);
                given = w;
                const uint32_t taken = sgx535_texture_rows_bias(&w);
                CHECK(taken <= 8u &&
                      (given.word[0] >> 21 & 63u) - (w.word[0] >> 21 & 63u) == taken);
                CHECK(!((given.word[0] ^ w.word[0]) & ~(UINT32_C(63) << 21)) &&
                      given.word[1] == w.word[1] && given.word[2] == w.word[2]);
                if (s.min_filter == s.mag_filter)
                    CHECK(!taken);
                else if (!bias) {
                    const bool pot = !(t.width & (t.width - 1u)) && !(t.height & (t.height - 1u));
                    CHECK(rows_filter(&w, 0.0f) == (pot ? s.mag_filter : N));
                    CHECK(rows_filter(&w, 0.126f) == s.min_filter &&
                          rows_filter(&w, -0.126f) == s.mag_filter);
                    moved += taken != 0;
                }
                ended += bias == -31 && s.min_filter != s.mag_filter && !taken;
                CHECK(sgx535_texture_word0_explicit(&w.word[0], 0, taken) &&
                      w.word[0] == given.word[0]);
            }
    CHECK(moved && ended);
    const struct texture twiddled = T2D(B8G8R8A8_UNORM, 64, 64, 0);
    const struct sgx535_texture_sampler s = S(EDGE, L, N, MIP(NONE));
    struct sgx_texture_words w;
    CHECK(words_of(&twiddled, &s, &one, &w) == SGX535_TEXTURE_OK && !sgx535_texture_rows_bias(&w));
    printf("two filters over rows: %u biases moved, %u at the field's end\n", moved, ended);
}

/* A 256x256 sRGB DXT1 chain under min NEAREST_MIPMAP_NEAREST, mag LINEAR
 * (the level chosen by the texture unit): level 0's magnifying words. */
static void level0_words(void)
{
    const struct texture chain = T2D(DXT1, 256, 256, 8);
    const struct sgx535_texture_sampler s = {
        .wrap = {SGX535_WRAP_REPEAT, SGX535_WRAP_REPEAT, SGX535_WRAP_REPEAT},
        .min_filter = SGX535_FILTER_NEAREST,
        .mag_filter = SGX535_FILTER_LINEAR,
        .mip_filter = SGX535_MIP_NEAREST,
        .srgb = 1};
    struct sgx_texture_words w;
    uint32_t word0;
    CHECK(words_of(&chain, &s, &(struct sgx535_texture_view){0, 8, 0}, &w) == SGX535_TEXTURE_OK);
    /* the implicit read's: nine levels, GAMMA and mag LINEAR until USE clears them */
    CHECK((w.word[0] >> 17 & 15u) == 9u && (w.word[0] >> 27 & 1u) && (w.word[0] >> 12 & 3u) == 1u);
    word0 = sgx535_texture_word0_level0(&w);
    CHECK(!(word0 >> 27 & 1u) && !(word0 >> 9 & 31u) && !(word0 >> 17 & 15u));
    CHECK((word0 >> 21 & 63u) == 31u && (word0 & 511u) == (w.word[0] & 511u));
    /* nothing else moves: only the bits the prediction lists */
    CHECK((word0 ^ w.word[0]) ==
          (w.word[0] & (UINT32_C(1) << 27 | UINT32_C(15) << 17 | UINT32_C(31) << 9)));
    /* word 1: DXT, 256 in log2; word 2: level 0 at the address */
    CHECK((w.word[1] & 0xffffu) == 8u && (w.word[1] >> 16 & 15u) == 8u);
    CHECK(w.word[2] == BASE);
    printf("level0 words %08x %08x %08x from %08x\n", word0, w.word[1], w.word[2], w.word[0]);
}

/* A 257x277 RGBA8 stride chain whose level the USE chooses:
 * each level on its own: word 0 without a filter or GAMMA and a clamp of 15; word 1
 * STRIDE with the level's sizes; word 2 at the level's offset, its rows inside. */
static void stride_level_words(void)
{
    struct sgx535_texture_layout l;
    const struct sgx535_texture_sampler s = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE},
        .min_filter = SGX535_FILTER_NEAREST,
        .mag_filter = SGX535_FILTER_NEAREST,
        .mip_filter = SGX535_MIP_NONE};
    struct sgx_texture_words w;
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 257, 277,
                                     1, 8, true) == SGX535_TEXTURE_OK);
    CHECK(l.levels == 9 && l.type == SGX535_TEXTYPE_STRIDE);
    for (uint32_t k = 0; k < l.levels; k++) {
        const uint32_t lw = 257u >> k ? 257u >> k : 1u, lh = 277u >> k ? 277u >> k : 1u;
        const uint32_t offset = l.level_offset[k];
        CHECK(sgx535_texture_words(&l, &s, &(struct sgx535_texture_view){k, k, 0}, BASE, &w) ==
              SGX535_TEXTURE_OK);
        CHECK((w.word[0] >> 17 & 15u) == 15u && !(w.word[0] >> 27 & 1u) && !(w.word[0] >> 9 & 31u));
        CHECK(w.word[1] >> 29 == SGX535_TEXTYPE_STRIDE && (w.word[1] >> 12 & 0xfffu) == lw - 1u &&
              (w.word[1] & 0xfffu) == lh - 1u);
        CHECK(w.word[2] == BASE + offset && !(offset & 3u));
        CHECK(l.level_pitch[k] == ((lw + 31u) & ~31u) * 4u);
        CHECK(offset + l.level_pitch[k] * lh <= l.size);
        printf("stride level %u %ux%u words %08x %08x %08x\n", k, lw, lh, w.word[0], w.word[1],
               w.word[2]);
    }
    /* across levels stays refused: the type has no chain */
    CHECK(sgx535_texture_words(&l, &s, &(struct sgx535_texture_view){0, 8, 0}, BASE, &w) ==
          SGX535_TEXTURE_INVALID);
}

/* The 1x1 last level of a U8 chain whose largest side is its own lies two bytes past a boundary,
 * which DOUTT2 cannot name: its words are those of a 1x1 B8G8R8A8 texture at the boundary below
 * (format 12, no CHANREPLICATE, MIPMAPCLAMP 15, no mip filter), the filters and the bias kept; an
 * sRGB view (GAMMA) of it is refused (SL8 is not covered). An L8 64x16 chain stores 1024, 256,
 * 64, 16, 4, 2 and 1 bytes: level 5 (2x1) at 1364 is aligned, level 6 at 1366 is not. The offset
 * of a vector is that of DOUTT2: two bytes below the level. */
#define T3D(f, w, h, d, last) {SGX535_TEXTURE_3D, SGX535_TEXEL_##f, w, h, d, last, 0}
static const struct expected u8_cases[] = {
    {"l8-64x16-base-6",
     T2D(U8, 64, 16, 6),
     S(EDGE, N, N, MIP(NEAREST)),
     {6, 6, 0},
     {0x03fe0090, 0x0c000000},
     1364},
    {"l8-64x16-min-lod-6",
     T2D(U8, 64, 16, 6),
     SX(EDGE, N, N, MIP(NEAREST), min_lod, 6),
     {0, 6, 0},
     {0x03fe0090, 0x0c000000},
     1364},
    {"l8-64x16-linear-mipmap-linear",
     T2D(U8, 64, 16, 6),
     S(EDGE, L, L, MIP(LINEAR)),
     {6, 6, 0},
     {0x03fe1490, 0x0c000000},
     1364},
    {"l8-64x16-base-6-bias",
     T2D(U8, 64, 16, 6),
     SX(EDGE, N, N, MIP(NEAREST), lod_bias, 1),
     {6, 6, 0},
     {0x04fe0090, 0x0c000000},
     1364},
    /* the aligned level before it keeps U8 and its own size */
    {"l8-64x16-base-5",
     T2D(U8, 64, 16, 6),
     S(EDGE, N, N, MIP(NEAREST)),
     {5, 5, 0},
     {0x43e00090, 0x00010000},
     1364},
    /* an sRGB view of an aligned level keeps U8 and GAMMA (bit 27) */
    {"sl8-64x16-base-5",
     T2D(U8, 64, 16, 6),
     SX(EDGE, N, N, MIP(NEAREST), srgb, 1),
     {5, 5, 0},
     {0x4be00090, 0x00010000},
     1364},
    {"sl8-1x1-single-level",
     T2D(U8, 1, 1, 0),
     SX(EDGE, N, N, MIP(NEAREST), srgb, 1),
     {0, 0, 0},
     {0x4bfe0090, 0x00000000},
     0},
    {"l8-2x1-base-1",
     T2D(U8, 2, 1, 1),
     S(EDGE, N, N, MIP(NEAREST)),
     {1, 1, 0},
     {0x03fe0090, 0x0c000000},
     0},
    {"l8-1x2-base-1",
     T2D(U8, 1, 2, 1),
     S(EDGE, N, N, MIP(NEAREST)),
     {1, 1, 0},
     {0x03fe0090, 0x0c000000},
     0},
    /* 8x2x2: levels 32, 4, 2 and 1 bytes; level 3 at 38 */
    {"l8-8x2x2-base-3",
     T3D(U8, 8, 2, 2, 3),
     S(REP, N, N, MIP(NEAREST)),
     {3, 3, 0},
     {0x03fe0000, 0x2c000000},
     36},
};

/* Only a word-1 format and an offset two bytes past a boundary of a 1x1 U8 level make the rewrite:
 * a layout whose level lies elsewhere is refused, never read at the wrong place. */
static void u8_last_level_refusals(void)
{
    struct sgx535_texture_layout l, m;
    const struct sgx535_texture_sampler s = S(EDGE, N, N, MIP(NEAREST));
    const struct sgx535_texture_view last = {6, 6, 0};
    struct sgx_texture_words w;
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_U8, 64, 16, 1, 6, false) ==
          SGX535_TEXTURE_OK);
    CHECK(l.level_offset[6] == 1366 && l.level_offset[5] == 1364);
    CHECK(sgx535_texture_words(&l, &s, &last, BASE, &w) == SGX535_TEXTURE_OK);
    m = l;
    m.hw_format = SGX535_TEXFORMAT_U88;
    CHECK(sgx535_texture_words(&m, &s, &last, BASE, &w) == SGX535_TEXTURE_INVALID);
    m = l;
    m.level_offset[6] = 1367;
    CHECK(sgx535_texture_words(&m, &s, &last, BASE, &w) == SGX535_TEXTURE_INVALID);
    m.level_offset[6] = 1365;
    CHECK(sgx535_texture_words(&m, &s, &last, BASE, &w) == SGX535_TEXTURE_INVALID);
    m = l;
    m.level_offset[5] = 1366; /* a 2x1 level there */
    CHECK(sgx535_texture_words(&m, &s, &(struct sgx535_texture_view){5, 5, 0}, BASE, &w) ==
          SGX535_TEXTURE_INVALID);
}

/* An sRGB view (GAMMA, bit 27) of the 1x1 last level is refused, SL8 not being covered: by
 * BASE_LEVEL and by the MIN_LOD rebase, under nearest and linear filters, with a bias, in a 64x16,
 * a 2x1, a 1x2 and a volume chain. The same views without sRGB are named as the B8G8R8A8 texel
 * (the vectors above), and the aligned level before the last keeps U8 with GAMMA. */
static void u8_last_level_srgb_refused(void)
{
    static const struct {
        struct texture texture;
        struct sgx535_texture_view view;
    } chains[] = {{T2D(U8, 64, 16, 6), {6, 6, 0}},
                  {T2D(U8, 2, 1, 1), {1, 1, 0}},
                  {T2D(U8, 1, 2, 1), {1, 1, 0}},
                  {T3D(U8, 8, 2, 2, 3), {3, 3, 0}}};
    static const struct sgx535_texture_sampler samplers[] = {
        SX(EDGE, N, N, MIP(NEAREST), srgb, 1), SX(REP, L, L, MIP(LINEAR), srgb, 1),
        SX(EDGE, N, N, MIP(NEAREST), srgb, 2), SX(EDGE, N, N, MIP(NEAREST), lod_bias, 1)};
    unsigned refused = 0;
    for (unsigned c = 0; c < sizeof(chains) / sizeof(chains[0]); c++)
        for (unsigned si = 0; si < sizeof(samplers) / sizeof(samplers[0]); si++) {
            struct sgx535_texture_sampler s = samplers[si];
            struct sgx535_texture_view view = chains[c].view;
            const bool srgb = s.srgb != 0;
            struct sgx_texture_words w;
            /* the bias sampler is no sRGB one: the control that the refusal is GAMMA's */
            CHECK(words_of(&chains[c].texture, &s, &view, &w) ==
                  (srgb ? SGX535_TEXTURE_INVALID : SGX535_TEXTURE_OK));
            refused += srgb;
            /* MIN_LOD rebases the first level to the last */
            s.min_lod = (float)view.last_level;
            view.first_level = 0;
            CHECK(words_of(&chains[c].texture, &s, &view, &w) ==
                  (srgb ? SGX535_TEXTURE_INVALID : SGX535_TEXTURE_OK));
            refused += srgb;
        }
    CHECK(refused == 24u);
}

static unsigned log2_of(uint32_t v)
{
    unsigned n = 0;
    while (v > 1u)
        v >>= 1, n++;
    return n;
}

/* The largest side is the only one: the last two levels are then a 2x1x1 and a 1x1x1 (a tie ends
 * at a level of four texels or more), the case of the rewrite for one-byte texels. */
static bool unique_largest(uint32_t w, uint32_t h, uint32_t d)
{
    const uint32_t m = w > h ? (w > d ? w : d) : (h > d ? h : d);
    return (w == m) + (h == m) + (d == m) == 1;
}

/* One shape and format, every single-level view and the MIN_LOD rebase to that level, under two
 * samplers: DOUTT2 is on a boundary; a U8 chain's 1x1 last level off one has the words above,
 * every other view its ordinary words (format, sizes, offset). Returns the views rewritten. */
static unsigned aligned_views(enum sgx535_texture_target target, enum sgx535_texel_format format,
                              uint32_t w, uint32_t h, uint32_t d)
{
    static const struct sgx535_texture_sampler samplers[] = {S(REP, N, N, MIP(NEAREST)),
                                                             S(REP, L, L, MIP(LINEAR))};
    const uint32_t type = target == SGX535_TEXTURE_3D ? 1u : 0u;
    const uint32_t largest = w > h ? (w > d ? w : d) : (h > d ? h : d);
    const bool replicate = format == SGX535_TEXEL_U8 || format == SGX535_TEXEL_U8U8;
    unsigned rewritten = 0;
    struct sgx535_texture_layout l;
    CHECK(sgx535_texture_layout_init(&l, target, format, w, h, d, log2_of(largest), false) ==
          SGX535_TEXTURE_OK);
    for (unsigned si = 0; si < 2; si++) {
        const uint32_t filters = si ? UINT32_C(0x1400) : 0u, mip = si ? UINT32_C(0x200) : 0u;
        struct sgx535_texture_sampler rebase = samplers[si];
        for (uint32_t k = 0; k < l.levels; k++) {
            const uint32_t lw = w >> k ? w >> k : 1u, lh = h >> k ? h >> k : 1u,
                           ld = d >> k ? d >> k : 1u;
            const uint32_t clamp = l.levels == 1 ? 15u : k == l.levels - 1 ? 1u : 0u;
            const bool wide =
                format == SGX535_TEXEL_U8 && k == l.levels - 1 && unique_largest(w, h, d);
            struct sgx535_texture_sampler srgb_view = samplers[si];
            struct sgx_texture_words words, again;
            CHECK(sgx535_texture_words(&l, &samplers[si], &(struct sgx535_texture_view){k, k, 0},
                                       BASE, &words) == SGX535_TEXTURE_OK);
            CHECK(!(words.word[2] & 3u));
            if (wide) {
                /* the 1x1 B8G8R8A8 texel two bytes below, inside the plane */
                CHECK(l.level_offset[k] % 4u == 2u && l.level_offset[k] + 2u <= l.plane_bytes);
                CHECK(words.word[0] == (31u << 21 | 15u << 17 | filters));
                CHECK(words.word[1] == (type << 29 | 12u << 24));
                CHECK(words.word[2] == BASE + l.level_offset[k] - 2u);
                rewritten++;
            } else {
                CHECK(words.word[0] ==
                      ((uint32_t)replicate << 30 | 31u << 21 | clamp << 17 | filters | mip));
                CHECK(words.word[1] == (type << 29 | (uint32_t)l.hw_format << 24 |
                                        log2_of(lw) << 16 | log2_of(ld) << 12 | log2_of(lh)));
                CHECK(words.word[2] == BASE + l.level_offset[k]);
            }
            /* MIN_LOD rebases the first level to this one */
            rebase.min_lod = (float)k + 0.5f;
            CHECK(sgx535_texture_words(&l, &rebase, &(struct sgx535_texture_view){0, k, 0}, BASE,
                                       &again) == SGX535_TEXTURE_OK);
            CHECK(!memcmp(&words, &again, sizeof(words)));
            /* the sRGB view: the same words with GAMMA, but the rewritten read is refused */
            srgb_view.srgb = 1;
            CHECK(sgx535_texture_words(&l, &srgb_view, &(struct sgx535_texture_view){k, k, 0}, BASE,
                                       &again) ==
                  (wide ? SGX535_TEXTURE_INVALID : SGX535_TEXTURE_OK));
            if (wide) {
                srgb_view.min_lod = rebase.min_lod;
                CHECK(sgx535_texture_words(&l, &srgb_view, &(struct sgx535_texture_view){0, k, 0},
                                           BASE, &again) == SGX535_TEXTURE_INVALID);
            } else {
                CHECK(again.word[0] == (words.word[0] | UINT32_C(1) << 27) &&
                      again.word[1] == words.word[1] && again.word[2] == words.word[2]);
            }
        }
    }
    return rewritten;
}

/* Every power-of-two chain within the limits (2D up to 2048, 3D up to 256) in the formats whose
 * level offsets could break a boundary. Exactly the U8 chains with a largest side of their own are
 * rewritten: 132 of 2D and 612 of 3D, each under both samplers. */
static void texaddr_aligned_sweep(void)
{
    static const enum sgx535_texel_format formats[] = {
        SGX535_TEXEL_U8, SGX535_TEXEL_U8U8, SGX535_TEXEL_R8G8B8A8_UNORM, SGX535_TEXEL_DXT1};
    unsigned two_d = 0, three_d = 0;
    for (unsigned f = 0; f < 4; f++) {
        for (uint32_t w = 1; w <= 2048; w <<= 1)
            for (uint32_t h = 1; h <= 2048; h <<= 1)
                two_d += aligned_views(SGX535_TEXTURE_2D, formats[f], w, h, 1);
        if (f == 3)
            continue; /* no volume of blocks */
        for (uint32_t w = 1; w <= 256; w <<= 1)
            for (uint32_t h = 1; h <= 256; h <<= 1)
                for (uint32_t d = 1; d <= 256; d <<= 1)
                    three_d += aligned_views(SGX535_TEXTURE_3D, formats[f], w, h, d);
    }
    CHECK(two_d == 2u * 132u && three_d == 2u * 612u);
    printf("texaddr sweep: %u 2D and %u 3D U8 views rewritten\n", two_d, three_d);
}

/* Raw-volume alias geometry: TAG words name width/height while the standard
 * stride layout records a padded row, which is larger than tiny mip spans. */
static void raw_volume_views(void)
{
    unsigned padded = 0;
    const struct sgx535_texture_sampler sampler = S(EDGE, N, N, MIP(NONE));
    const struct sgx535_texture_view view = {0, 0, 0};
    for (unsigned xb = 0; xb <= 7; ++xb)
        for (unsigned yb = 0; yb <= 7; ++yb)
            for (unsigned zb = 0; zb <= 7; ++zb) {
                uint32_t n = 1u << (xb + yb + zb);
                uint32_t w = n < 2048 ? n : 2048, h = n / w;
                struct sgx_texture_words words;
                struct sgx535_texture_layout layout;
                CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D,
                                                 SGX535_TEXEL_B8G8R8A8_UNORM, w, h, 1, 0,
                                                 true) == SGX535_TEXTURE_OK);
                CHECK(sgx535_texture_words(&layout, &sampler, &view, BASE, &words) ==
                      SGX535_TEXTURE_OK);
                CHECK((words.word[1] >> 12 & 0x7ffu) + 1 == w);
                CHECK((words.word[1] & 0x7ffu) + 1 == h);
                CHECK(words.word[2] == BASE);
                CHECK(layout.level_pitch[0] == ((4u * w + 127u) & ~127u));
                if (n < 32) {
                    CHECK(layout.level_bytes[0] > 4u * n);
                    ++padded;
                } else
                    CHECK(layout.level_bytes[0] == 4u * n);
            }
    printf(
        "raw alias views: 512 words; %u tiny spans have larger TAG layout extent; hardware fetch reach unproved\n",
        padded);
}

/* Physical one-level 3D views rebase to the existing level's address. */
static void physical_volume_views(void)
{
    const struct sgx535_texture_sampler sampler = S(EDGE, N, N, MIP(NONE));
    const struct sgx535_texture_view view = {0, 0, 0};
    unsigned view_count = 0;
    for (unsigned xb = 0; xb <= 7; ++xb)
        for (unsigned yb = 0; yb <= 7; ++yb)
            for (unsigned zb = 0; zb <= 7; ++zb) {
                unsigned last = xb > yb ? xb : yb;
                if (zb > last)
                    last = zb;
                struct sgx535_texture_layout full;
                CHECK(sgx535_texture_layout_init(&full, SGX535_TEXTURE_3D,
                                                 SGX535_TEXEL_B8G8R8A8_UNORM, 1u << xb, 1u << yb,
                                                 1u << zb, last, false) == SGX535_TEXTURE_OK);
                for (unsigned level = 0; level <= last; ++level) {
                    struct sgx535_texture_layout one;
                    struct sgx_texture_words words, original;
                    unsigned w = (1u << xb) >> level, h = (1u << yb) >> level,
                             d = (1u << zb) >> level;
                    w = w ? w : 1;
                    h = h ? h : 1;
                    d = d ? d : 1;
                    CHECK(sgx535_texture_layout_init(&one, SGX535_TEXTURE_3D,
                                                     SGX535_TEXEL_B8G8R8A8_UNORM, w, h, d, 0,
                                                     false) == SGX535_TEXTURE_OK);
                    CHECK(sgx535_texture_words(&one, &sampler, &view,
                                               BASE + full.level_offset[level],
                                               &words) == SGX535_TEXTURE_OK);
                    const struct sgx535_texture_view ov = {level, level, 0};
                    CHECK(sgx535_texture_words(&full, &sampler, &ov, BASE, &original) ==
                          SGX535_TEXTURE_OK);
                    CHECK(words.word[1] == original.word[1] && words.word[2] == original.word[2]);
                    CHECK(one.level_bytes[0] == full.level_bytes[level]);
                    ++view_count;
                }
            }
    printf("physical single-mip volume views: %u address/size checks; GPU sampling unproved\n",
           view_count);
}
/* Explicit pitch (sgx535_texture_layout_pitched): DOUTT0 31 set, the pitch in 4-byte units less
 * one in 8:0 (low nine bits) and 20:18 (high three), MIPMAPCLAMP's bit 17 kept. Decoded video
 * planes: NV12 at the MSVDX pitches, a field at twice the pitch. */
static void explicit_pitch_words(void)
{
    static const struct {
        uint8_t format;
        uint16_t width, height;
        uint32_t pitch;
        int explicit_units; /* -1: the implicit form */
    } pitched[] = {
        {SGX535_TEXEL_U8, 1920, 1088, 2048, 511}, /* 1080p luma */
        {SGX535_TEXEL_U8U8, 960, 544, 2048, 511}, /* its chroma */
        {SGX535_TEXEL_U8, 1920, 544, 4096, 1023}, /* one field of it */
        /* VA bob's field views (src/va/va_bob.c): 576i at pitch 2048 (the bits devices ran),
         * 1080i at 4096 (8:0 0x1ff and 20:18 1) */
        {SGX535_TEXEL_U8, 720, 288, 2048, 511},
        {SGX535_TEXEL_U8U8, 360, 144, 2048, 511},
        {SGX535_TEXEL_U8, 1920, 540, 4096, 1023},
        {SGX535_TEXEL_U8U8, 960, 270, 4096, 1023},
        {SGX535_TEXEL_U8, 720, 576, 1024, 255}, /* 576 SD luma */
        {SGX535_TEXEL_U8U8, 360, 288, 1024, 255},
        {SGX535_TEXEL_U8, 1280, 720, 1280, -1}, /* Lincroft 1280: round32(1280) */
        {SGX535_TEXEL_U8, 2048, 8, 2048, -1},
        {SGX535_TEXEL_U8U8, 1024, 8, 2048, -1},
        {SGX535_TEXEL_U8U8, 4, 1, 16384, 4095}, /* the largest pitch: 8192 texels */
        {SGX535_TEXEL_U8, 4, 1, 8192, 2047},    /* the largest U8 pitch: 8192 texels */
        {SGX535_TEXEL_U8, 1900, 4, 1904, 475},  /* below the implicit 1920 */
        {SGX535_TEXEL_B8G8R8A8_UNORM, 300, 4, 1536, 383},
    };
    const struct sgx535_texture_sampler sampler = {
        .wrap = EDGE, .min_filter = SGX535_FILTER_LINEAR, .mag_filter = SGX535_FILTER_LINEAR};
    const struct sgx535_texture_view view = {0};
    for (size_t i = 0; i < sizeof(pitched) / sizeof(pitched[0]); i++) {
        struct sgx535_texture_layout l, implicit;
        struct sgx_texture_words words, reference;
        CHECK(sgx535_texture_layout_pitched(&l, pitched[i].format, pitched[i].width,
                                            pitched[i].height,
                                            pitched[i].pitch) == SGX535_TEXTURE_OK);
        CHECK(l.type == SGX535_TEXTYPE_STRIDE && l.levels == 1u &&
              l.level_pitch[0] == pitched[i].pitch &&
              l.size == pitched[i].pitch * pitched[i].height);
        CHECK(l.explicit_pitch == (pitched[i].explicit_units >= 0));
        CHECK(sgx535_texture_words(&l, &sampler, &view, BASE, &words) == SGX535_TEXTURE_OK);
        /* the same texture at its implicit pitch: the words differ only in the pitch bits */
        CHECK(sgx535_texture_layout_init(&implicit, SGX535_TEXTURE_2D, pitched[i].format,
                                         pitched[i].width, pitched[i].height, 1, 0,
                                         true) == SGX535_TEXTURE_OK);
        CHECK(sgx535_texture_words(&implicit, &sampler, &view, BASE, &reference) ==
              SGX535_TEXTURE_OK);
        CHECK(words.word[1] == reference.word[1] && words.word[2] == BASE);
        if (pitched[i].explicit_units < 0) {
            CHECK(words.word[0] == reference.word[0] && !(words.word[0] >> 31));
            continue;
        }
        const uint32_t units = (uint32_t)pitched[i].explicit_units;
        CHECK(words.word[0] >> 31 == 1u && (words.word[0] & 0x1ffu) == (units & 0x1ffu) &&
              (words.word[0] >> 18 & 7u) == units >> 9 && (words.word[0] >> 17 & 1u) == 1u);
        CHECK((words.word[0] & ~(UINT32_C(1) << 31 | 0x1ffu | UINT32_C(7) << 18)) ==
              (reference.word[0] & ~(0x1ffu | UINT32_C(7) << 18)));
    }
    /* refused: a pitch not a multiple of 4, shorter than a row, over 16 KiB; several planes or
     * blocks */
    {
        struct sgx535_texture_layout l;
        struct sgx_texture_words words;
        const struct sgx535_texture_view view0 = {0};
        CHECK(sgx535_texture_layout_pitched(&l, SGX535_TEXEL_U8, 1920, 16, 2050) ==
              SGX535_TEXTURE_INVALID);
        CHECK(sgx535_texture_layout_pitched(&l, SGX535_TEXEL_U8U8, 960, 16, 1916) ==
              SGX535_TEXTURE_INVALID);
        CHECK(sgx535_texture_layout_pitched(&l, SGX535_TEXEL_U8, 4, 4, 16388) ==
              SGX535_TEXTURE_INVALID);
        CHECK(sgx535_texture_layout_pitched(&l, SGX535_TEXEL_U8, 4, 4, 8196) ==
              SGX535_TEXTURE_INVALID); /* 16 KiB fits the field; the TAG takes 8192 texels */
        CHECK(sgx535_texture_layout_pitched(&l, SGX535_TEXEL_U8, 4, 4, 0) ==
              SGX535_TEXTURE_INVALID);
        CHECK(sgx535_texture_layout_pitched(&l, SGX535_TEXEL_R16G16B16A16_FLOAT, 16, 16, 512) ==
              SGX535_TEXTURE_INVALID);
        CHECK(sgx535_texture_layout_pitched(&l, SGX535_TEXEL_DXT1, 16, 16, 512) ==
              SGX535_TEXTURE_INVALID);
        CHECK(sgx535_texture_layout_pitched(&l, SGX535_TEXEL_U8, 1920, 16, 2048) ==
              SGX535_TEXTURE_OK);
        /* repeat and mirrored repeat are refused, not dropped */
        for (unsigned axis = 0; axis < 2; axis++) {
            struct sgx535_texture_sampler s = {.wrap = EDGE};
            s.wrap[axis] = SGX535_WRAP_REPEAT;
            CHECK(sgx535_texture_words(&l, &s, &view0, BASE, &words) == SGX535_TEXTURE_INVALID);
            s.wrap[axis] = SGX535_WRAP_MIRRORED_REPEAT;
            CHECK(sgx535_texture_words(&l, &s, &view0, BASE, &words) == SGX535_TEXTURE_INVALID);
            s.wrap[axis] = SGX535_WRAP_CLAMP_TO_EDGE;
            CHECK(sgx535_texture_words(&l, &s, &view0, BASE, &words) == SGX535_TEXTURE_OK);
        }
    }
}

int main(void)
{
    raw_volume_views();
    physical_volume_views();
    emgd_words();
    refusals();
    padded_cube_words();
    lod_bounds();
    fractional_lod_caps();
    explicit_words();
    rows_bias();
    level0_words();
    stride_level_words();
    check_vectors(u8_cases, sizeof(u8_cases) / sizeof(u8_cases[0]));
    u8_last_level_refusals();
    u8_last_level_srgb_refused();
    texaddr_aligned_sweep();
    explicit_pitch_words();
    printf("PASS: sgx535 texture words (%lu checks, %zu EMGD words)\n", checks,
           sizeof(cases) / sizeof(cases[0]));
    return 0;
}
