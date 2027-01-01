// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_texture_layout.h"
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

static uint32_t seed = 0x5eed1234u;

static uint32_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static void fill(uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        p[i] = (uint8_t)rnd();
}

static uint32_t minify(uint32_t v, uint32_t level)
{
    v >>= level;
    return v ? v : 1;
}

/* --- an independent model of the layout ------------------------------------ */

struct fmt {
    enum sgx535_texel_format format;
    uint32_t bytes, planes, element, block;
    enum sgx535_texture_hw_format hw;
};

static const struct fmt fmts[] = {
    {SGX535_TEXEL_R8G8B8A8_UNORM, 4, 1, 4, 1, SGX535_TEXFORMAT_B8G8R8A8},
    {SGX535_TEXEL_B8G8R8A8_UNORM, 4, 1, 4, 1, SGX535_TEXFORMAT_B8G8R8A8},
    {SGX535_TEXEL_B8G8R8X8_UNORM, 4, 1, 4, 1, SGX535_TEXFORMAT_B8G8R8A8},
    {SGX535_TEXEL_B5G6R5_UNORM, 2, 1, 2, 1, SGX535_TEXFORMAT_R5G6B5},
    {SGX535_TEXEL_B4G4R4A4_UNORM, 2, 1, 2, 1, SGX535_TEXFORMAT_A4R4G4B4},
    {SGX535_TEXEL_B5G5R5A1_UNORM, 2, 1, 2, 1, SGX535_TEXFORMAT_A1R5G5B5},
    {SGX535_TEXEL_U8, 1, 1, 1, 1, SGX535_TEXFORMAT_U8},
    {SGX535_TEXEL_U8U8, 2, 1, 2, 1, SGX535_TEXFORMAT_U88},
    {SGX535_TEXEL_R16G16B16A16_FLOAT, 8, 2, 4, 1, SGX535_TEXFORMAT_F1616},
    {SGX535_TEXEL_R32G32B32A32_FLOAT, 16, 4, 4, 1, SGX535_TEXFORMAT_F32},
    {SGX535_TEXEL_R32_FLOAT, 4, 1, 4, 1, SGX535_TEXFORMAT_F32},
    {SGX535_TEXEL_DXT1, 8, 1, 8, 4, SGX535_TEXFORMAT_DXT1},
    {SGX535_TEXEL_DXT3, 16, 1, 16, 4, SGX535_TEXFORMAT_DXT3},
    {SGX535_TEXEL_DXT5, 16, 1, 16, 4, SGX535_TEXFORMAT_DXT5},
};
#define NFMTS (sizeof(fmts) / sizeof(fmts[0]))

/* Element index of (x, y, z) in a twiddled grid, one bit at a time:
 * y0 x0 z0 y1 x1 z1 ..., an axis skipped once its size is reached. */
static uint32_t twiddle(uint32_t x, uint32_t y, uint32_t z, uint32_t gx, uint32_t gy, uint32_t gz)
{
    uint32_t out = 0, pos = 0, i;
    for (i = 0; i < 12; i++) {
        if ((1u << i) < gy)
            out |= (y >> i & 1u) << pos++;
        if ((1u << i) < gx)
            out |= (x >> i & 1u) << pos++;
        if ((1u << i) < gz)
            out |= (z >> i & 1u) << pos++;
    }
    return out;
}

/* Byte offset of element (ex, ey, ez) of level, face, plane, from the
 * layout's sizes alone (level and face steps recomputed here). */
static uint32_t model_offset(const struct sgx535_texture_layout *l, const struct fmt *f,
                             uint32_t plane, uint32_t face, uint32_t level, uint32_t ex,
                             uint32_t ey, uint32_t ez)
{
    uint32_t lv, off = 0, face_bytes = 0, plane_bytes, gx, gy, gz, bytes;
    bool stride = l->type == SGX535_TEXTYPE_STRIDE;
    for (lv = 0; lv < l->levels; lv++) {
        gx = (minify(l->width, lv) + f->block - 1) / f->block;
        gy = (minify(l->height, lv) + f->block - 1) / f->block;
        gz = l->target == SGX535_TEXTURE_3D ? minify(l->depth, lv) : 1;
        bytes = stride ? ((gx + 31) / 32 * 32) * gy * f->element : gx * gy * gz * f->element;
        if (lv < level)
            off += bytes;
        face_bytes += bytes;
    }
    if (l->target == SGX535_TEXTURE_CUBE && l->levels > 1 &&
        l->width > (f->element == 1 || f->block > 1 ? 16 : 8))
        face_bytes = (face_bytes + 2047) / 2048 * 2048; /* a mipmapped cube's face step */
    plane_bytes = (face_bytes * l->faces + 63) / 64 * 64;
    gx = (minify(l->width, level) + f->block - 1) / f->block;
    gy = (minify(l->height, level) + f->block - 1) / f->block;
    gz = l->target == SGX535_TEXTURE_3D ? minify(l->depth, level) : 1;
    off += plane * plane_bytes + face * face_bytes;
    if (stride)
        return off + ey * ((gx + 31) / 32 * 32) * f->element + ex * f->element;
    return off + twiddle(ex, ey, ez, gx, gy, gz) * f->element;
}

