// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Textures in EMGD's layouts (poulsback_texture.h), CPU only.
 *
 * Which templates take a layout (mipmapped 2D, cube and 3D BGRA textures,
 * sampled and perhaps rendered) and which stay stride images or are refused;
 * the image of bytes that holds a layout; boxes inside a level; a transfer's
 * staging copy and its write back, every other byte kept; and levels
 * generated on the CPU against a box filter computed here, for a 2D
 * texture, one cube face (the others untouched), a cube of a side not a
 * power of two (stored padded) and a 3D texture; and the same levels, byte
 * for byte, as the first texel-by-texel filter kept here as the reference,
 * over every filtered form and many sizes.
 *
 * usage: poulsback-texture [bench] (bench: host ns per texel, reference and
 * product, 512 x 512 chains) */
#include "poulsback_texture.h"
#include "poulsback_sampler.h"
#include "poulsback_resource.h"
#include "util/format/u_format.h"
#include "util/macros.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)
static unsigned checks;
static enum sgx_use_core core = SGX_USE_SGX535;

/* The six advertised twin families, including DXT1 RGB versus RGBA as
 * distinct channel contracts even though their blocks have equal sizes. */
static void view_formats(void)
{
    static const enum pipe_format pairs[][2] = {
        {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8A8_SRGB},
        {PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_B8G8R8X8_SRGB},
        {PIPE_FORMAT_DXT1_RGB, PIPE_FORMAT_DXT1_SRGB},
        {PIPE_FORMAT_DXT1_RGBA, PIPE_FORMAT_DXT1_SRGBA},
        {PIPE_FORMAT_DXT3_RGBA, PIPE_FORMAT_DXT3_SRGBA},
        {PIPE_FORMAT_DXT5_RGBA, PIPE_FORMAT_DXT5_SRGBA}};
    for (unsigned a = 0; a < PIPE_FORMAT_COUNT; a++)
        for (unsigned b = 0; b < PIPE_FORMAT_COUNT; b++) {
            bool expected = a == b;
            for (unsigned p = 0; p < ARRAY_SIZE(pairs); p++)
                expected |= (a == (unsigned)pairs[p][0] && b == (unsigned)pairs[p][1]) ||
                            (a == (unsigned)pairs[p][1] && b == (unsigned)pairs[p][0]);
            expected |= (a == PIPE_FORMAT_B8G8R8A8_UNORM || a == PIPE_FORMAT_B8G8R8A8_SRGB) &&
                        (b == PIPE_FORMAT_B8G8R8X8_UNORM || b == PIPE_FORMAT_B8G8R8X8_SRGB);
            CHECK(poulsback_sampler_view_compatible((enum pipe_format)a, (enum pipe_format)b) ==
                  expected);
        }
    for (unsigned p = 0; p < ARRAY_SIZE(pairs); p++) {
        const struct util_format_description *a = util_format_description(pairs[p][0]),
                                             *b = util_format_description(pairs[p][1]);
        CHECK(a->block.width == b->block.width && a->block.height == b->block.height &&
              a->block.bits == b->block.bits && a->layout == b->layout &&
              a->nr_channels == b->nr_channels &&
              !memcmp(a->channel, b->channel, sizeof(a->channel)) &&
              !memcmp(a->swizzle, b->swizzle, sizeof(a->swizzle)));
        CHECK(poulsback_texture_texel(pairs[p][0]) == poulsback_texture_texel(pairs[p][1]));
    }
}