/* The stored bytes of one linear element (plane p), per format. */
static void model_store(const struct fmt *f, const uint8_t *s, uint32_t plane, uint8_t *out)
{
    switch (f->format) {
    case SGX535_TEXEL_R8G8B8A8_UNORM:
        out[0] = s[2];
        out[1] = s[1];
        out[2] = s[0];
        out[3] = s[3];
        break;
    case SGX535_TEXEL_B8G8R8X8_UNORM:
        memcpy(out, s, 3);
        out[3] = 255;
        break;
    default:
        memcpy(out, s + plane * f->element, f->element);
        break;
    }
}

/* What a readback in the layout's own format returns for linear element s. */
static void model_back(const struct fmt *f, uint8_t *s)
{
    if (f->format == SGX535_TEXEL_B8G8R8X8_UNORM)
        s[3] = 255;
}

/* --- EMGD texture layout vectors ------------------------------------------ */

static void emgd_layouts(void)
{
    static const uint32_t chain64[] = {0, 0x4000, 0x5000, 0x5400, 0x5500, 0x5540, 0x5550};
    struct sgx535_texture_layout l;
    uint32_t i, k;

    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_R8G8B8A8_UNORM, 64, 64, 1,
                                     6, false) == SGX535_TEXTURE_OK);
    CHECK(l.type == SGX535_TEXTYPE_2D && l.hw_format == SGX535_TEXFORMAT_B8G8R8A8);
    CHECK(l.levels == 7 && l.face_bytes == 0x5554 && !l.chan_replicate);
    for (i = 0; i < 7; i++)
        CHECK(sgx535_texture_offset(&l, 0, 0, i) == chain64[i]);
    /* A partial chain (MAX_LEVEL 2) still stores the whole chain. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_R8G8B8A8_UNORM, 128, 128,
                                     1, 2, false) == SGX535_TEXTURE_OK);
    CHECK(l.levels == 8 && l.face_bytes == 0x15554);
    /* 64x16: x steps 8, 32, 128, 512, 1024, 2048 bytes; y 4, 16, 64, 256; levels
     * at +0x1000, +0x1400, +0x1500. 16x64 transposed. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_R8G8B8A8_UNORM, 64, 16, 1,
                                     6, false) == SGX535_TEXTURE_OK);
    CHECK(l.level_offset[1] == 0x1000 && l.level_offset[2] == 0x1400 &&
          l.level_offset[3] == 0x1500 && l.face_bytes == 0x155c);
    for (k = 0; k < 6; k++)
        CHECK(4 * twiddle(1u << k, 0, 0, 64, 16, 1) == (k < 4 ? 8u << 2 * k : 1024u << (k - 4)));
    for (k = 0; k < 4; k++) {
        CHECK(4 * twiddle(0, 1u << k, 0, 64, 16, 1) == 4u << 2 * k);
        CHECK(4 * twiddle(1u << k, 0, 0, 16, 64, 1) == 8u << 2 * k);
    }
    CHECK(4 * twiddle(0, 16, 0, 16, 64, 1) == 1024 && 4 * twiddle(0, 32, 0, 16, 64, 1) == 2048);
    /* Cube 16x16 RGBA8: faces 1 KiB apart, 0x1800 in all. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_R8G8B8A8_UNORM, 16, 16,
                                     1, 0, false) == SGX535_TEXTURE_OK);
    CHECK(l.type == SGX535_TEXTYPE_CEM && l.faces == 6 && l.size == 0x1800);
    for (i = 0; i < 6; i++)
        CHECK(sgx535_texture_offset(&l, 0, i, 0) == 0x400 * i);
    /* Mipmapped cubes above 8x8 step faces in 2048 bytes: 32x32 RGBA8's 5460
     * bytes of levels take 6144 (face 5 at 30720, its level 1 4096 on); 8x8's
     * 340 stay packed. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_R8G8B8A8_UNORM, 32, 32,
                                     1, 5, false) == SGX535_TEXTURE_OK);
    CHECK(l.levels == 6 && l.face_bytes == 6144 && l.size == 6u * 6144u &&
          sgx535_texture_offset(&l, 0, 5, 0) == 30720 &&
          sgx535_texture_offset(&l, 0, 5, 1) == 30720 + 4096);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_R8G8B8A8_UNORM, 8, 8, 1,
                                     3, false) == SGX535_TEXTURE_OK);
    CHECK(l.face_bytes == 340 && sgx535_texture_offset(&l, 0, 1, 0) == 340);
    /* 1-byte texels pack through 16x16 and step 2048 above it: a 16x16 U8 cube's 341 bytes of
     * levels are the face step (face 5 at 1705); 32x32's 1365 take 2048. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8, 16, 16, 1, 4,
                                     false) == SGX535_TEXTURE_OK);
    CHECK(l.levels == 5 && l.face_bytes == 341 && sgx535_texture_offset(&l, 0, 5, 0) == 1705 &&
          sgx535_texture_offset(&l, 0, 5, 1) == 1705 + 256);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8, 32, 32, 1, 5,
                                     false) == SGX535_TEXTURE_OK);
    CHECK(l.levels == 6 && l.face_bytes == 2048 && sgx535_texture_offset(&l, 0, 5, 0) == 10240);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8U8, 16, 16, 1, 4,
                                     false) == SGX535_TEXTURE_OK);
    CHECK(l.levels == 5 && l.face_bytes == 2048);
    /* 16^3 chain 0x4924; texel 4 is z = 1. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_3D, SGX535_TEXEL_R8G8B8A8_UNORM, 16, 16, 16,
                                     4, false) == SGX535_TEXTURE_OK);
    CHECK(l.type == SGX535_TEXTYPE_3D && l.levels == 5 && l.face_bytes == 0x4924);
    CHECK(twiddle(0, 1, 0, 16, 16, 16) == 1 && twiddle(1, 0, 0, 16, 16, 16) == 2 &&
          twiddle(0, 0, 1, 16, 16, 16) == 4);
    /* NPOT: stride, 32-texel rows: 100x60 RGBA8 512-byte rows. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_R8G8B8A8_UNORM, 100, 60, 1,
                                     0, false) == SGX535_TEXTURE_OK);
    CHECK(l.type == SGX535_TEXTYPE_STRIDE && l.level_pitch[0] == 512 && l.size == 0x7800);
    /* NPOT DXT: never stride blocks; encoded, its RGBA8 stride levels first,
     * then its blocks. Power-of-two sizes and other formats are refused. */
    CHECK(sgx535_texture_layout_encoded(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_DXT5, 36, 20, 2) ==
          SGX535_TEXTURE_OK);
    CHECK(l.type == SGX535_TEXTYPE_STRIDE && l.hw_format == SGX535_TEXFORMAT_B8G8R8A8 &&
          l.block == 1 && l.format == SGX535_TEXEL_R8G8B8A8_UNORM &&
          l.encoded == SGX535_TEXEL_DXT5 && l.encoded_block_bytes == 16 && l.levels == 6 &&
          l.level_pitch[0] == 64u * 4u && l.encoded_offset[0] >= l.plane_bytes &&
          l.encoded_offset[1] == l.encoded_offset[0] + 9u * 5u * 16u && l.size % 64u == 0);
    CHECK(sgx535_texture_layout_encoded(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_DXT1, 32, 32, 0) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_encoded(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 36, 20,
                                        0) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_encoded(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_DXT1, 4096, 3, 0) ==
          SGX535_TEXTURE_INVALID);
    /* an NPOT DXT cube: a padded RGBA8 cube (16x16 stored for 12x12), its six faces' 3x3 blocks
     * after it; a 3D one and a POT cube are refused */
    CHECK(sgx535_texture_layout_encoded(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_DXT5, 12, 12, 0) ==
          SGX535_TEXTURE_OK);
    CHECK(l.type == SGX535_TEXTYPE_CEM && l.format == SGX535_TEXEL_R8G8B8A8_UNORM &&
          l.faces == 6u && l.width == 16u && l.logical_width == 12u && l.levels == 1u &&
          l.encoded == SGX535_TEXEL_DXT5 && l.encoded_offset[0] >= 6u * l.face_bytes &&
          l.encoded_face_bytes == 3u * 3u * 16u &&
          l.size >= l.encoded_offset[0] + 6u * l.encoded_face_bytes && l.size % 64u == 0);
    /* mipmapped: a face's blocks of 12, 6, 3 and 1 texels together, then the next face's */
    CHECK(sgx535_texture_layout_encoded(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_DXT1, 12, 12, 1) ==
          SGX535_TEXTURE_OK);
    CHECK(l.type == SGX535_TEXTYPE_CEM && l.levels == 5u && l.width == 16u &&
          l.encoded_offset[0] >= 6u * l.face_bytes &&
          l.encoded_offset[1] == l.encoded_offset[0] + 9u * 8u &&
          l.encoded_offset[2] == l.encoded_offset[1] + 4u * 8u &&
          l.encoded_offset[3] == l.encoded_offset[2] + 8u &&
          l.encoded_face_bytes >= (9u + 4u + 1u + 1u) * 8u &&
          l.size >= l.encoded_offset[0] + 6u * l.encoded_face_bytes && l.size % 64u == 0);
    CHECK(sgx535_texture_layout_encoded(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_DXT1, 16, 16, 0) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_encoded(&l, SGX535_TEXTURE_3D, SGX535_TEXEL_DXT1, 12, 12, 0) ==
          SGX535_TEXTURE_INVALID);
    /* Planes: RGBA16F two F1616 textures, RGBA32F four F32, 0x1000 apart at 32x32. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_R16G16B16A16_FLOAT, 32, 32,
                                     1, 0, false) == SGX535_TEXTURE_OK);
    CHECK(l.planes == 2 && l.hw_format == SGX535_TEXFORMAT_F1616 &&
          sgx535_texture_offset(&l, 1, 0, 0) == 0x1000);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_R32G32B32A32_FLOAT, 32, 32,
                                     1, 0, false) == SGX535_TEXTURE_OK);
    CHECK(l.planes == 4 && sgx535_texture_offset(&l, 3, 0, 0) == 0x3000);
    /* U8/U88 replicate; DXT by 4x4 block: 32x32 DXT1 is 8x8 blocks of 8 bytes. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_U8U8, 32, 32, 1, 0,
                                     false) == SGX535_TEXTURE_OK);
    CHECK(l.chan_replicate && l.hw_format == SGX535_TEXFORMAT_U88);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_DXT1, 32, 32, 1, 5,
                                     false) == SGX535_TEXTURE_OK);
    CHECK(l.block == 4 && l.level_bytes[0] == 512 && l.level_bytes[2] == 32 &&
          l.level_bytes[3] == 8 && l.level_bytes[5] == 8 && l.face_bytes == 512 + 128 + 32 + 8 * 3);
}

static void dxt_cube_layouts(void)
{
    static const struct {
        enum sgx535_texel_format format;
        uint32_t side, levels, offsets[6], face, size;
    } cases[] = {
        {SGX535_TEXEL_DXT1, 8, 4, {0, 32, 40, 48}, 56, 384},
        {SGX535_TEXEL_DXT5, 8, 4, {0, 64, 80, 96}, 112, 704},
        {SGX535_TEXEL_DXT1, 16, 5, {0, 128, 160, 168, 176}, 184, 1152},
        {SGX535_TEXEL_DXT5, 16, 5, {0, 256, 320, 336, 352}, 368, 2240},
        {SGX535_TEXEL_DXT1, 32, 6, {0, 512, 640, 672, 680, 688}, 2048, 12288},
        {SGX535_TEXEL_DXT5, 32, 6, {0, 1024, 1280, 1344, 1360, 1376}, 2048, 12288},
    };
    struct sgx535_texture_layout l;
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, cases[c].format, cases[c].side,
                                         cases[c].side, 1, cases[c].levels - 1,
                                         false) == SGX535_TEXTURE_OK);
        CHECK(l.levels == cases[c].levels && l.face_bytes == cases[c].face &&
              l.size == cases[c].size);
        for (uint32_t face = 0; face < 6; face++)
            for (uint32_t level = 0; level < cases[c].levels; level++)
                CHECK(sgx535_texture_offset(&l, 0, face, level) ==
                      face * cases[c].face + cases[c].offsets[level]);
    }
}

static void refusals(void)
{
    struct sgx535_texture_layout l;
    struct sgx535_texture_box box = {0, 0, 0, 4, 4, 1};
    uint8_t storage[64], src[64];

    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_NONE, 4, 4, 1, 0, false) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_FORMAT_COUNT, 4, 4, 1, 0,
                                     false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_U8, 4096, 4, 1, 0,
                                     false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_U8, 0, 4, 1, 0, false) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_U8, 4, 4, 2, 0, false) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_3D, SGX535_TEXEL_U8, 512, 4, 4, 0, false) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_3D, SGX535_TEXEL_U8, 8, 8, 6, 0, false) ==
              SGX535_TEXTURE_OK &&
          l.depth == 8 && l.logical_depth == 6);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8, 8, 4, 1, 0, false) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8, 12, 11, 1, 0,
                                     false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8, 8, 8, 1, 0, true) ==
          SGX535_TEXTURE_INVALID);
    /* A cube is padded to a power of two only with one plane and no compression, and a stride
     * or 3D texture never is. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8, 12, 12, 1, 0,
                                     true) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_DXT1, 12, 12, 1, 0,
                                     false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_DXT5, 12, 12, 1, 2,
                                     false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_R16G16B16A16_FLOAT, 12,
                                     12, 1, 0, false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_R32G32B32A32_FLOAT, 12,
                                     12, 1, 0, false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8, 2049, 2049, 1, 0,
                                     false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_3D, SGX535_TEXEL_R16G16B16A16_FLOAT, 12, 12,
                                     12, 0, false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_DXT1, 12, 8, 1, 0,
                                     false) == SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_U8, 8, 8, 1, 4, false) ==
          SGX535_TEXTURE_INVALID);
    /* Boxes and format pairs. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_R8G8B8A8_UNORM, 4, 4, 1, 0,
                                     false) == SGX535_TEXTURE_OK);
    memset(src, 0, sizeof(src));
    CHECK(sgx535_texture_upload(&l, storage, 0, &box, SGX535_TEXEL_B8G8R8X8_UNORM, src, 16, 64) ==
          SGX535_TEXTURE_OK);
    CHECK(sgx535_texture_upload(&l, storage, 1, &box, SGX535_TEXEL_R8G8B8A8_UNORM, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_upload(&l, storage, 0, &box, SGX535_TEXEL_B5G6R5_UNORM, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_readback(&l, storage, 0, &box, SGX535_TEXEL_B5G6R5_UNORM, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    box.x = 1;
    CHECK(sgx535_texture_upload(&l, storage, 0, &box, SGX535_TEXEL_R8G8B8A8_UNORM, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    box.x = 0;
    box.depth = 2;
    CHECK(sgx535_texture_upload(&l, storage, 0, &box, SGX535_TEXEL_R8G8B8A8_UNORM, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    box.depth = 1;
    box.width = 0;
    CHECK(sgx535_texture_upload(&l, storage, 0, &box, SGX535_TEXEL_R8G8B8A8_UNORM, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    /* Neither upload nor readback converts between layouts of different stored form. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_B5G6R5_UNORM, 4, 4, 1, 0,
                                     false) == SGX535_TEXTURE_OK);
    box.width = 4;
    CHECK(sgx535_texture_upload(&l, storage, 0, &box, SGX535_TEXEL_R8G8B8A8_UNORM, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    CHECK(sgx535_texture_readback(&l, storage, 0, &box, SGX535_TEXEL_R8G8B8A8_UNORM, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    /* DXT boxes on block boundaries, or ending at the level's edge. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_DXT1, 8, 8, 1, 3, false) ==
          SGX535_TEXTURE_OK);
    box.x = 2;
    CHECK(sgx535_texture_upload(&l, storage, 0, &box, SGX535_TEXEL_DXT1, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    box.x = 4;
    box.width = 3;
    CHECK(sgx535_texture_upload(&l, storage, 0, &box, SGX535_TEXEL_DXT1, src, 16, 64) ==
          SGX535_TEXTURE_INVALID);
    box.x = 0;
    box.width = 2;
    box.height = 2;
    CHECK(sgx535_texture_upload(&l, storage, 2, &box, SGX535_TEXEL_DXT1, src, 8, 64) ==
          SGX535_TEXTURE_OK);
}

/* A rectangular NPOT volume's logical limits differ from the physical twiddle grid. */
static void padded_volume_layout(void)
{
    struct sgx535_texture_layout l;
    const struct fmt *f = &fmts[1];
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_3D, f->format, 9, 7, 3, 3, false) ==
          SGX535_TEXTURE_OK);
    CHECK(l.width == 16 && l.height == 8 && l.depth == 4 && l.logical_width == 9 &&
          l.logical_height == 7 && l.logical_depth == 3);
    uint8_t *storage = malloc(l.size), pixel[4] = {1, 2, 3, 4}, out[4] = {0};
    CHECK(storage != NULL);
    if (!storage)
        return;
    memset(storage, 0xa5, l.size);
    for (unsigned level = 0; level < 4; level++) {
        const unsigned w = minify(9, level), h = minify(7, level), d = minify(3, level);
        struct sgx535_texture_box box = {w - 1, h - 1, d - 1, 1, 1, 1};
        const uint32_t offset = model_offset(&l, f, 0, 0, level, box.x, box.y, box.z);
        CHECK(sgx535_texture_upload(&l, storage, level, &box, f->format, pixel, 4, 4) ==
              SGX535_TEXTURE_OK);
        CHECK(!memcmp(storage + offset, pixel, 4));
        CHECK(sgx535_texture_readback(&l, storage, level, &box, f->format, out, 4, 4) ==
              SGX535_TEXTURE_OK);
        CHECK(!memcmp(out, pixel, 4));
        box.z = d;
        CHECK(sgx535_texture_upload(&l, storage, level, &box, f->format, pixel, 4, 4) ==
              SGX535_TEXTURE_INVALID);
    }
    free(storage);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_3D, f->format, 9, 7, 3, 4, false) ==
          SGX535_TEXTURE_INVALID);
}

/* --- padded cubes -------------------------------------------------------------- */

/* A cube of a side N that is not a power of two is the stored cube of the next power of two P;
 * its logical level l (N >> l, at least 1) is the top-left corner of stored level l (P >> l),
 * and a transfer reaches no texel outside the logical level. */
static void padded_cubes(void)
{
    /* RGBA8: the stored chain's levels and its face step (340 bytes of levels pack, 1364, 5460
     * and 21844 round up to 2048), for the chain up to N's last level. */
    static const struct {
        uint32_t n, p, last, levels, face;
    } cubes[] = {{5, 8, 2, 4, 340},
                 {15, 16, 3, 5, 2048},
                 {21, 32, 4, 6, 6144},
                 {50, 64, 5, 7, 22528},
                 {63, 64, 5, 7, 22528}};
    struct sgx535_texture_layout l, pot;
    uint32_t c, chain, fi, lv, off;

    for (c = 0; c < sizeof(cubes) / sizeof(cubes[0]); c++)
        for (chain = 0; chain < 2; chain++) {
            const uint32_t n = cubes[c].n, p = cubes[c].p, last = chain ? cubes[c].last : 0;
            CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_R8G8B8A8_UNORM,
                                             n, n, 1, last, false) == SGX535_TEXTURE_OK);
            CHECK(l.type == SGX535_TEXTYPE_CEM && l.faces == 6 && l.width == p && l.height == p &&
                  l.logical_width == n && l.logical_height == n);
            CHECK(l.levels == (chain ? cubes[c].levels : 1u));
            CHECK(l.face_bytes == (chain ? cubes[c].face : p * p * 4u) &&
                  l.size == (6u * l.face_bytes + 63u) / 64u * 64u);
            for (lv = off = 0; lv < l.levels; lv++) {
                CHECK(l.level_offset[lv] == off && l.level_bytes[lv] == (p >> lv) * (p >> lv) * 4u);
                off += l.level_bytes[lv];
            }
            /* the words and addresses come from the stored cube alone: it is the power-of-two
             * cube of side P in all but its logical size */
            CHECK(sgx535_texture_layout_init(&pot, SGX535_TEXTURE_CUBE, SGX535_TEXEL_R8G8B8A8_UNORM,
                                             p, p, 1, last, false) == SGX535_TEXTURE_OK);
            CHECK(pot.logical_width == p && pot.logical_height == p && pot.levels == l.levels &&
                  pot.face_bytes == l.face_bytes && pot.size == l.size && pot.type == l.type &&
                  pot.hw_format == l.hw_format &&
                  !memcmp(pot.level_offset, l.level_offset, sizeof(l.level_offset)) &&
                  !memcmp(pot.level_bytes, l.level_bytes, sizeof(l.level_bytes)));
        }
    /* 15x15 RGBA8 of one level is the 16x16 cube, 1 KiB faces; a 63x63 chain of one-byte texels
     * (5461 bytes of 64x64 levels) steps faces by 6144. */
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_R8G8B8A8_UNORM, 15, 15,
                                     1, 0, false) == SGX535_TEXTURE_OK);
    CHECK(l.face_bytes == 1024 && l.size == 6144 && sgx535_texture_offset(&l, 0, 3, 0) == 3072);
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, SGX535_TEXEL_U8, 63, 63, 1, 5,
                                     false) == SGX535_TEXTURE_OK);
    CHECK(l.width == 64 && l.levels == 7 && l.level_offset[6] == 5460 && l.face_bytes == 6144 &&
          sgx535_texture_offset(&l, 0, 5, 6) == 5 * 6144 + 5460);

    /* Uploads fill each logical level's corner as the power-of-two model says and nothing around
     * it; readback returns the box; a box past the logical level is refused where the stored
     * level has room for it. */
    for (fi = 0; fi < NFMTS; fi++) {
        const struct fmt *f = &fmts[fi];
        if (f->block > 1 || f->planes > 1)
            continue;
        for (c = 0; c < sizeof(cubes) / sizeof(cubes[0]); c++)
            for (chain = 0; chain < 2; chain++) {
                const uint32_t n = cubes[c].n, last = chain ? cubes[c].last : 0;
                uint8_t *storage, *src, *back;
                bool *written, clean = true;
                CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_CUBE, f->format, n, n, 1, last,
                                                 false) == SGX535_TEXTURE_OK);
                storage = malloc(l.size);
                written = calloc(l.size, sizeof(bool));
                src = malloc((size_t)n * n * 6 * 4);
                back = malloc((size_t)n * n * 6 * 4);
                CHECK(storage && written && src && back);
                memset(storage, 0xa5, l.size);
                for (lv = 0; lv <= last; lv++) {
                    const uint32_t nl = minify(n, lv), row = nl * f->bytes, layer = row * nl;
                    const struct sgx535_texture_box box = {0, 0, 0, nl, nl, 6},
                                                    wide = {0, 0, 0, nl + 1, nl, 1},
                                                    tall = {0, 0, 0, nl, nl + 1, 1},
                                                    past = {nl, 0, 0, 1, 1, 1};
                    uint32_t x, y, z;
                    fill(src, (size_t)layer * 6);
                    CHECK(sgx535_texture_upload(&l, storage, lv, &box, f->format, src, row,
                                                layer) == SGX535_TEXTURE_OK);
                    CHECK(sgx535_texture_upload(&l, storage, lv, &wide, f->format, src, row,
                                                layer) == SGX535_TEXTURE_INVALID);
                    CHECK(sgx535_texture_upload(&l, storage, lv, &tall, f->format, src, row,
                                                layer) == SGX535_TEXTURE_INVALID);
                    CHECK(sgx535_texture_upload(&l, storage, lv, &past, f->format, src, row,
                                                layer) == SGX535_TEXTURE_INVALID);
                    CHECK(sgx535_texture_readback(&l, storage, lv, &wide, f->format, back, row,
                                                  layer) == SGX535_TEXTURE_INVALID);
                    for (z = 0; z < 6; z++)
                        for (y = 0; y < nl; y++)
                            for (x = 0; x < nl; x++) {
                                uint8_t expect[16];
                                off = model_offset(&l, f, 0, z, lv, x, y, 0);
                                model_store(f, src + z * layer + y * row + x * f->bytes, 0, expect);
                                CHECK(!memcmp(storage + off, expect, f->element));
                                memset(written + off, 1, f->element);
                            }
                    CHECK(sgx535_texture_readback(&l, storage, lv, &box, f->format, back, row,
                                                  layer) == SGX535_TEXTURE_OK);
                    for (z = 0; z < 6; z++)
                        for (y = 0; y < nl; y++)
                            for (x = 0; x < nl; x++) {
                                uint8_t *s = src + z * layer + y * row + x * f->bytes;
                                model_back(f, s);
                                CHECK(!memcmp(s, back + z * layer + y * row + x * f->bytes,
                                              f->bytes));
                            }
                }
                for (off = 0; off < l.size; off++)
                    clean &= written[off] || storage[off] == 0xa5;
                CHECK(clean);
                free(storage);
                free(written);
                free(src);
                free(back);
            }
    }
}