static struct pipe_resource texture(enum pipe_texture_target target, uint32_t w, uint32_t h,
                                    uint32_t d, unsigned last_level)
{
    return (struct pipe_resource){.width0 = w,
                                  .height0 = (uint16_t)h,
                                  .depth0 = (uint16_t)d,
                                  .array_size = target == PIPE_TEXTURE_CUBE ? 6 : 1,
                                  .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                  .target = target,
                                  .last_level = (uint8_t)last_level,
                                  .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
}

/* A sampled-only texture of FORMAT. */
static struct pipe_resource sampled(enum pipe_format format, enum pipe_texture_target target,
                                    uint32_t w, uint32_t h, uint32_t d, unsigned last_level)
{
    struct pipe_resource t = texture(target, w, h, d, last_level);
    t.format = format;
    t.bind = PIPE_BIND_SAMPLER_VIEW;
    return t;
}

/* The squares that the 3D core draws into in place: each bound of the rule, and none on an SGX545. */
static void drawn_squares(void)
{
    static const struct {
        enum pipe_format format;
        unsigned least; /* 0: never */
    } formats[] = {{PIPE_FORMAT_B8G8R8A8_UNORM, 128}, {PIPE_FORMAT_B8G8R8X8_UNORM, 128},
                   {PIPE_FORMAT_B5G6R5_UNORM, 32},    {PIPE_FORMAT_B4G4R4A4_UNORM, 32},
                   {PIPE_FORMAT_B5G5R5A1_UNORM, 32},  {PIPE_FORMAT_B5G5R5X1_UNORM, 32},
                   {PIPE_FORMAT_B8G8R8A8_SRGB, 0},    {PIPE_FORMAT_R8_UNORM, 0},
                   {PIPE_FORMAT_R8G8_UNORM, 0},       {PIPE_FORMAT_R8G8B8A8_UNORM, 0}};
    for (unsigned i = 0; i < ARRAY_SIZE(formats); i++)
        for (unsigned side = 8; side <= 4096; side *= 2) {
            struct pipe_resource t = texture(PIPE_TEXTURE_2D, side, side, 1, 0);
            const unsigned least = formats[i].least;
            const bool drawn = least && side >= least && side <= 512;
            t.format = formats[i].format;
            t.flags = PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY;
            CHECK(poulsback_texture_drawn_square(SGX_USE_SGX535, &t) == drawn);
            CHECK(!poulsback_texture_drawn_square(SGX_USE_SGX545, &t));
            if (!drawn)
                continue;
            struct pipe_resource other[] = {t, t, t, t, t, t, t, t, t};
            other[0].height0 = (uint16_t)(side / 2);
            other[1].width0 = other[1].height0 = (uint16_t)(side - side / 4);
            other[2].last_level = 1;
            other[3].target = PIPE_TEXTURE_RECT;
            other[4].usage = PIPE_USAGE_STAGING;
            other[5].flags = 0;
            other[6].bind = PIPE_BIND_RENDER_TARGET;
            other[7].bind = PIPE_BIND_SAMPLER_VIEW;
            other[8].bind |= PIPE_BIND_SHARED;
            for (unsigned k = 0; k < ARRAY_SIZE(other); k++)
                CHECK(!poulsback_texture_drawn_square(SGX_USE_SGX535, &other[k]));
        }
}

/* Creation hints cannot admit another format, bind or layout, or change the
 * bytes of an existing layout. Exercise the complete pipe-format namespace. */
static void creation_hints(void)
{
    static const enum pipe_texture_target targets[] = {
        PIPE_TEXTURE_1D, PIPE_TEXTURE_2D, PIPE_TEXTURE_RECT, PIPE_TEXTURE_CUBE, PIPE_TEXTURE_3D};
    static const unsigned shapes[][4] = {
        {1, 1, 1, 0}, {32, 16, 4, 0}, {257, 277, 3, 0}, {32, 32, 1, 5}};
    static const unsigned binds[] = {PIPE_BIND_SAMPLER_VIEW,
                                     PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET,
                                     PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW,
                                     PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHARED};
    static const unsigned hints[] = {
        PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY, PIPE_RESOURCE_FLAG_MAP_UNSYNCHRONIZED,
        PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY | PIPE_RESOURCE_FLAG_MAP_UNSYNCHRONIZED};
    for (unsigned format = 0; format < PIPE_FORMAT_COUNT; format++)
        for (unsigned target = 0; target < ARRAY_SIZE(targets); target++)
            for (unsigned shape = 0; shape < ARRAY_SIZE(shapes); shape++)
                for (unsigned binding = 0; binding < ARRAY_SIZE(binds); binding++)
                    for (unsigned staging = 0; staging < 2; staging++) {
                        const unsigned *n = shapes[shape];
                        struct pipe_resource t =
                            sampled((enum pipe_format)format, targets[target], n[0],
                                    targets[target] == PIPE_TEXTURE_1D     ? 1
                                    : targets[target] == PIPE_TEXTURE_CUBE ? n[0]
                                                                           : n[1],
                                    targets[target] == PIPE_TEXTURE_3D ? n[2] : 1, n[3]);
                        t.bind = binds[binding];
                        t.usage = staging ? PIPE_USAGE_STAGING : PIPE_USAGE_DEFAULT;
                        struct sgx535_texture_layout layout, got_layout;
                        struct poulsback_ws_layout image, got_image;
                        struct poulsback_depth_capture_description depth, got_depth;
                        const bool has_layout = poulsback_texture_layout(core, &t, &layout),
                                   has_image = poulsback_texture_linear_layout(&t, 0, &image),
                                   has_depth = poulsback_texture_depth_capture(&t, &depth);
                        for (unsigned h = 0; h < ARRAY_SIZE(hints); h++) {
                            t.flags = hints[h];
                            CHECK(poulsback_texture_layout(core, &t, &got_layout) == has_layout);
                            CHECK(!has_layout || !memcmp(&layout, &got_layout, sizeof(layout)));
                            CHECK(poulsback_texture_linear_layout(&t, 0, &got_image) == has_image);
                            CHECK(!has_image || !memcmp(&image, &got_image, sizeof(image)));
                            CHECK(poulsback_texture_depth_capture(&t, &got_depth) == has_depth);
                            CHECK(!has_depth || !memcmp(&depth, &got_depth, sizeof(depth)));
                        }
                    }
    /* Persistent/coherent, sparse, encrypted and every other requirement
     * remain refused even when accompanied by an accepted hint. */
    for (unsigned bit = 0; bit < 32; bit++) {
        const unsigned flag = 1u << bit;
        if (flag &
            (PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY | PIPE_RESOURCE_FLAG_MAP_UNSYNCHRONIZED))
            continue;
        struct pipe_resource t =
            sampled(PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_TEXTURE_2D, 32, 32, 1, 0);
        struct sgx535_texture_layout layout;
        struct poulsback_ws_layout image;
        struct poulsback_depth_capture_description depth;
        t.flags = flag | PIPE_RESOURCE_FLAG_MAP_UNSYNCHRONIZED;
        CHECK(!poulsback_texture_layout(core, &t, &layout));
        t.format = PIPE_FORMAT_B8G8R8A8_UNORM;
        CHECK(!poulsback_texture_linear_layout(&t, 0, &image));
        t.format = PIPE_FORMAT_Z24X8_UNORM;
        t.bind = PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW;
        CHECK(!poulsback_texture_depth_capture(&t, &depth));
    }
}

/* Independent byte oracle for RGBA32F with the staging and map hints, including
 * POT twiddle, arbitrary stride rows and untouched per-plane row padding. */
static void staging_float_hint(void)
{
    static const unsigned sizes[][2] = {{32, 32}, {31, 17}, {257, 277}};
    for (unsigned size = 0; size < ARRAY_SIZE(sizes); size++) {
        unsigned width = sizes[size][0], height = sizes[size][1];
        struct pipe_resource t =
            sampled(PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_TEXTURE_2D, width, height, 1, 0);
        t.flags = PIPE_RESOURCE_FLAG_MAP_UNSYNCHRONIZED;
        t.usage = PIPE_USAGE_STAGING;
        struct sgx535_texture_layout layout;
        CHECK(poulsback_texture_layout(core, &t, &layout) && layout.planes == 4);
        uint8_t *native = malloc(layout.size), *expected = malloc(layout.size);
        uint32_t *linear = malloc((size_t)width * height * 16u);
        CHECK(native && expected && linear);
        memset(native, 0xcd, layout.size);
        memset(expected, 0xcd, layout.size);
        for (unsigned y = 0; y < height; y++)
            for (unsigned x = 0; x < width; x++)
                for (unsigned c = 0; c < 4; c++) {
                    uint32_t value = 0x3e000000u + (c << 23) + y * width + x;
                    linear[(y * width + x) * 4 + c] = value;
                    unsigned at = y * layout.level_pitch[0] + x * 4u;
                    if (layout.type != SGX535_TEXTYPE_STRIDE) {
                        at = 0;
                        for (unsigned bit = 0; (1u << bit) < width; bit++)
                            at |= ((y >> bit) & 1u) << (2u * bit + 2u) | ((x >> bit) & 1u)
                                                                             << (2u * bit + 3u);
                    }
                    memcpy(expected + c * layout.plane_bytes + at, &value, 4);
                }
        const struct pipe_box area = {.width = (int)width, .height = (int16_t)height, .depth = 1};
        CHECK(poulsback_texture_write(&layout, native, 0, &area, linear, width * 16u, 0));
        CHECK(!memcmp(native, expected, layout.size));
        unsigned stride;
        uintptr_t layer;
        void *copy =
            poulsback_texture_staging(&layout, native, 0, &area, true, &stride, &layer, NULL, 0);
        CHECK(copy && stride == width * 16u && layer == (uintptr_t)stride * height &&
              !memcmp(copy, linear, (size_t)width * height * 16u));
        free(copy);
        free(linear);
        free(expected);
        free(native);
    }
}

static uint32_t next = 12345;
static uint8_t random_byte(void)
{
    next = next * 1103515245u + 12345u;
    return (uint8_t)(next >> 16);
}

/* Gallium's box from X, Y, Z and the extents (BOX: a pointer to one). */
static struct pipe_box box(int x, int y, int z, int w, int h, int d)
{
    return (struct pipe_box){
        .x = x, .width = w, .y = y, .height = h, .z = (int16_t)z, .depth = (int16_t)d};
}
#define BOX(x, y, z, w, h, d) (&(struct pipe_box){(x), (w), (y), (h), (z), (d)})

/* A level's whole box. */
static struct pipe_box level_box(const struct sgx535_texture_layout *l, unsigned level)
{
    const uint32_t w = l->logical_width >> level ? l->logical_width >> level : 1,
                   h = l->logical_height >> level ? l->logical_height >> level : 1,
                   d = l->target == SGX535_TEXTURE_3D ? (l->depth >> level ? l->depth >> level : 1)
                                                      : l->faces;
    return box(0, 0, 0, (int)w, (int)h, (int)d);
}

/* Reads LEVEL's whole box into a new linear buffer. */
static uint8_t *read_level(const struct sgx535_texture_layout *l, const void *storage,
                           unsigned level)
{
    const struct pipe_box whole = level_box(l, level);
    unsigned stride;
    uintptr_t layer;
    uint8_t *p =
        poulsback_texture_staging(l, storage, level, &whole, true, &stride, &layer, NULL, 0);
    CHECK(p && stride == (unsigned)whole.width * l->element_bytes &&
          layer == (uintptr_t)stride * whole.height);
    return p;
}

/* Attachment and upload-only bindings describe the same normalized depth.
 * Odd widths and tile boundaries have no bearing on this metadata contract. */
static void depth_templates(void)
{
    static const enum pipe_format formats[] = {PIPE_FORMAT_Z16_UNORM, PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                               PIPE_FORMAT_Z24X8_UNORM};
    static const enum pipe_texture_target targets[] = {PIPE_TEXTURE_1D, PIPE_TEXTURE_2D,
                                                       PIPE_TEXTURE_RECT};
    static const unsigned sizes[] = {1, 2, 31, 32, 33, 127, 2048};
    static const unsigned binds[] = {PIPE_BIND_DEPTH_STENCIL, PIPE_BIND_SAMPLER_VIEW,
                                     PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW};
    static const unsigned rejected_binds[] = {
        0, PIPE_BIND_RENDER_TARGET, PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET,
        PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SHARED, PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SCANOUT};
    for (unsigned f = 0; f < sizeof(formats) / sizeof(*formats); f++)
        for (unsigned target = 0; target < sizeof(targets) / sizeof(*targets); target++) {
            if (targets[target] == PIPE_TEXTURE_RECT && formats[f] != PIPE_FORMAT_Z24X8_UNORM)
                continue;
            for (unsigned size = 0; size < sizeof(sizes) / sizeof(*sizes); size++) {
                struct pipe_resource t = {.target = targets[target],
                                          .format = formats[f],
                                          .width0 = sizes[size],
                                          .height0 =
                                              targets[target] == PIPE_TEXTURE_1D ? 1 : sizes[size],
                                          .depth0 = 1,
                                          .array_size = 1,
                                          .flags = PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY};
                struct poulsback_depth_capture_description d, before;
                for (unsigned bind = 0; bind < sizeof(binds) / sizeof(*binds); bind++) {
                    t.bind = binds[bind];
                    CHECK(poulsback_texture_depth_capture(&t, &d));
                    CHECK(d.width == t.width0 && d.height == t.height0 &&
                          d.format == (f == 0   ? POULSBACK_DEPTH_CAPTURE_D16
                                       : f == 1 ? POULSBACK_DEPTH_CAPTURE_D24S8
                                                : POULSBACK_DEPTH_CAPTURE_D24X8));
                }
                memset(&d, 0xa5, sizeof(d));
                before = d;
                for (unsigned bind = 0; bind < sizeof(rejected_binds) / sizeof(*rejected_binds);
                     bind++) {
                    t.bind = rejected_binds[bind];
                    CHECK(!poulsback_texture_depth_capture(&t, &d) &&
                          !memcmp(&d, &before, sizeof(d)));
                }
                t.bind = PIPE_BIND_SAMPLER_VIEW;
                t.last_level = 1;
                CHECK(!poulsback_texture_depth_capture(&t, &d) && !memcmp(&d, &before, sizeof(d)));
                t.last_level = 0;
                t.width0 = 2049;
                CHECK(!poulsback_texture_depth_capture(&t, &d) && !memcmp(&d, &before, sizeof(d)));
            }
        }
}

static void layouts(void)
{
    struct sgx535_texture_layout l;
    uint32_t storage_bytes;
    struct pipe_resource t = texture(PIPE_TEXTURE_2D, 64, 64, 1, 6);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.levels == 7 && l.type == SGX535_TEXTYPE_2D &&
          l.target == SGX535_TEXTURE_2D);
    CHECK(poulsback_texture_storage_bytes(&l, &storage_bytes) && storage_bytes >= l.size &&
          storage_bytes - 128u < l.size && !(storage_bytes & 127u));
    /* a 2D texture of one level is a stride image; other uses, formats and
     * targets are refused */
    t.last_level = 0;
    CHECK(!poulsback_texture_layout(core, &t, &l));
    t = texture(PIPE_TEXTURE_2D, 64, 64, 1, 6);
    t.bind |= PIPE_BIND_SCANOUT;
    CHECK(!poulsback_texture_layout(core, &t, &l));
    t = texture(PIPE_TEXTURE_2D, 64, 64, 1, 6);
    t.bind = PIPE_BIND_RENDER_TARGET;
    CHECK(!poulsback_texture_layout(core, &t, &l));
    t = texture(PIPE_TEXTURE_2D, 64, 64, 1, 6);
    t.format = PIPE_FORMAT_R8G8B8A8_UNORM;
    CHECK(!poulsback_texture_layout(core, &t, &l));
    t = texture(PIPE_TEXTURE_2D_ARRAY, 64, 64, 1, 0);
    CHECK(!poulsback_texture_layout(core, &t, &l));
    /* NPOT: stride levels; cube: six faces, of one level too; 3D */
    t = texture(PIPE_TEXTURE_2D, 30, 20, 1, 4);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_STRIDE &&
          l.levels > 1);
    t = texture(PIPE_TEXTURE_CUBE, 32, 32, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.faces == 6 && l.levels == 1 &&
          l.type == SGX535_TEXTYPE_CEM);
    t = texture(PIPE_TEXTURE_3D, 16, 16, 16, 4);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_3D && l.levels == 5);
    t = texture(PIPE_TEXTURE_CUBE, 32, 16, 1, 0);
    CHECK(!poulsback_texture_layout(core, &t, &l));
    /* a cube of a side not a power of two is the stored cube of the next power of two, whose
     * sides are not its own */
    t = texture(PIPE_TEXTURE_CUBE, 15, 15, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_CEM && l.levels == 1 &&
          l.width == 16 && l.logical_width == 15 && l.logical_height == 15 && l.face_bytes == 1024);
    t = texture(PIPE_TEXTURE_CUBE, 50, 50, 1, 5);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.levels == 7 && l.height == 64 &&
          l.logical_height == 50 && l.face_bytes == 22528);
    /* larger than one image */
    t = texture(PIPE_TEXTURE_2D, 2048, 2048, 1, 11);
    CHECK(poulsback_texture_layout(core, &t, &l) &&
          !poulsback_texture_storage_bytes(&l, &storage_bytes));
    /* the 8-bit forms: a layout of one 2D level too (twiddled, or stride
     * when NPOT), U8 for L8, A8 and I8, U88 for LA8; the packed 16-bit
     * forms are not stored (st keeps them as RGBA8, which renders) */
    t = sampled(PIPE_FORMAT_L8_UNORM, PIPE_TEXTURE_2D, 64, 64, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_2D && l.levels == 1 &&
          l.format == SGX535_TEXEL_U8 && l.element_bytes == 1 && l.chan_replicate &&
          poulsback_texture_filters(&l));
    t = sampled(PIPE_FORMAT_L8A8_UNORM, PIPE_TEXTURE_2D, 30, 20, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_STRIDE &&
          l.hw_format == SGX535_TEXFORMAT_U88 && poulsback_texture_filters(&l));
    /* GL's RED and RG render targets (texture_rg): one level is a stride level (the PBE writes
     * MONO8/MONO16 to stride rows only), st's renderbuffers (a RENDER_TARGET bind alone)
     * included; a chain stays twiddled, render target or not, so its levels sample trilinearly
     * (a stride chain has no cross-level form) */
    for (unsigned k = 0; k < 2; k++) {
        const enum pipe_format f = k ? PIPE_FORMAT_R8G8_UNORM : PIPE_FORMAT_R8_UNORM;
        t = sampled(f, PIPE_TEXTURE_2D, 64, 64, 1, 6);
        CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_2D);
        t.bind |= PIPE_BIND_RENDER_TARGET;
        CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_2D &&
              l.levels == 7);
        t.last_level = 0;
        CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_STRIDE &&
              l.levels == 1 && l.level_pitch[0] >= 64u * (k + 1u));
        t.bind = PIPE_BIND_RENDER_TARGET, t.last_level = 0, t.width0 = 33;
        CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_STRIDE &&
              l.levels == 1 && l.level_pitch[0] >= 33u * (k + 1u));
        t.target = PIPE_TEXTURE_CUBE, t.array_size = 6;
        CHECK(!poulsback_texture_layout(core, &t, &l));
    }
    /* the 16-bit forms: twiddled when sampled alone, a stride layout as a
     * render target of one level (any size), filtered channel by channel */
    t = sampled(PIPE_FORMAT_B5G6R5_UNORM, PIPE_TEXTURE_2D, 32, 32, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_2D &&
          l.hw_format == SGX535_TEXFORMAT_R5G6B5 && poulsback_texture_filters(&l));
    t.bind |= PIPE_BIND_RENDER_TARGET, t.width0 = 50, t.height0 = 30;
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_STRIDE &&
          l.level_pitch[0] == 64u * 2u && l.element_bytes == 2);
    t = sampled(PIPE_FORMAT_L8A8_UNORM, PIPE_TEXTURE_CUBE, 16, 16, 1, 4);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.faces == 6 &&
          l.hw_format == SGX535_TEXFORMAT_U88 && l.element_bytes == 2 && l.chan_replicate);
    t = sampled(PIPE_FORMAT_A8_UNORM, PIPE_TEXTURE_3D, 8, 8, 8, 3);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_3D &&
          l.format == SGX535_TEXEL_U8);
    /* sRGB: the UNORM twin, in a layout even of one 2D level (no image) */
    t = sampled(PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_TEXTURE_2D, 32, 32, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.format == SGX535_TEXEL_B8G8R8A8_UNORM &&
          l.type == SGX535_TEXTYPE_2D);
    /* DXT: 4x4 blocks, twiddled; no stride layout takes them (NPOT: their
     * levels decoded, below), nor a render target; the filter leaves their
     * levels to Mesa */
    t = sampled(PIPE_FORMAT_DXT1_RGB, PIPE_TEXTURE_2D, 32, 32, 1, 5);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.hw_format == SGX535_TEXFORMAT_DXT1 &&
          l.type == SGX535_TEXTYPE_2D && l.block == 4 && l.element_bytes == 8 &&
          !poulsback_texture_filters(&l));
    t = sampled(PIPE_FORMAT_DXT5_RGBA, PIPE_TEXTURE_CUBE, 16, 16, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.hw_format == SGX535_TEXFORMAT_DXT5 &&
          l.faces == 6);
    t.last_level = 4;
    CHECK(poulsback_texture_layout(core, &t, &l) && l.levels == 5 && l.face_bytes == 368 &&
          l.size == 2240 && sgx535_texture_offset(&l, 0, 5, 4) == 2192);
    t = sampled(PIPE_FORMAT_DXT3_RGBA, PIPE_TEXTURE_2D, 48, 32, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_STRIDE &&
          l.hw_format == SGX535_TEXFORMAT_B8G8R8A8 && l.block == 1 &&
          l.encoded == SGX535_TEXEL_DXT3 && l.encoded_block_bytes == 16 &&
          !poulsback_texture_filters(&l));
    t.bind |= PIPE_BIND_RENDER_TARGET;
    CHECK(!poulsback_texture_layout(core, &t, &l));
    /* a chain's levels each their own rows (a cube's: encoded_cube) */
    t = sampled(PIPE_FORMAT_DXT1_SRGB, PIPE_TEXTURE_2D, 257, 277, 1, 8);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.levels == 9 &&
          l.level_pitch[0] == 288u * 4u &&
          l.encoded_offset[1] == l.encoded_offset[0] + 65u * 70u * 8u);
    t = sampled(PIPE_FORMAT_DXT1_RGBA, PIPE_TEXTURE_2D, 32, 32, 1, 0);
    t.bind |= PIPE_BIND_RENDER_TARGET;
    CHECK(!poulsback_texture_layout(core, &t, &l));
    /* float: two F1616 or four F32 planes of 4-byte elements */
    t = sampled(PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_TEXTURE_2D, 32, 32, 1, 5);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.planes == 2 && l.element_bytes == 4 &&
          l.hw_format == SGX535_TEXFORMAT_F1616 && !poulsback_texture_filters(&l));
    t = sampled(PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_TEXTURE_CUBE, 16, 16, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.planes == 4 && l.faces == 6);
    CHECK(poulsback_texture_texel(PIPE_FORMAT_I8_UNORM) == SGX535_TEXEL_U8 &&
          poulsback_texture_texel(PIPE_FORMAT_B4G4R4A4_UNORM) == SGX535_TEXEL_B4G4R4A4_UNORM &&
          poulsback_texture_texel(PIPE_FORMAT_B5G5R5A1_UNORM) == SGX535_TEXEL_B5G5R5A1_UNORM &&
          poulsback_texture_texel(PIPE_FORMAT_B5G5R5X1_UNORM) == SGX535_TEXEL_B5G5R5A1_UNORM &&
          poulsback_texture_texel(PIPE_FORMAT_R8_UNORM) == SGX535_TEXEL_U8 &&
          poulsback_texture_texel(PIPE_FORMAT_R8G8_UNORM) == SGX535_TEXEL_U8U8 &&
          poulsback_texture_texel(PIPE_FORMAT_R16_UNORM) == SGX535_TEXEL_NONE);
}

/* The SGX545 stores levels, faces, slices and blocks of any size as they are; only a render target
 * of one level is rows. */
static void own_layouts(void)
{
    struct pipe_resource t = texture(PIPE_TEXTURE_2D, 50, 30, 1, 5);
    struct sgx535_texture_layout l;
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_2D && l.levels == 6 &&
          l.tile == 16 && l.width == 50 && l.height == 30);
    t.last_level = 0;
    CHECK(!poulsback_texture_layout(core, &t, &l)); /* an image */
    t = texture(PIPE_TEXTURE_CUBE, 50, 50, 1, 5);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.faces == 6 && l.levels == 6 && l.width == 50);
    t = texture(PIPE_TEXTURE_3D, 12, 10, 6, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_3D && l.width == 12 &&
          l.height == 10 && l.depth == 6);
    t = sampled(PIPE_FORMAT_DXT1_RGB, PIPE_TEXTURE_2D, 257, 277, 1, 8);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_2D && l.block == 4 &&
          !l.encoded && l.levels == 9);
    t = sampled(PIPE_FORMAT_R8_UNORM, PIPE_TEXTURE_2D, 33, 20, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_2D);
    t.bind |= PIPE_BIND_RENDER_TARGET;
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_STRIDE);
}

static void boxes(void)
{
    struct sgx535_texture_layout l;
    struct pipe_resource t = texture(PIPE_TEXTURE_CUBE, 16, 16, 1, 4);
    CHECK(poulsback_texture_layout(core, &t, &l));
    CHECK(poulsback_texture_box_valid(&l, 0, BOX(0, 0, 0, 16, 16, 6)));
    CHECK(poulsback_texture_box_valid(&l, 4, BOX(0, 0, 5, 1, 1, 1)));
    CHECK(!poulsback_texture_box_valid(&l, 5, BOX(0, 0, 0, 1, 1, 1)));
    CHECK(!poulsback_texture_box_valid(&l, 1, BOX(0, 0, 0, 9, 8, 1)));
    CHECK(!poulsback_texture_box_valid(&l, 0, BOX(0, 0, 5, 1, 1, 2)));
    CHECK(!poulsback_texture_box_valid(&l, 0, BOX(-1, 0, 0, 1, 1, 1)));
    CHECK(!poulsback_texture_box_valid(&l, 0, BOX(0, 0, 0, 0, 1, 1)));
    t = texture(PIPE_TEXTURE_CUBE, 15, 15, 1, 3);
    CHECK(poulsback_texture_layout(core, &t, &l));
    CHECK(poulsback_texture_box_valid(&l, 0, BOX(0, 0, 0, 15, 15, 6)));
    CHECK(!poulsback_texture_box_valid(&l, 0, BOX(0, 0, 0, 16, 15, 1)));
    CHECK(!poulsback_texture_box_valid(&l, 0, BOX(15, 0, 0, 1, 1, 1)));
    CHECK(poulsback_texture_box_valid(&l, 1, BOX(0, 0, 5, 7, 7, 1)));
    CHECK(!poulsback_texture_box_valid(&l, 1, BOX(0, 0, 0, 7, 8, 1)));
    CHECK(poulsback_texture_box_valid(&l, 3, BOX(0, 0, 0, 1, 1, 6)));
    CHECK(!poulsback_texture_box_valid(&l, 3, BOX(0, 0, 0, 2, 1, 1)));
    t = texture(PIPE_TEXTURE_3D, 8, 8, 4, 3);
    CHECK(poulsback_texture_layout(core, &t, &l));
    CHECK(poulsback_texture_box_valid(&l, 1, BOX(0, 0, 1, 4, 4, 1)));
    CHECK(!poulsback_texture_box_valid(&l, 1, BOX(0, 0, 2, 4, 4, 1)));
}