/* --- random round trips ----------------------------------------------------- */

static uint32_t pick_size(bool npot, uint32_t max)
{
    uint32_t v = 1u << (rnd() % 9);
    if (npot)
        v = 1 + rnd() % 300;
    return v > max ? max : v;
}

/* One random texture: every level and face uploaded whole, checked element by
 * element against the model, read back exactly; then random sub-boxes over
 * random contents, checked to change exactly their region. */
static void round_trip(const struct fmt *f, enum sgx535_texture_target target, bool npot)
{
    struct sgx535_texture_layout l;
    uint32_t w, h, d, last, level, i;
    uint8_t *storage, *before, *src, *back, *src_base, *back_base;
    bool stride = npot;

    w = pick_size(npot, target == SGX535_TEXTURE_3D ? 32 : 256);
    h = target == SGX535_TEXTURE_CUBE ? w : pick_size(npot, target == SGX535_TEXTURE_3D ? 32 : 256);
    d = target == SGX535_TEXTURE_3D ? pick_size(npot, 32) : 1;
    if (f->block > 1 && (w < 4 || h < 4))
        w = h = target == SGX535_TEXTURE_CUBE ? 8 : 16;
    if (target == SGX535_TEXTURE_2D && !npot && rnd() % 4 == 0)
        stride = !(f->block > 1);
    last = rnd() % 2 && (w > 1 || h > 1 || d > 1) ? 1 : 0;
    CHECK(sgx535_texture_layout_init(&l, target, f->format, w, h, d, last,
                                     stride && target == SGX535_TEXTURE_2D) == SGX535_TEXTURE_OK);
    CHECK(l.hw_format == f->hw && l.planes == f->planes && l.block == f->block);
    CHECK((l.type == SGX535_TEXTYPE_STRIDE) == (target == SGX535_TEXTURE_2D && stride));
    storage = malloc(l.size);
    before = malloc(l.size);
    i = ((w * 16 + 8) * h + 64) * (d > 6 ? d : 6);
    /* linear rows from any byte address: an element is one word load or store */
    src_base = malloc(i + 3);
    back_base = malloc(i + 3);
    CHECK(storage && before && src_base && back_base);
    src = src_base + rnd() % 4;
    back = back_base + rnd() % 4;
    fill(storage, l.size);
    for (level = 0; level < l.levels; level++) {
        uint32_t lw = minify(w, level), lh = minify(h, level);
        uint32_t ld = target == SGX535_TEXTURE_3D ? minify(d, level) : l.faces;
        uint32_t gx = (lw + f->block - 1) / f->block, gy = (lh + f->block - 1) / f->block;
        uint32_t stride_ = gx * f->bytes + rnd() % 8, layer = stride_ * gy + rnd() % 64;
        struct sgx535_texture_box box = {0, 0, 0, lw, lh, ld};
        uint32_t x, y, z, k;
        uint8_t expect[16];
        fill(src, (size_t)layer * ld);
        CHECK(sgx535_texture_upload(&l, storage, level, &box, f->format, src, stride_, layer) ==
              SGX535_TEXTURE_OK);
        for (z = 0; z < ld; z++)
            for (y = 0; y < gy; y++)
                for (x = 0; x < gx; x++)
                    for (k = 0; k < f->planes; k++) {
                        uint32_t face = target == SGX535_TEXTURE_CUBE ? z : 0;
                        uint32_t ez = target == SGX535_TEXTURE_3D ? z : 0;
                        uint32_t off = model_offset(&l, f, k, face, level, x, y, ez);
                        model_store(f, src + z * layer + y * stride_ + x * f->bytes, k, expect);
                        CHECK(off + f->element <= l.size);
                        CHECK(!memcmp(storage + off, expect, f->element));
                    }
        memset(back, 0xa5, (size_t)layer * ld);
        CHECK(sgx535_texture_readback(&l, storage, level, &box, f->format, back, stride_, layer) ==
              SGX535_TEXTURE_OK);
        for (z = 0; z < ld; z++)
            for (y = 0; y < gy; y++)
                for (x = 0; x < gx; x++) {
                    uint8_t *s = src + z * layer + y * stride_ + x * f->bytes;
                    uint8_t *b = back + z * layer + y * stride_ + x * f->bytes;
                    model_back(f, s);
                    CHECK(!memcmp(s, b, f->bytes));
                }
        CHECK(back[gx * f->bytes] == 0xa5 || stride_ == gx * f->bytes);
    }
    for (i = 0; i < 4; i++) {
        uint32_t lvl = rnd() % l.levels, lw = minify(w, lvl), lh = minify(h, lvl);
        uint32_t ld = target == SGX535_TEXTURE_3D ? minify(d, lvl) : l.faces;
        uint32_t bx = rnd() % lw, by = rnd() % lh, bz = rnd() % ld;
        uint32_t bw = 1 + rnd() % (lw - bx), bh = 1 + rnd() % (lh - by), bd = 1 + rnd() % (ld - bz);
        uint32_t s_, layer, x, y, z, ex, ey;
        struct sgx535_texture_box box, whole = {0, 0, 0, lw, lh, ld};
        uint8_t *full = malloc((size_t)lw * lh * ld * f->bytes + 16);
        uint8_t *full2 = malloc((size_t)lw * lh * ld * f->bytes + 16);
        uint32_t gx = (lw + f->block - 1) / f->block, gy = (lh + f->block - 1) / f->block;
        CHECK(full && full2);
        if (f->block > 1) {
            bx &= ~3u;
            by &= ~3u;
            bw = lw - bx < 4 ? lw - bx : (bw + 3) & ~3u;
            bh = lh - by < 4 ? lh - by : (bh + 3) & ~3u;
            bw = bw > lw - bx ? lw - bx : bw;
            bh = bh > lh - by ? lh - by : bh;
        }
        box = (struct sgx535_texture_box){bx, by, bz, bw, bh, bd};
        s_ = ((bw + f->block - 1) / f->block) * f->bytes + rnd() % 5;
        layer = s_ * ((bh + f->block - 1) / f->block) + rnd() % 9;
        fill(src, (size_t)layer * bd);
        CHECK(sgx535_texture_readback(&l, storage, lvl, &whole, f->format, full, gx * f->bytes,
                                      gx * gy * f->bytes) == SGX535_TEXTURE_OK);
        memcpy(before, storage, l.size);
        CHECK(sgx535_texture_upload(&l, storage, lvl, &box, f->format, src, s_, layer) ==
              SGX535_TEXTURE_OK);
        CHECK(sgx535_texture_readback(&l, storage, lvl, &whole, f->format, full2, gx * f->bytes,
                                      gx * gy * f->bytes) == SGX535_TEXTURE_OK);
        for (z = 0; z < ld; z++)
            for (ey = 0; ey < gy; ey++)
                for (ex = 0; ex < gx; ex++) {
                    uint8_t *got = full2 + ((size_t)z * gy + ey) * gx * f->bytes + ex * f->bytes;
                    uint8_t *old = full + ((size_t)z * gy + ey) * gx * f->bytes + ex * f->bytes;
                    x = ex * f->block;
                    y = ey * f->block;
                    if (z >= bz && z < bz + bd && x >= bx && x < bx + bw && y >= by &&
                        y < by + bh) {
                        uint8_t *s = src + (z - bz) * layer + (y - by) / f->block * s_ +
                                     (x - bx) / f->block * f->bytes;
                        model_back(f, s);
                        CHECK(!memcmp(got, s, f->bytes));
                    } else {
                        CHECK(!memcmp(got, old, f->bytes));
                    }
                }
        /* Bytes of other levels, faces and planes are untouched. */
        for (z = 0; z < l.planes * l.faces; z++) {
            uint32_t lo = sgx535_texture_offset(&l, z / l.faces, z % l.faces, lvl);
            memcpy(before + lo, storage + lo, l.level_bytes[lvl]);
        }
        CHECK(!memcmp(before, storage, l.size));
        free(full);
        free(full2);
    }
    free(storage);
    free(before);
    free(src_base);
    free(back_base);
}