/* A box written through a staging copy reads back; every byte outside it is
 * as it was. */
static void staging(void)
{
    struct sgx535_texture_layout l;
    struct pipe_resource t = texture(PIPE_TEXTURE_2D, 64, 32, 1, 5);
    const struct pipe_box area = box(3, 2, 0, 7, 5, 1);
    uint8_t *storage, *before, *rows, *copy;
    unsigned stride;
    uintptr_t layer;
    CHECK(poulsback_texture_layout(core, &t, &l));
    storage = malloc(l.size);
    before = malloc(l.size);
    CHECK(storage && before);
    for (uint32_t i = 0; i < l.size; i++)
        storage[i] = random_byte();
    memcpy(before, storage, l.size);
    rows = poulsback_texture_staging(&l, storage, 1, &area, false, &stride, &layer, NULL, 0);
    CHECK(rows && stride == 28);
    for (unsigned i = 0; i < stride * 5u; i++)
        rows[i] = random_byte();
    CHECK(poulsback_texture_write(&l, storage, 1, &area, rows, stride, layer));
    copy = poulsback_texture_staging(&l, storage, 1, &area, true, &stride, &layer, NULL, 0);
    CHECK(copy && !memcmp(copy, rows, stride * 5u));
    /* the level's other texels and the other levels are untouched: write the
     * old box back and compare everything */
    free(copy);
    copy = poulsback_texture_staging(&l, before, 1, &area, true, &stride, &layer, NULL, 0);
    CHECK(copy && poulsback_texture_write(&l, storage, 1, &area, copy, stride, layer));
    CHECK(!memcmp(storage, before, l.size));
    /* a level the layout lacks (64 x 32 has 7) */
    CHECK(!poulsback_texture_write(&l, storage, 7, BOX(0, 0, 0, 1, 1, 1), rows, 4, 4));
    free(copy);
    free(rows);
    /* DXT5: rows of 16-byte blocks; a box of 12 x 8 texels at (4, 4) of level
     * 1 is two rows of three blocks, the 2 x 1 level 5 one block; a box off
     * the blocks is refused */
    t = sampled(PIPE_FORMAT_DXT5_RGBA, PIPE_TEXTURE_2D, 64, 32, 1, 5);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.size <= 64u * 32u * 4u);
    rows = poulsback_texture_staging(&l, storage, 1, BOX(4, 4, 0, 12, 8, 1), true, &stride, &layer,
                                     NULL, 0);
    CHECK(rows && stride == 48 && layer == 96);
    for (unsigned i = 0; i < 96; i++)
        rows[i] = random_byte();
    CHECK(poulsback_texture_write(&l, storage, 1, BOX(4, 4, 0, 12, 8, 1), rows, stride, layer));
    copy = poulsback_texture_staging(&l, storage, 1, BOX(4, 4, 0, 12, 8, 1), true, &stride, &layer,
                                     NULL, 0);
    CHECK(copy && !memcmp(copy, rows, 96));
    free(copy);
    copy = poulsback_texture_staging(&l, storage, 5, BOX(0, 0, 0, 2, 1, 1), true, &stride, &layer,
                                     NULL, 0);
    CHECK(copy && stride == 16 && layer == 16);
    CHECK(!poulsback_texture_write(&l, storage, 1, BOX(2, 4, 0, 12, 8, 1), rows, 48, 96));
    free(copy);
    free(rows);
    /* An encoded 11x14 DXT1: blocks come back as written, the box's texels
     * decoded into RGBA8 stride rows, cut at the edge; others stay. The block
     * is colour0 pure red, colour1 pure blue, its first row 0, 1, 2, 3 and the
     * rest 0: red, blue, a third between and (colour0 <= colour1 is false)
     * another. */
    t = sampled(PIPE_FORMAT_DXT1_RGBA, PIPE_TEXTURE_2D, 11, 14, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.size <= 64u * 32u * 4u);
    memset(storage, 0x5a, l.size);
    {
        static const uint8_t block[8] = {0x00, 0xf8, 0x1f, 0x00, 0xe4, 0, 0, 0};
        const uint8_t *texel = (const uint8_t *)storage + 8u * 4u;
        rows = poulsback_texture_staging(&l, storage, 0, BOX(8, 0, 0, 3, 4, 1), false, &stride,
                                         &layer, NULL, 0);
        CHECK(rows && stride == 8 && layer == 8);
        memcpy(rows, block, 8);
        CHECK(poulsback_texture_write(&l, storage, 0, BOX(8, 0, 0, 3, 4, 1), rows, stride, layer));
        free(rows);
        /* BGRA: red at x 8, blue at 9; the texel past the level is untouched */
        CHECK(texel[0] == 0 && texel[1] == 0 && texel[2] == 255 && texel[3] == 255);
        CHECK(texel[4] == 255 && texel[5] == 0 && texel[6] == 0 && texel[7] == 255);
        CHECK(texel[12] == 0x5a);
        CHECK(!memcmp((const uint8_t *)storage + l.encoded_offset[0] + 2u * 8u, block, 8));
        copy = poulsback_texture_staging(&l, storage, 0, BOX(8, 0, 0, 3, 4, 1), true, &stride,
                                         &layer, NULL, 0);
        CHECK(copy && !memcmp(copy, block, 8));
        free(copy);
        /* a box off the blocks, or not to the edge, is refused both ways */
        CHECK(!poulsback_texture_staging(&l, storage, 0, BOX(2, 0, 0, 3, 4, 1), true, &stride,
                                         &layer, NULL, 0));
        CHECK(!poulsback_texture_write(&l, storage, 0, BOX(4, 0, 0, 3, 4, 1), block, 8, 8));
    }
    /* RGBA32F: rows of whole 16-byte texels over its four planes */
    t = sampled(PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_TEXTURE_2D, 16, 16, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l) && l.size <= 64u * 32u * 4u);
    rows = poulsback_texture_staging(&l, storage, 0, BOX(3, 2, 0, 5, 4, 1), true, &stride, &layer,
                                     NULL, 0);
    CHECK(rows && stride == 80 && layer == 320);
    for (unsigned i = 0; i < 320; i++)
        rows[i] = random_byte();
    CHECK(poulsback_texture_write(&l, storage, 0, BOX(3, 2, 0, 5, 4, 1), rows, stride, layer));
    copy = poulsback_texture_staging(&l, storage, 0, BOX(3, 2, 0, 5, 4, 1), true, &stride, &layer,
                                     NULL, 0);
    CHECK(copy && !memcmp(copy, rows, 320));
    free(copy);
    free(rows);
    free(before);
    free(storage);
}

/* The level below ABOVE (W x H x D) by the 2 x 2 or 2 x 2 x 2 box filter. */
static uint8_t expected(const uint8_t *above, uint32_t w, uint32_t h, uint32_t d, bool volume,
                        unsigned bytes, uint32_t x, uint32_t y, uint32_t z, unsigned c)
{
    unsigned sum = 0, n = 0;
    for (uint32_t dz = 0; dz < (volume ? 2u : 1u); dz++)
        for (uint32_t dy = 0; dy < 2; dy++)
            for (uint32_t dx = 0; dx < 2; dx++) {
                uint32_t sx = 2 * x + dx, sy = 2 * y + dy, sz = volume ? 2 * z + dz : z;
                sx = sx < w ? sx : w - 1, sy = sy < h ? sy : h - 1, sz = sz < d ? sz : d - 1;
                sum += above[(((size_t)sz * h + sy) * w + sx) * bytes + c];
                n++;
            }
    return (uint8_t)((sum + n / 2) / n);
}