static void round_trips(void)
{
    uint32_t i, n;
    for (n = 0; n < 6; n++)
        for (i = 0; i < NFMTS; i++) {
            round_trip(&fmts[i], SGX535_TEXTURE_2D, n % 2 && fmts[i].block == 1);
            round_trip(&fmts[i], SGX535_TEXTURE_CUBE, false);
            round_trip(&fmts[i], SGX535_TEXTURE_3D, false);
            if (fmts[i].planes == 1 && fmts[i].block == 1)
                round_trip(&fmts[i], SGX535_TEXTURE_3D, true);
        }
}

/* One power-of-two chain, whole: its levels lie on 4-byte boundaries (DOUTT2 holds the address from
 * bit 2) but a U8 chain's 1x1 last level when its largest side is its own. The level before it is
 * then 2x1x1 texels, so it lies two bytes past a boundary as the face's last byte, and the 4-byte
 * read from the boundary below ends one byte past the face, inside the plane's padding. Returns 1
 * for such a level. */
static unsigned tail_alignment(enum sgx535_texture_target target, enum sgx535_texel_format format,
                               uint32_t w, uint32_t h, uint32_t d)
{
    const uint32_t m = w > h ? (w > d ? w : d) : (h > d ? h : d);
    const bool own_largest = (w == m) + (h == m) + (d == m) == 1;
    struct sgx535_texture_layout l;
    uint32_t k, last = 0;
    while (m >> last > 1u)
        last++;
    CHECK(sgx535_texture_layout_init(&l, target, format, w, h, d, last, false) ==
          SGX535_TEXTURE_OK);
    for (k = 0; k + 1 < l.levels; k++)
        CHECK(l.level_offset[k] % 4u == 0);
    k = l.levels - 1;
    if (format != SGX535_TEXEL_U8 || !own_largest) {
        CHECK(l.level_offset[k] % 4u == 0);
        return 0;
    }
    CHECK(l.level_offset[k] % 4u == 2u && l.face_bytes % 4u == 3u);
    CHECK(l.level_offset[k] + 2u <= l.plane_bytes);
    return 1;
}