/* A 16-bit form's level 1 from random texels in level 0 of an 8 x 8 2D
 * texture: each channel (SHIFT, BITS) the mean of its four, rounded. */
static void packed_mipmap(enum pipe_format format, unsigned count, const uint8_t shift[4],
                          const uint8_t bits[4])
{
    struct pipe_resource t = sampled(format, PIPE_TEXTURE_2D, 8, 8, 1, 3);
    struct sgx535_texture_layout l;
    uint8_t *storage, *above, *below;
    CHECK(poulsback_texture_layout(core, &t, &l) && l.element_bytes == 2);
    storage = malloc(l.size);
    CHECK(storage);
    for (uint32_t i = 0; i < l.size; i++)
        storage[i] = random_byte();
    CHECK(!poulsback_texture_mipmap(&l, storage, 0, 3, 0, 0, false));
    above = read_level(&l, storage, 0);
    below = read_level(&l, storage, 1);
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++) {
            const unsigned got = below[(y * 4 + x) * 2] | below[(y * 4 + x) * 2 + 1] << 8;
            for (unsigned c = 0; c < count; c++) {
                const unsigned mask = (1u << bits[c]) - 1u;
                unsigned sum = 0;
                for (unsigned k = 0; k < 4; k++) {
                    const unsigned at = ((2 * y + (k >> 1)) * 8 + 2 * x + (k & 1u)) * 2;
                    sum += (unsigned)(above[at] | above[at + 1] << 8) >> shift[c] & mask;
                }
                CHECK((got >> shift[c] & mask) == (sum + 2) / 4);
            }
        }
    free(below);
    free(above);
    free(storage);
}

/* Levels BASE + 1 .. LAST of T from random texels in BASE, layers FIRST to
 * LAST_LAYER (a cube's faces), checked level by level; the other faces keep
 * their bytes. */
static void mipmap(struct pipe_resource t, unsigned base, unsigned last, unsigned first_layer,
                   unsigned last_layer)
{
    struct sgx535_texture_layout l;
    uint8_t *storage, *before;
    const bool volume = t.target == PIPE_TEXTURE_3D;
    unsigned bytes;
    CHECK(poulsback_texture_layout(core, &t, &l));
    bytes = l.element_bytes;
    storage = malloc(l.size);
    before = malloc(l.size);
    CHECK(storage && before);
    for (uint32_t i = 0; i < l.size; i++)
        storage[i] = random_byte();
    memcpy(before, storage, l.size);
    CHECK(!poulsback_texture_mipmap(&l, storage, base, last, first_layer, last_layer, false));
    for (unsigned level = base + 1; level <= last; level++) {
        uint8_t *above = read_level(&l, storage, level - 1),
                *below = read_level(&l, storage, level);
        uint8_t *old = read_level(&l, before, level);
        const struct pipe_box a = level_box(&l, level - 1), b = level_box(&l, level);
        for (int z = 0; z < b.depth; z++) {
            const bool changed =
                volume || ((unsigned)z >= first_layer && (unsigned)z <= last_layer);
            for (int y = 0; y < b.height; y++)
                for (int x = 0; x < b.width; x++)
                    for (unsigned c = 0; c < bytes; c++) {
                        const size_t i = (((size_t)z * b.height + y) * b.width + x) * bytes + c;
                        CHECK(below[i] ==
                              (changed ? expected(above, (uint32_t)a.width, (uint32_t)a.height,
                                                  (uint32_t)a.depth, volume, bytes, (uint32_t)x,
                                                  (uint32_t)y, (uint32_t)z, c)
                                       : old[i]));
                    }
        }
        free(old);
        free(below);
        free(above);
    }
    /* the base level is as it was */
    {
        uint8_t *now = read_level(&l, storage, base), *then = read_level(&l, before, base);
        const struct pipe_box b = level_box(&l, base);
        CHECK(!memcmp(now, then, (size_t)b.width * b.height * b.depth * bytes));
        free(now);
        free(then);
    }
    free(before);
    free(storage);
}

/* A transfer's own rows: a write through them stores what poulsback_texture_write stores. Only a
 * linear layout of one plane in the format's own bytes has them. */
static void own_rows(void)
{
    static const struct {
        enum pipe_format format;
        unsigned width, height, last, bytes; /* 0: none */
    } cases[] = {
        {PIPE_FORMAT_L8_UNORM, 45, 23, 0, 1},           {PIPE_FORMAT_L8A8_UNORM, 45, 23, 5, 2},
        {PIPE_FORMAT_B5G6R5_UNORM, 64, 23, 5, 2},       {PIPE_FORMAT_B8G8R8A8_UNORM, 45, 23, 5, 4},
        {PIPE_FORMAT_B8G8R8X8_UNORM, 45, 23, 5, 0},     {PIPE_FORMAT_L8_UNORM, 64, 32, 0, 0},
        {PIPE_FORMAT_R16G16B16A16_FLOAT, 45, 23, 0, 0}, {PIPE_FORMAT_DXT1_RGB, 45, 23, 0, 0}};
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        const struct pipe_resource t = sampled(cases[i].format, PIPE_TEXTURE_2D, cases[i].width,
                                               cases[i].height, 1, cases[i].last);
        const unsigned level = cases[i].last ? 1u : 0u, bytes = cases[i].bytes;
        const struct pipe_box area = box(4, 4, 0, 13, 5, 1);
        struct sgx535_texture_layout l;
        unsigned stride = 0;
        uint8_t source[13 * 5 * 4];
        CHECK(poulsback_texture_layout(core, &t, &l));
        uint8_t *written = calloc(1, l.size), *mapped = calloc(1, l.size);
        CHECK(written && mapped);
        uint8_t *rows = poulsback_texture_rows(&l, mapped, level, &area, &stride);
        CHECK(!rows == !bytes);
        if (rows) {
            for (unsigned k = 0; k < sizeof(source); k++)
                source[k] = random_byte();
            CHECK(stride == l.level_pitch[level] &&
                  poulsback_texture_write(&l, written, level, &area, source, 13u * bytes, 0));
            for (unsigned y = 0; y < 5; y++)
                memcpy(rows + (size_t)y * stride, source + y * 13u * bytes, 13u * bytes);
            CHECK(!memcmp(written, mapped, l.size));
        }
        free(written);
        free(mapped);
    }
}

/* A 50x50 cube, full chain, in its stored 64x64 cube: a face written level by level through
 * the staging copy and the CPU mipmap fill the logical corners and no texel of the padding
 * (the storage is poisoned and the data stays below the poison); a padded face's view is its
 * logical level in the stored level, whose size, offset and span are the stored one's;
 * a power-of-two cube's view has no stored size of its own. */
static void padded_cube(void)
{
    struct pipe_resource t = texture(PIPE_TEXTURE_CUBE, 50, 50, 1, 5);
    struct sgx535_texture_layout l;
    struct poulsback_resource_view view;
    const struct pipe_box face = box(0, 0, 2, 50, 50, 1);
    uint8_t *storage, *rows, *copy;
    unsigned stride;
    uintptr_t layer;
    size_t written = 0, logical = 0;
    CHECK(poulsback_texture_layout(core, &t, &l) && l.levels == 7);
    storage = malloc(l.size);
    CHECK(storage);
    memset(storage, 0xa5, l.size);
    rows = poulsback_texture_staging(&l, storage, 0, &face, false, &stride, &layer, NULL, 0);
    CHECK(rows && stride == 200);
    for (unsigned i = 0; i < stride * 50u; i++)
        rows[i] = random_byte() & 0x7f;
    CHECK(poulsback_texture_write(&l, storage, 0, &face, rows, stride, layer));
    copy = poulsback_texture_staging(&l, storage, 0, &face, true, &stride, &layer, NULL, 0);
    CHECK(copy && !memcmp(copy, rows, stride * 50u));
    CHECK(!poulsback_texture_write(&l, storage, 0, BOX(1, 0, 2, 50, 50, 1), rows, stride, layer));
    CHECK(!poulsback_texture_staging(&l, storage, 1, BOX(0, 0, 2, 26, 25, 1), true, &stride, &layer,
                                     NULL, 0));
    CHECK(!poulsback_texture_mipmap(&l, storage, 0, 5, 2, 2, false));
    for (unsigned level = 0; level <= 5; level++)
        logical += (size_t)(50u >> level) * (50u >> level) * 4u;
    for (uint32_t i = 0; i < l.size; i++)
        written += storage[i] != 0xa5;
    CHECK(written == logical);
    for (unsigned level = 0; level <= 5; level++) {
        CHECK(!poulsback_texture_view(&l, NULL, t.format, l.size, level, 2, &view));
        CHECK(view.width == 50u >> level && view.height == 50u >> level &&
              view.level_width == 64u >> level && view.level_height == 64u >> level &&
              view.offset == sgx535_texture_offset(&l, 0, 2, level) &&
              view.span == l.level_bytes[level]);
    }
    t = texture(PIPE_TEXTURE_CUBE, 16, 16, 1, 4);
    CHECK(poulsback_texture_layout(core, &t, &l) &&
          !poulsback_texture_view(&l, NULL, t.format, l.size, 1, 2, &view) && view.width == 8 &&
          !view.level_width && !view.level_height);
    free(copy);
    free(rows);
    free(storage);
}

/* The SGX545 stores DXT3 and DXT5 blocks with the larger end colour first, and none of one colour
 * with index 3. They decode as before; the SGX535's and DXT1's stay as they are. */
static void block_order(void)
{
    static const enum pipe_format formats[] = {PIPE_FORMAT_DXT1_RGBA, PIPE_FORMAT_DXT3_RGBA,
                                               PIPE_FORMAT_DXT5_RGBA};
    unsigned kinds[4] = {0}; /* larger first, smaller first, equal without index 3, with it */
    for (unsigned i = 0; i < 3 * 2 * 1024; i++) {
        const enum pipe_format format = formats[i % 3];
        const bool own = i / 3 % 2, blocks16 = i % 3;
        uint8_t given[16], stored[16], want[4 * 16], got[4 * 16];
        uint32_t half[2];
        for (unsigned k = 0; k < 16; k++)
            given[k] = random_byte();
        uint8_t *const ends = given + (blocks16 ? 8 : 0);
        if (i % 7 < 3)
            memcpy(ends + 2, ends, 2);
        if (i % 7 == 1)
            for (unsigned k = 4; k < 8; k++)
                ends[k] &= 0x55;
        memcpy(stored, given, 16);
        poulsback_texture_order_blocks(own ? SGX_USE_SGX545 : SGX_USE_SGX535, format, stored, 16);
        const bool same = !memcmp(stored, given, 16);
        if (!own || !blocks16) {
            CHECK(same);
            continue;
        }
        memcpy(half, given + 8, 8);
        const uint32_t first = half[0] & 0xffff, second = half[0] >> 16;
        const bool three = half[1] & half[1] >> 1 & 0x55555555u;
        const unsigned kind = first > second ? 0 : first < second ? 1 : 2 + three;
        kinds[kind]++;
        CHECK(same == (kind == 0 || kind == 2));
        memcpy(half, stored + 8, 8);
        CHECK((half[0] & 0xffff) >= half[0] >> 16);
        CHECK((half[0] & 0xffff) > half[0] >> 16 || !(half[1] & half[1] >> 1 & 0x55555555u));
        util_format_unpack_rgba_8unorm_rect(format, want, 16, given, 16, 4, 4);
        util_format_unpack_rgba_8unorm_rect(format, got, 16, stored, 16, 4, 4);
        CHECK(!memcmp(want, got, sizeof(want)));
    }
    CHECK(kinds[0] && kinds[1] && kinds[2] && kinds[3]);
}

/* A DXT5 cube with a side not a power of two (12 x 12), of one level and mipmapped, advertised with
 * NPOT textures: it has a layout, the padded RGBA8 cube its blocks are decoded into; each level of
 * each face has its own blocks (written as faces 1 and 2 together, read back face by face after all
 * writes), and their decoded texels lie in the face's logical corner. */
static void encoded_cube(unsigned last_level)
{
    struct pipe_resource t =
        sampled(PIPE_FORMAT_DXT5_RGBA, PIPE_TEXTURE_CUBE, 12, 12, 1, last_level);
    struct sgx535_texture_layout l;
    struct poulsback_resource_view view;
    uint8_t blocks[4][2 * 9 * 16], texels[12 * 12 * 4], *storage, *copy;
    unsigned stride;
    uintptr_t layer;
    CHECK(poulsback_texture_layout(core, &t, &l) && l.type == SGX535_TEXTYPE_CEM &&
          l.width == 16u && l.logical_width == 12u && l.encoded == SGX535_TEXEL_DXT5);
    storage = malloc(l.size);
    CHECK(storage && last_level < 4u);
    memset(storage, 0, l.size);
    for (unsigned level = 0; level <= last_level; level++) {
        const unsigned side = 12u >> level, row = (side + 3u) / 4u * 16u, face = row * row / 16u;
        for (unsigned i = 0; i < 2u * face; i++)
            blocks[level][i] = random_byte();
        CHECK(poulsback_texture_write(&l, storage, level, BOX(0, 0, 1, side, side, 2),
                                      blocks[level], row, face));
    }
    struct sgx535_texture_layout rgba = l;
    rgba.encoded = SGX535_TEXEL_NONE;
    for (unsigned level = 0; level <= last_level; level++) {
        const unsigned side = 12u >> level, row = (side + 3u) / 4u * 16u, face = row * row / 16u;
        for (unsigned f = 0; f < 2u; f++) {
            const uint8_t *own = blocks[level] + f * face;
            copy = poulsback_texture_staging(&l, storage, level, BOX(0, 0, 1u + f, side, side, 1),
                                             true, &stride, &layer, NULL, 0);
            CHECK(copy && stride == row && !memcmp(copy, own, face));
            free(copy);
            /* whole blocks: ROW bytes of them are a row of texels, too */
            util_format_unpack_rgba_8unorm_rect(PIPE_FORMAT_DXT5_RGBA, texels, row, own, row,
                                                row / 4u, row / 4u);
            copy =
                poulsback_texture_staging(&rgba, storage, level, BOX(0, 0, 1u + f, side, side, 1),
                                          true, &stride, &layer, NULL, 0);
            CHECK(copy && stride == side * 4u);
            for (unsigned y = 0; y < side; y++)
                CHECK(!memcmp(copy + y * stride, texels + y * row, stride));
            free(copy);
        }
        /* a padded cube's face has its view (a DXT format is no render target: place_of refuses
         * it) */
        CHECK(!poulsback_texture_view(&l, NULL, t.format, l.size, level, 0, &view) &&
              view.width == side && view.level_width == 16u >> level);
    }
    CHECK(!poulsback_texture_write(&l, storage, 0, BOX(0, 0, 5, 12, 12, 2), blocks[0], 48, 144));
    free(storage);
}

/* Compare canonical row addresses with actual uploaded bytes, retaining
 * every neighbouring level and both allocation guards. Rectangular chains
 * also reach rows only after their shorter axis has dropped out. */
static void contiguous_levels(void)
{
    for (unsigned width = 2; width <= SGX535_TEXTURE_MAX_SIZE; width *= 2)
        for (unsigned height = 1; height <= 4; height *= 4) {
            const struct pipe_resource t =
                texture(height == 1 ? PIPE_TEXTURE_1D : PIPE_TEXTURE_2D, width, height, 1, 1);
            struct sgx535_texture_layout layout;
            CHECK(poulsback_texture_layout(core, &t, &layout));
            uint8_t *storage = malloc(layout.size + 8u), *expected = malloc(layout.size + 8u);
            uint32_t source[SGX535_TEXTURE_MAX_SIZE];
            CHECK(storage && expected);
            memset(storage, 0xa5, layout.size + 8u);
            memcpy(expected, storage, layout.size + 8u);
            for (unsigned level = 0; level < layout.levels; level++) {
                struct poulsback_resource_view view;
                CHECK(
                    !poulsback_texture_view(&layout, NULL, t.format, layout.size, level, 0, &view));
                if (view.height != 1)
                    continue;
                const uint32_t bytes = view.width * 4u;
                for (unsigned x = 0; x < view.width; x++)
                    source[x] = 0xff000000u | level << 16 | x;
                const struct sgx535_texture_box row = {0, 0, 0, view.width, 1, 1};
                CHECK(sgx535_texture_upload(&layout, storage + 4, level, &row, layout.format,
                                            source, bytes, bytes) == SGX535_TEXTURE_OK);
                memcpy(expected + 4 + view.offset, source, bytes);
                CHECK(view.layout == SGX535_TEXTYPE_2D && view.planes == 1 && !view.pitch &&
                      view.span == bytes && !(view.offset & 3u) &&
                      !memcmp(storage, expected, layout.size + 8u));
            }
            free(expected);
            free(storage);
        }
}

static void depth_chain_templates(void)
{
    struct pipe_resource t = sampled(PIPE_FORMAT_Z24X8_UNORM, PIPE_TEXTURE_2D, 33, 17, 1, 5);
    struct sgx535_texture_layout l, before;
    CHECK(poulsback_texture_layout(core, &t, &l));
    CHECK(l.type == SGX535_TEXTYPE_STRIDE && l.levels == 6 && l.element_bytes == 4);
    CHECK(l.level_pitch[0] == 256 && l.level_pitch[1] == 128);
    before = l;
    t.bind |= PIPE_BIND_DEPTH_STENCIL;
    CHECK(poulsback_texture_layout(core, &t, &l) && !memcmp(&l, &before, sizeof(l)));
    t.format = PIPE_FORMAT_Z16_UNORM;
    CHECK(poulsback_texture_layout(core, &t, &l) && !memcmp(&l, &before, sizeof(l)));
    t.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    CHECK(poulsback_texture_layout(core, &t, &l) && !memcmp(&l, &before, sizeof(l)));
    t.format = PIPE_FORMAT_Z24X8_UNORM;
    for (unsigned bad = 2; bad < 10; bad++) {
        struct pipe_resource invalid = t;
        switch (bad) {
        case 2:
            invalid.usage = PIPE_USAGE_STAGING;
            break;
        case 3:
            invalid.nr_samples = 1;
            break;
        case 4:
            invalid.nr_storage_samples = 1;
            break;
        case 5:
            invalid.target = PIPE_TEXTURE_RECT;
            break;
        case 6:
            invalid.flags = PIPE_RESOURCE_FLAG_MAP_PERSISTENT;
            break;
        case 7:
            invalid.bind |= PIPE_BIND_RENDER_TARGET;
            break;
        case 8:
            invalid.array_size = 2;
            break;
        case 9:
            invalid.last_level = 6;
            break;
        }
        CHECK(!poulsback_texture_layout(core, &invalid, &l) && !memcmp(&l, &before, sizeof(l)));
    }
}