/* Over every shape within the limits (2D up to 2048, 3D up to 256): 132 2D and 612 3D U8 chains. */
static void u8_last_level_alignment(void)
{
    static const enum sgx535_texel_format formats[] = {
        SGX535_TEXEL_U8, SGX535_TEXEL_U8U8, SGX535_TEXEL_B5G6R5_UNORM, SGX535_TEXEL_R8G8B8A8_UNORM,
        SGX535_TEXEL_DXT1};
    unsigned two_d = 0, three_d = 0;
    for (unsigned f = 0; f < sizeof(formats) / sizeof(formats[0]); f++) {
        for (uint32_t w = 1; w <= SGX535_TEXTURE_MAX_SIZE; w <<= 1)
            for (uint32_t h = 1; h <= SGX535_TEXTURE_MAX_SIZE; h <<= 1)
                two_d += tail_alignment(SGX535_TEXTURE_2D, formats[f], w, h, 1);
        if (formats[f] == SGX535_TEXEL_DXT1)
            continue; /* no volume of blocks */
        for (uint32_t w = 1; w <= SGX535_TEXTURE_MAX_SIZE_3D; w <<= 1)
            for (uint32_t h = 1; h <= SGX535_TEXTURE_MAX_SIZE_3D; h <<= 1)
                for (uint32_t d = 1; d <= SGX535_TEXTURE_MAX_SIZE_3D; d <<= 1)
                    three_d += tail_alignment(SGX535_TEXTURE_3D, formats[f], w, h, d);
    }
    CHECK(two_d == 132u && three_d == 612u);
}

int main(void)
{
    emgd_layouts();
    dxt_cube_layouts();
    refusals();
    padded_volume_layout();
    round_trips();
    padded_cubes();
    u8_last_level_alignment();
    printf("PASS: sgx535 texture layout (%lu checks)\n", checks);
    return 0;
}