/* The low 24 bits form one depth value, including carries across bytes. */
static void depth_mipmap(void)
{
    struct pipe_resource t = sampled(PIPE_FORMAT_Z24X8_UNORM, PIPE_TEXTURE_2D, 2, 2, 1, 1);
    struct sgx535_texture_layout l;
    const uint8_t source[16] = {0xff, 0,    0, 0xa5, 1, 1, 0, 0x5a,
                                0xff, 0xff, 0, 0x42, 1, 0, 1, 0x99};
    uint8_t *storage, *below;
    CHECK(poulsback_texture_layout(core, &t, &l));
    storage = calloc(1, l.size);
    CHECK(storage && poulsback_texture_write(&l, storage, 0, BOX(0, 0, 0, 2, 2, 1), source, 8, 16));
    CHECK(!poulsback_texture_mipmap(&l, storage, 0, 1, 0, 0, 24));
    below = read_level(&l, storage, 1);
    CHECK(below[0] == 0x80 && below[1] == 0x80 && below[2] == 0 && below[3] == 0);
    free(below);
    free(storage);
    t.format = PIPE_FORMAT_Z16_UNORM;
    CHECK(poulsback_texture_layout(core, &t, &l));
    storage = calloc(1, l.size);
    const uint32_t z16[4] = {z24_of_z16(0), z24_of_z16(1), z24_of_z16(65534), z24_of_z16(65535)};
    CHECK(storage && poulsback_texture_write(&l, storage, 0, BOX(0, 0, 0, 2, 2, 1), z16, 8, 16));
    CHECK(!poulsback_texture_mipmap(&l, storage, 0, 1, 0, 0, 16));
    below = read_level(&l, storage, 1);
    uint32_t result;
    memcpy(&result, below, sizeof(result));
    CHECK(result == z24_of_z16(32768));
    free(below);
    free(storage);
}

/* The reference: the first CPU mipmap, texel by texel through linear
 * staging copies, each channel's sum of its N samples (clamped to the level)
 * divided by N, rounded. The product's filter must store the same bytes. */
static uint32_t reference_element(const uint8_t *p, uint32_t w, uint32_t h, uint32_t d, unsigned n,
                                  uint32_t x, uint32_t y, uint32_t z)
{
    uint32_t v = 0;
    x = x < w ? x : w - 1, y = y < h ? y : h - 1, z = z < d ? z : d - 1;
    p += (((size_t)z * h + y) * w + x) * n;
    for (unsigned k = 0; k < n; k++)
        v |= (uint32_t)p[k] << (8u * k);
    return v;
}

static int reference_mipmap(const struct sgx535_texture_layout *layout, void *storage,
                            unsigned base, unsigned last, unsigned first_layer, unsigned last_layer,
                            unsigned depth_bits)
{
    static const struct {
        enum sgx535_texel_format format;
        unsigned count;
        uint8_t shift[4], bits[4];
    } forms[] = {
        {SGX535_TEXEL_B8G8R8A8_UNORM, 4, {0, 8, 16, 24}, {8, 8, 8, 8}},
        {SGX535_TEXEL_B8G8R8X8_UNORM, 4, {0, 8, 16, 24}, {8, 8, 8, 8}},
        {SGX535_TEXEL_U8, 1, {0}, {8}},
        {SGX535_TEXEL_U8U8, 2, {0, 8}, {8, 8}},
        {SGX535_TEXEL_B5G6R5_UNORM, 3, {0, 5, 11}, {5, 6, 5}},
        {SGX535_TEXEL_B5G5R5A1_UNORM, 4, {0, 5, 10, 15}, {5, 5, 5, 1}},
        {SGX535_TEXEL_B4G4R4A4_UNORM, 4, {0, 4, 8, 12}, {4, 4, 4, 4}},
    };
    const bool depth24 = depth_bits != 0;
    const bool volume = layout->target == SGX535_TEXTURE_3D;
    const unsigned bytes = layout->element_bytes;
    uint8_t shift[4] = {0}, bits[4] = {24};
    unsigned count = depth24;
    for (unsigned i = 0; !depth24 && i < ARRAY_SIZE(forms); i++)
        if (forms[i].format == layout->format) {
            count = forms[i].count;
            memcpy(shift, forms[i].shift, 4), memcpy(bits, forms[i].bits, 4);
        }
    uint32_t w = MAX2(layout->logical_width >> base, 1u),
             h = MAX2(layout->logical_height >> base, 1u);
    uint32_t d = volume ? MAX2(layout->logical_depth >> base, 1u) : last_layer - first_layer + 1u;
    struct pipe_box b = {.width = (int)w,
                         .height = (int)h,
                         .z = (int16_t)(volume ? 0 : first_layer),
                         .depth = (int16_t)d};
    unsigned stride;
    uintptr_t layer_stride;
    uint8_t *above;
    if (last >= layout->levels || base > last || first_layer > last_layer || !count ||
        (depth24 && (bytes != 4 || volume)) || !poulsback_texture_box_valid(layout, base, &b))
        return -EINVAL;
    above =
        poulsback_texture_staging(layout, storage, base, &b, true, &stride, &layer_stride, NULL, 0);
    CHECK(above);
    for (unsigned level = base + 1; level <= last; level++) {
        const uint32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        const uint32_t nd = volume && d > 1 ? d / 2 : d, n = volume ? 8u : 4u;
        b.width = (int)nw, b.height = (int)nh, b.depth = (int16_t)nd;
        uint8_t *below = depth_bits == 32
                             ? poulsback_texture_staging(layout, storage, level, &b, true, &stride,
                                                         &layer_stride, NULL, 0)
                             : malloc((size_t)nw * nh * nd * bytes);
        uint8_t *q = below;
        CHECK(below);
        for (uint32_t z = 0; z < nd; z++)
            for (uint32_t y = 0; y < nh; y++)
                for (uint32_t x = 0; x < nw; x++) {
                    uint32_t v = depth_bits == 32 ? (uint32_t)q[3] << 24 : 0;
                    for (unsigned c = 0; c < count; c++) {
                        const uint32_t mask = (1u << bits[c]) - 1u;
                        uint64_t sum = 0;
                        for (unsigned k = 0; k < n; k++) {
                            uint32_t sample =
                                reference_element(above, w, h, d, bytes, 2 * x + (k & 1u),
                                                  2 * y + (k >> 1 & 1u),
                                                  volume ? 2 * z + (k >> 2) : z) >>
                                    shift[c] &
                                mask;
                            sum += depth_bits == 16 ? z16_of_z24(sample) : sample;
                        }
                        uint32_t average = (uint32_t)((sum + n / 2) / n);
                        v |= (depth_bits == 16 ? z24_of_z16((uint16_t)average) : average)
                             << shift[c];
                    }
                    for (unsigned k = 0; k < bytes; k++)
                        *q++ = (uint8_t)(v >> (8u * k));
                }
        CHECK(poulsback_texture_write(layout, storage, level, &b, below, nw * bytes,
                                      (uintptr_t)nw * bytes * nh));
        free(above);
        above = below, w = nw, h = nh, d = nd;
    }
    free(above);
    return 0;
}

/* The product's levels against the reference's on random storage (padding
 * and the other faces included): every byte of the image and the result. */
static void matches_reference(struct pipe_resource t, unsigned base, unsigned last,
                              unsigned first_layer, unsigned last_layer, unsigned depth_bits)
{
    struct sgx535_texture_layout l;
    uint8_t *ours, *theirs;
    CHECK(poulsback_texture_layout(core, &t, &l));
    ours = malloc(l.size);
    theirs = malloc(l.size);
    CHECK(ours && theirs);
    for (uint32_t i = 0; i < l.size; i++)
        ours[i] = random_byte();
    memcpy(theirs, ours, l.size);
    CHECK(poulsback_texture_mipmap(&l, ours, base, last, first_layer, last_layer, depth_bits) ==
          reference_mipmap(&l, theirs, base, last, first_layer, last_layer, depth_bits));
    CHECK(!memcmp(ours, theirs, l.size));
    free(theirs);
    free(ours);
}

static unsigned levels_of(uint32_t w, uint32_t h, uint32_t d)
{
    unsigned n = 1;
    for (uint32_t m = MAX3(w, h, d); m > 1; m >>= 1)
        n++;
    return n;
}

/* Every filtered form, 2D sides from 1 to 1024 (powers of two, their
 * neighbours, odd and other NPOT sides), whole and partial chains; cubes
 * (padded too) by face; volumes (padded too); the three depth forms. */
static void reference_sweep(void)
{
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_B5G6R5_UNORM,
        PIPE_FORMAT_B5G5R5A1_UNORM, PIPE_FORMAT_B5G5R5X1_UNORM, PIPE_FORMAT_B4G4R4A4_UNORM,
        PIPE_FORMAT_L8_UNORM,       PIPE_FORMAT_A8_UNORM,       PIPE_FORMAT_L8A8_UNORM};
    static const uint32_t sides[] = {1,   2,   3,   4,   5,   7,   8,    9,    15,  16,  17,
                                     31,  32,  33,  63,  64,  65,  100,  127,  128, 129, 255,
                                     256, 257, 511, 512, 513, 640, 1000, 1023, 1024};
    static const uint32_t cubes[] = {1, 2, 3, 5, 8, 16, 50, 64, 100};
    static const uint32_t volumes[][3] = {{1, 1, 1},    {8, 4, 4},   {5, 3, 7},  {1, 1, 8},
                                          {16, 16, 16}, {33, 17, 9}, {2, 64, 1}, {64, 2, 32}};
    static const enum pipe_format depths[] = {PIPE_FORMAT_Z16_UNORM, PIPE_FORMAT_Z24X8_UNORM,
                                              PIPE_FORMAT_Z24_UNORM_S8_UINT};
    static const unsigned depth_bits[] = {16, 24, 32};
    const unsigned n = ARRAY_SIZE(sides);
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        for (unsigned i = 0; i < n; i++) {
            const uint32_t w = sides[i], h = sides[(i * 7 + f * 3 + 5) % n];
            const unsigned levels = levels_of(w, h, 1);
            if (levels == 1 || (w * h > 1024 * 256 && f > 1))
                continue; /* the large sizes in the 32-bit forms only */
            matches_reference(sampled(formats[f], PIPE_TEXTURE_2D, w, h, 1, levels - 1), 0,
                              levels - 1, 0, 0, 0);
            if (levels > 2)
                matches_reference(sampled(formats[f], PIPE_TEXTURE_2D, w, h, 1, levels - 1), 1,
                                  levels - 2, 0, 0, 0);
        }
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        for (unsigned i = 0; i < ARRAY_SIZE(cubes); i++) {
            const unsigned levels = levels_of(cubes[i], cubes[i], 1);
            matches_reference(
                sampled(formats[f], PIPE_TEXTURE_CUBE, cubes[i], cubes[i], 1, levels - 1), 0,
                levels - 1, i % 6, i % 6 + (i & 1), 0);
        }
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        for (unsigned i = 0; i < ARRAY_SIZE(volumes); i++) {
            const uint32_t *v = volumes[i];
            const unsigned levels = levels_of(v[0], v[1], v[2]);
            matches_reference(sampled(formats[f], PIPE_TEXTURE_3D, v[0], v[1], v[2], levels - 1), 0,
                              levels - 1, 0, 0, 0);
        }
    for (unsigned f = 0; f < ARRAY_SIZE(depths); f++)
        for (unsigned i = 0; i < n; i += 3) {
            const uint32_t w = sides[i], h = sides[(i * 5 + 2) % n];
            const unsigned levels = levels_of(w, h, 1);
            if (levels > 1)
                matches_reference(sampled(depths[f], PIPE_TEXTURE_2D, w, h, 1, levels - 1), 0,
                                  levels - 1, 0, 0, depth_bits[f]);
        }
}

static double seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* usage `bench`: host ns per generated texel, reference and product, for a
 * whole 512 x 512 chain of the forms Quake's warp images take. */
static void bench(void)
{
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B5G6R5_UNORM};
    const double texels = (512.0 * 512.0 - 1.0) / 3.0;
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++) {
        struct pipe_resource t = sampled(formats[f], PIPE_TEXTURE_2D, 512, 512, 1, 9);
        struct sgx535_texture_layout l;
        uint8_t *storage;
        double ns[2];
        CHECK(poulsback_texture_layout(core, &t, &l) && (storage = malloc(l.size)));
        for (uint32_t i = 0; i < l.size; i++)
            storage[i] = random_byte();
        for (unsigned k = 0; k < 2; k++) {
            const unsigned reps = k ? 200 : 20;
            const double start = seconds();
            for (unsigned r = 0; r < reps; r++)
                CHECK(!(k ? poulsback_texture_mipmap(&l, storage, 0, 9, 0, 0, 0)
                          : reference_mipmap(&l, storage, 0, 9, 0, 0, 0)));
            ns[k] = (seconds() - start) * 1e9 / reps / texels;
        }
        printf("%s 512x512: reference %.2f ns/texel, product %.2f ns/texel (%.1fx)\n",
               util_format_short_name(formats[f]), ns[0], ns[1], ns[0] / ns[1]);
        free(storage);
    }
}

/* The window images Mesa's dri_image frontend asks for (dri2.c with the vendor patch: the
 * Wayland EGL window mark as PIPE_BIND_CUSTOM) are LINEAR stride images: a Wayland EGL window's
 * back buffer (SHARED | CUSTOM), one with a scanout tranche (+ SCANOUT), an X11 DRI3 back buffer
 * (SHARED | SCANOUT) and a GBM buffer (SHARED alone), each RENDER_TARGET | SAMPLER_VIEW, BGRX
 * and BGRA. */
static void window_images(void)
{
    static const unsigned uses[] = {PIPE_BIND_SHARED | PIPE_BIND_CUSTOM,
                                    PIPE_BIND_SHARED | PIPE_BIND_SCANOUT | PIPE_BIND_CUSTOM,
                                    PIPE_BIND_SHARED | PIPE_BIND_SCANOUT, PIPE_BIND_SHARED};
    static const enum pipe_format formats[] = {PIPE_FORMAT_B8G8R8X8_UNORM,
                                               PIPE_FORMAT_B8G8R8A8_UNORM};
    for (unsigned u = 0; u < ARRAY_SIZE(uses); u++)
        for (unsigned f = 0; f < ARRAY_SIZE(formats); f++) {
            struct pipe_resource t = texture(PIPE_TEXTURE_2D, 640, 480, 1, 0);
            struct poulsback_ws_layout image;
            t.format = formats[f];
            t.bind |= uses[u];
            CHECK(poulsback_texture_linear_layout(&t, 0, &image));
            CHECK(image.width == 640 && image.height == 480 && image.stride == 2560);
        }
}

/* An imported BGRA8/BGRX8 image keeps its producer's row pitch, any 128-byte multiple
 * of at least a row (a draw samples its copy at the stride layout's pitch); nothing is refused
 * for a pitch the texture words could not carry. */
static void imported_pitches(void)
{
    static const enum pipe_format formats[] = {PIPE_FORMAT_B8G8R8A8_UNORM,
                                               PIPE_FORMAT_B8G8R8X8_UNORM};
    static const unsigned binds[] = {PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET,
                                     PIPE_BIND_SCANOUT | PIPE_BIND_RENDER_TARGET};
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        for (unsigned b = 0; b < ARRAY_SIZE(binds); b++) {
            struct pipe_resource t = sampled(formats[f], PIPE_TEXTURE_2D, 100, 60, 1, 0);
            struct poulsback_ws_layout image;
            t.bind = binds[b];
            CHECK(poulsback_texture_linear_layout(&t, 0, &image) && image.stride == 512);
            static const uint32_t accepted[] = {512, 640, 1024, 8192, 16384, 16512, 32768};
            for (unsigned i = 0; i < ARRAY_SIZE(accepted); i++)
                CHECK(poulsback_texture_linear_layout(&t, accepted[i], &image) &&
                      image.stride == accepted[i] && image.width == 100 && image.height == 60);
            CHECK(!poulsback_texture_linear_layout(&t, 384, &image)); /* below a row */
            CHECK(!poulsback_texture_linear_layout(&t, 576, &image)); /* off 128 bytes */
        }
}

int main(int argc, char **argv)
{
    struct sgx535_texture_layout l;
    struct pipe_resource t;
    static uint8_t storage[384];
    if (argc > 1 && !strcmp(argv[1], "bench")) {
        bench();
        return 0;
    }
    view_formats();
    window_images();
    drawn_squares();
    creation_hints();
    imported_pitches();
    staging_float_hint();
    depth_templates();
    layouts();
    boxes();
    staging();
    contiguous_levels();
    depth_chain_templates();
    depth_mipmap();
    own_rows();
    padded_cube();
    encoded_cube(0);
    encoded_cube(3);
    block_order();
    mipmap(texture(PIPE_TEXTURE_2D, 16, 8, 1, 4), 0, 4, 0, 0);
    mipmap(texture(PIPE_TEXTURE_2D, 32, 32, 1, 5), 2, 5, 0, 0);
    mipmap(texture(PIPE_TEXTURE_CUBE, 8, 8, 1, 3), 0, 3, 3, 3);
    mipmap(texture(PIPE_TEXTURE_CUBE, 50, 50, 1, 5), 0, 5, 2, 2);
    mipmap(texture(PIPE_TEXTURE_3D, 8, 4, 4, 3), 0, 3, 0, 0);
    mipmap(texture(PIPE_TEXTURE_2D, 12, 6, 1, 3), 0, 3, 0, 0);
    mipmap(sampled(PIPE_FORMAT_L8_UNORM, PIPE_TEXTURE_2D, 16, 8, 1, 4), 0, 4, 0, 0);
    mipmap(sampled(PIPE_FORMAT_L8A8_UNORM, PIPE_TEXTURE_CUBE, 8, 8, 1, 3), 0, 3, 2, 2);
    mipmap(sampled(PIPE_FORMAT_A8_UNORM, PIPE_TEXTURE_3D, 8, 4, 4, 3), 1, 3, 0, 0);
    packed_mipmap(PIPE_FORMAT_B5G6R5_UNORM, 3, (const uint8_t[4]){0, 5, 11},
                  (const uint8_t[4]){5, 6, 5});
    packed_mipmap(PIPE_FORMAT_B5G5R5X1_UNORM, 4, (const uint8_t[4]){0, 5, 10, 15},
                  (const uint8_t[4]){5, 5, 5, 1});
    packed_mipmap(PIPE_FORMAT_B5G5R5A1_UNORM, 4, (const uint8_t[4]){0, 5, 10, 15},
                  (const uint8_t[4]){5, 5, 5, 1});
    packed_mipmap(PIPE_FORMAT_B4G4R4A4_UNORM, 4, (const uint8_t[4]){0, 4, 8, 12},
                  (const uint8_t[4]){4, 4, 4, 4});
    reference_sweep();
    core = SGX_USE_SGX545;
    own_layouts();
    boxes();
    mipmap(texture(PIPE_TEXTURE_CUBE, 50, 50, 1, 5), 0, 5, 2, 2);
    mipmap(texture(PIPE_TEXTURE_3D, 12, 10, 6, 3), 0, 3, 0, 0);
    reference_sweep();
    core = SGX_USE_SGX535;
    /* levels the layout lacks */
    t = texture(PIPE_TEXTURE_CUBE, 4, 4, 1, 0);
    CHECK(poulsback_texture_layout(core, &t, &l));
    CHECK(poulsback_texture_mipmap(&l, storage, 0, 1, 0, 0, false) < 0);
    printf("poulsback-texture: %u checks\n", checks);
    return 0;
}
