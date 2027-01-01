// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_texture_layout.h"
#include "sgx535_bytes.h"

#include <string.h>

/* Per-texel work is one table lookup per axis: each axis's twiddle (or stride) offsets are built
 * once per call, for the box only, by the scatter-increment ((v | ~mask) + 1) & mask. */

enum conversion {
    CV_NONE,
    CV_COPY8,
    CV_COPY16,
    CV_COPY32,
    CV_COPY64,
    CV_COPY128,
    CV_SWAP_RB, /* R8G8B8A8 <-> B8G8R8A8 */
    CV_OPAQUE,  /* B8G8R8X8 -> B8G8R8A8 */
    CV_PLANE32  /* one 32-bit plane of a wider texel */
};

struct texel_info {
    uint8_t hw_format; /* enum sgx535_texture_hw_format */
    uint8_t bytes;     /* linear bytes per texel or DXT block */
    uint8_t planes;
    uint8_t element; /* stored bytes per element of one plane */
    uint8_t block;
    uint8_t up;   /* enum conversion: linear -> stored */
    uint8_t down; /* stored -> linear, exact */
};

static const struct texel_info texels[SGX535_TEXEL_FORMAT_COUNT] = {
    [SGX535_TEXEL_R8G8B8A8_UNORM] = {SGX535_TEXFORMAT_B8G8R8A8, 4, 1, 4, 1, CV_SWAP_RB, CV_SWAP_RB},
    [SGX535_TEXEL_B8G8R8A8_UNORM] = {SGX535_TEXFORMAT_B8G8R8A8, 4, 1, 4, 1, CV_COPY32, CV_COPY32},
    [SGX535_TEXEL_B8G8R8X8_UNORM] = {SGX535_TEXFORMAT_B8G8R8A8, 4, 1, 4, 1, CV_OPAQUE, CV_COPY32},
    [SGX535_TEXEL_B5G6R5_UNORM] = {SGX535_TEXFORMAT_R5G6B5, 2, 1, 2, 1, CV_COPY16, CV_COPY16},
    [SGX535_TEXEL_B4G4R4A4_UNORM] = {SGX535_TEXFORMAT_A4R4G4B4, 2, 1, 2, 1, CV_COPY16, CV_COPY16},
    [SGX535_TEXEL_B5G5R5A1_UNORM] = {SGX535_TEXFORMAT_A1R5G5B5, 2, 1, 2, 1, CV_COPY16, CV_COPY16},
    [SGX535_TEXEL_U8] = {SGX535_TEXFORMAT_U8, 1, 1, 1, 1, CV_COPY8, CV_COPY8},
    [SGX535_TEXEL_U8U8] = {SGX535_TEXFORMAT_U88, 2, 1, 2, 1, CV_COPY16, CV_COPY16},
    [SGX535_TEXEL_R16G16B16A16_FLOAT] = {SGX535_TEXFORMAT_F1616, 8, 2, 4, 1, CV_PLANE32,
                                         CV_PLANE32},
    [SGX535_TEXEL_R32G32B32A32_FLOAT] = {SGX535_TEXFORMAT_F32, 16, 4, 4, 1, CV_PLANE32, CV_PLANE32},
    [SGX535_TEXEL_R32_FLOAT] = {SGX535_TEXFORMAT_F32, 4, 1, 4, 1, CV_COPY32, CV_COPY32},
    [SGX535_TEXEL_DXT1] = {SGX535_TEXFORMAT_DXT1, 8, 1, 8, 4, CV_COPY64, CV_COPY64},
    [SGX535_TEXEL_DXT3] = {SGX535_TEXFORMAT_DXT3, 16, 1, 16, 4, CV_COPY128, CV_COPY128},
    [SGX535_TEXEL_DXT5] = {SGX535_TEXFORMAT_DXT5, 16, 1, 16, 4, CV_COPY128, CV_COPY128},
};

/* What an SGX545 stores and names otherwise. */
static const struct texel_info tiled_texels[SGX535_TEXEL_FORMAT_COUNT] = {
    [SGX535_TEXEL_DXT1] = {SGX545_TEXFORMAT_DXT1, 8, 1, 8, 4, CV_COPY64, CV_COPY64},
    [SGX535_TEXEL_DXT3] = {SGX545_TEXFORMAT_DXT3, 16, 1, 16, 4, CV_COPY128, CV_COPY128},
    [SGX535_TEXEL_DXT5] = {SGX545_TEXFORMAT_DXT5, 16, 1, 16, 4, CV_COPY128, CV_COPY128},
};

/* FORMAT as a layout with tiles of at most TILE texels stores it. */
static const struct texel_info *texel(enum sgx535_texel_format format, uint32_t tile)
{
    if ((unsigned)format >= SGX535_TEXEL_FORMAT_COUNT || !texels[format].bytes)
        return NULL;
    return tile && tiled_texels[format].bytes ? &tiled_texels[format] : &texels[format];
}

static bool pot(uint32_t v)
{
    return v && !(v & (v - 1));
}

static uint32_t log2u(uint32_t v)
{
    uint32_t n = 0;
    while (v >>= 1)
        n++;
    return n;
}

static uint32_t minify(uint32_t size, uint32_t level)
{
    size >>= level;
    return size ? size : 1;
}

static uint32_t blocks(uint32_t texels_, uint32_t block)
{
    return (texels_ + block - 1) / block;
}

#define SGX545_TILE 16u /* the largest side of a tile, in texels */

static uint32_t padded(uint32_t size, uint32_t to)
{
    return (size + to - 1u) & ~(to - 1u);
}

/* The side, in elements, of the tiles of a level of GX x GY x GZ elements: the least side rounded
 * up to a power of two, at most MOST. */
static uint32_t tile_side(uint32_t most, uint32_t gx, uint32_t gy, uint32_t gz, bool volume)
{
    uint32_t least = gx < gy ? gx : gy, side = 1;
    if (volume && gz < least)
        least = gz;
    while (side < least && side < most)
        side <<= 1;
    return side;
}

/* TILE: the largest side of a tile in texels, 0 for a core without tiles (struct
 * sgx535_texture_layout). */
static enum sgx535_texture_status layout_init(uint32_t tile, struct sgx535_texture_layout *layout,
                                              enum sgx535_texture_target target,
                                              enum sgx535_texel_format format, uint32_t width,
                                              uint32_t height, uint32_t depth, uint32_t last_level,
                                              bool stride)
{
    const struct texel_info *t = texel(format, tile);
    uint32_t limit =
        target == SGX535_TEXTURE_3D ? SGX535_TEXTURE_MAX_SIZE_3D : SGX535_TEXTURE_MAX_SIZE;
    uint32_t largest, chain, level, offset = 0, logical_width = width, logical_height = height,
                                    logical_depth = depth;
    struct sgx535_texture_layout l;

    if (!t || !width || !height || !depth || width > limit || height > limit || depth > limit)
        return SGX535_TEXTURE_INVALID;
    if (target != SGX535_TEXTURE_3D && depth != 1)
        return SGX535_TEXTURE_INVALID;
    if (target == SGX535_TEXTURE_CUBE && width != height)
        return SGX535_TEXTURE_INVALID;
    if (!tile && target == SGX535_TEXTURE_2D && (!pot(width) || !pot(height)))
        stride = true;
    /* a padded cube (the header) */
    if (!tile && target == SGX535_TEXTURE_CUBE && !pot(width) && t->planes == 1 && t->block == 1)
        width = height = 1u << (log2u(width) + 1);
    if (!tile && target == SGX535_TEXTURE_3D && t->planes == 1 && t->block == 1) {
        if (!pot(width))
            width = 1u << (log2u(width) + 1);
        if (!pot(height))
            height = 1u << (log2u(height) + 1);
        if (!pot(depth))
            depth = 1u << (log2u(depth) + 1);
    }
    if (stride && (target != SGX535_TEXTURE_2D || t->block > 1))
        return SGX535_TEXTURE_INVALID;
    if (!tile && !stride && (!pot(width) || !pot(height) || !pot(depth)))
        return SGX535_TEXTURE_INVALID;
    largest = width > height ? width : height;
    largest = largest > depth ? largest : depth;
    chain = log2u(largest) + 1;
    if (target == SGX535_TEXTURE_3D) {
        uint32_t logical_largest = logical_width > logical_height ? logical_width : logical_height;
        logical_largest = logical_largest > logical_depth ? logical_largest : logical_depth;
        if (last_level > log2u(logical_largest))
            return SGX535_TEXTURE_INVALID;
    } else if (last_level >= chain) {
        return SGX535_TEXTURE_INVALID;
    }

    memset(&l, 0, sizeof(l));
    l.target = target;
    l.format = format;
    l.type = stride                          ? SGX535_TEXTYPE_STRIDE
             : target == SGX535_TEXTURE_CUBE ? SGX535_TEXTYPE_CEM
             : target == SGX535_TEXTURE_3D   ? SGX535_TEXTYPE_3D
                                             : SGX535_TEXTYPE_2D;
    l.tile = tile;
    l.hw_format = t->hw_format;
    l.chan_replicate =
        !tile && (t->hw_format == SGX535_TEXFORMAT_U8 || t->hw_format == SGX535_TEXFORMAT_U88);
    l.width = width;
    l.height = height;
    l.logical_width = logical_width;
    l.logical_height = logical_height;
    l.depth = depth;
    l.logical_depth = logical_depth;
    l.levels = last_level ? chain : 1;
    l.faces = target == SGX535_TEXTURE_CUBE ? 6 : 1;
    l.planes = t->planes;
    l.block = t->block;
    l.element_bytes = t->element;
    /* Below 2^30: at most 4 bytes per texel and plane, 2048^2 x 4/3 x 6 faces x 4 planes. */
    for (level = 0; level < l.levels; level++) {
        uint32_t gx = blocks(minify(width, level), t->block);
        uint32_t gy = blocks(minify(height, level), t->block);
        uint32_t gz = target == SGX535_TEXTURE_3D ? minify(depth, level) : 1;
        if (stride) {
            l.level_pitch[level] = ((gx + 31) & ~31u) * t->element;
            l.level_bytes[level] = l.level_pitch[level] * gy;
        } else {
            const bool volume = target == SGX535_TEXTURE_3D;
            const uint32_t side = tile ? tile_side(tile / t->block, gx, gy, gz, volume) : 1u;
            l.level_bytes[level] =
                padded(gx, side) * padded(gy, side) * (volume ? padded(gz, side) : 1u) * t->element;
        }
        l.level_offset[level] = offset;
        offset += l.level_bytes[level];
    }
    /* Mipmapped cube faces align above 8x8, or above 16x16 for 1-byte texels
     * and compressed blocks (HW-TEX-001). */
    if (target == SGX535_TEXTURE_CUBE && l.levels > 1 &&
        width > (t->element == 1 || t->block > 1 ? 16u : 8u))
        offset = (offset + 2047u) & ~2047u;
    else if (tile && target == SGX535_TEXTURE_CUBE && l.levels > 1)
        offset = (offset + 3u) & ~3u; /* the SGX545's unit steps in whole words in a chain */
    l.face_bytes = offset;
    l.plane_bytes = (offset * l.faces + 63) & ~63u;
    l.size = l.plane_bytes * l.planes;
    *layout = l;
    return SGX535_TEXTURE_OK;
}

enum sgx535_texture_status
sgx535_texture_layout_init(struct sgx535_texture_layout *layout, enum sgx535_texture_target target,
                           enum sgx535_texel_format format, uint32_t width, uint32_t height,
                           uint32_t depth, uint32_t last_level, bool stride)
{
    return layout_init(0, layout, target, format, width, height, depth, last_level, stride);
}

enum sgx535_texture_status
sgx545_texture_layout_init(struct sgx535_texture_layout *layout, enum sgx535_texture_target target,
                           enum sgx535_texel_format format, uint32_t width, uint32_t height,
                           uint32_t depth, uint32_t last_level, bool stride)
{
    return layout_init(SGX545_TILE, layout, target, format, width, height, depth, last_level,
                       stride);
}

/* The longest rows that the texture words hold: of an SGX535 12 bits of 4-byte units, less one, and
 * the TAG's own limit in pixels; of an SGX545 13 bits. */
#define PITCH_MAX 16384u
#define PITCH_MAX_TEXELS 8192u
#define TILED_PITCH_MAX 32768u

static enum sgx535_texture_status layout_pitched(uint32_t tile,
                                                 struct sgx535_texture_layout *layout,
                                                 enum sgx535_texel_format format, uint32_t width,
                                                 uint32_t height, uint32_t pitch)
{
    const struct texel_info *t = texel(format, tile);
    struct sgx535_texture_layout l;
    if (!layout || !t || t->planes != 1 || t->block != 1 ||
        layout_init(tile, &l, SGX535_TEXTURE_2D, format, width, height, 1, 0, true) !=
            SGX535_TEXTURE_OK)
        return SGX535_TEXTURE_INVALID;
    if (pitch != l.level_pitch[0]) {
        if (!pitch || (pitch & 3u) || pitch > (tile ? TILED_PITCH_MAX : PITCH_MAX) ||
            (!tile && pitch / t->element > PITCH_MAX_TEXELS) || pitch < width * t->element)
            return SGX535_TEXTURE_INVALID;
        l.explicit_pitch = true;
    }
    l.level_pitch[0] = pitch;
    l.level_bytes[0] = pitch * height;
    l.face_bytes = l.level_bytes[0];
    l.plane_bytes = l.level_bytes[0];
    l.size = l.level_bytes[0];
    *layout = l;
    return SGX535_TEXTURE_OK;
}

enum sgx535_texture_status sgx535_texture_layout_pitched(struct sgx535_texture_layout *layout,
                                                         enum sgx535_texel_format format,
                                                         uint32_t width, uint32_t height,
                                                         uint32_t pitch)
{
    return layout_pitched(0, layout, format, width, height, pitch);
}

enum sgx535_texture_status sgx545_texture_layout_pitched(struct sgx535_texture_layout *layout,
                                                         enum sgx535_texel_format format,
                                                         uint32_t width, uint32_t height,
                                                         uint32_t pitch)
{
    return layout_pitched(SGX545_TILE, layout, format, width, height, pitch);
}

enum sgx535_texture_status sgx535_texture_layout_encoded(struct sgx535_texture_layout *layout,
                                                         enum sgx535_texture_target target,
                                                         enum sgx535_texel_format format,
                                                         uint32_t width, uint32_t height,
                                                         uint32_t last_level)
{
    const struct texel_info *t = texel(format, 0);
    const bool cube = target == SGX535_TEXTURE_CUBE;
    struct sgx535_texture_layout l;
    uint32_t offset, level, face;
    if (!t || t->block == 1 || (pot(width) && pot(height)) || target == SGX535_TEXTURE_3D ||
        sgx535_texture_layout_init(&l, target, SGX535_TEXEL_R8G8B8A8_UNORM, width, height, 1,
                                   last_level, !cube) != SGX535_TEXTURE_OK)
        return SGX535_TEXTURE_INVALID;
    offset = l.size;
    for (face = 0; face < l.faces; face++)
        for (level = 0; level < l.levels; level++) {
            if (!face)
                l.encoded_offset[level] = offset;
            offset += blocks(minify(width, level), t->block) *
                      blocks(minify(height, level), t->block) * t->bytes;
        }
    l.encoded_face_bytes = (offset - l.size) / l.faces;
    l.encoded = format;
    l.encoded_block_bytes = t->bytes;
    l.size = (offset + 63) & ~63u;
    *layout = l;
    return SGX535_TEXTURE_OK;
}

uint32_t sgx535_texture_offset(const struct sgx535_texture_layout *layout, uint32_t plane,
                               uint32_t face, uint32_t level)
{
    return plane * layout->plane_bytes + face * layout->face_bytes + layout->level_offset[level];
}

struct region {
    uint32_t count[3];
    uint32_t tx[SGX535_TEXTURE_MAX_SIZE];
    uint32_t ty[SGX535_TEXTURE_MAX_SIZE];
    uint32_t tz[SGX535_TEXTURE_MAX_SIZE_3D];
};

/* The element offsets start, start + 1, ... scattered to mask's bits, times the element size (1 <<
 * shift). */
static void scatter(uint32_t *t, uint32_t start, uint32_t count, uint32_t mask, uint32_t shift)
{
    uint32_t v = 0, bit, i;
    for (bit = 1, i = start; i && bit; bit <<= 1) {
        if (mask & bit) {
            v |= i & 1 ? bit : 0;
            i >>= 1;
        }
    }
    for (i = 0; i < count; i++) {
        t[i] = v << shift;
        v = ((v | ~mask) + 1) & mask;
    }
}

/* The element offsets start, start + 1, ... of an axis across tiles of 1 << TILE_SHIFT elements a
 * side: inside a tile scattered to MASK's bits, from one tile to the next STEP elements. */
static void across_tiles(uint32_t *t, uint32_t start, uint32_t count, uint32_t tile_shift,
                         uint32_t mask, uint32_t step, uint32_t shift)
{
    const uint32_t last = (1u << tile_shift) - 1u;
    uint32_t inside[SGX545_TILE], i;
    scatter(inside, 0, last + 1u, mask, 0);
    for (i = 0; i < count; i++)
        t[i] = (((start + i) >> tile_shift) * step + inside[(start + i) & last]) << shift;
}

static void linear(uint32_t *t, uint32_t start, uint32_t count, uint32_t step)
{
    uint32_t i;
    for (i = 0; i < count; i++)
        t[i] = (start + i) * step;
}

/* R's tables from element AT for a level of GX x GY x GZ elements in tiles: the tiles in rows, the
 * rows in slices, inside one the bits of y, x and z in turn from the lowest. */
static void tiles(const struct sgx535_texture_layout *l, uint32_t gx, uint32_t gy, uint32_t gz,
                  const uint32_t at[3], uint32_t shift, struct region *r)
{
    const bool volume = l->target == SGX535_TEXTURE_3D;
    const uint32_t side = tile_side(l->tile / l->block, gx, gy, gz, volume),
                   tile_shift = log2u(side), axes = volume ? 3 : 2, tile = 1u << axes * tile_shift,
                   row = tile * (padded(gx, side) / side), slice = row * (padded(gy, side) / side);
    uint32_t y = 0, bit;
    for (bit = 0; bit < tile_shift; bit++)
        y |= 1u << axes * bit;
    across_tiles(r->tx, at[0], r->count[0], tile_shift, y << 1, tile, shift);
    across_tiles(r->ty, at[1], r->count[1], tile_shift, y, row, shift);
    if (volume)
        across_tiles(r->tz, at[2], r->count[2], tile_shift, y << 2, slice, shift);
}

static bool region(const struct sgx535_texture_layout *l, uint32_t level,
                   const struct sgx535_texture_box *box, struct region *r)
{
    uint32_t lw, lh, ld, gx, gy, gz, x0, y0, shift;

    if (level >= l->levels || !box->width || !box->height || !box->depth)
        return false;
    lw = minify(l->logical_width, level);
    lh = minify(l->logical_height, level);
    ld = l->target == SGX535_TEXTURE_3D ? minify(l->logical_depth, level) : l->faces;
    if (box->x >= lw || box->width > lw - box->x || box->y >= lh || box->height > lh - box->y ||
        box->z >= ld || box->depth > ld - box->z)
        return false;
    if (l->block > 1 && (box->x % l->block || box->y % l->block ||
                         (box->width % l->block && box->x + box->width != lw) ||
                         (box->height % l->block && box->y + box->height != lh)))
        return false;
    gx = blocks(minify(l->width, level), l->block);
    gy = blocks(minify(l->height, level), l->block);
    gz = l->target == SGX535_TEXTURE_3D ? minify(l->depth, level) : 1;
    x0 = box->x / l->block;
    y0 = box->y / l->block;
    r->count[0] = blocks(box->width, l->block);
    r->count[1] = blocks(box->height, l->block);
    r->count[2] = box->depth;
    shift = log2u(l->element_bytes);
    if (l->type == SGX535_TEXTYPE_STRIDE) {
        linear(r->tx, x0, r->count[0], l->element_bytes);
        linear(r->ty, y0, r->count[1], l->level_pitch[level]);
    } else if (l->tile) {
        tiles(l, gx, gy, gz, (const uint32_t[]){x0, y0, box->z}, shift, r);
    } else {
        uint32_t lx = log2u(gx), ly = log2u(gy), lz = log2u(gz), mx = 0, my = 0, mz = 0;
        uint32_t i, pos = 0;
        for (i = 0; i < 12; i++) {
            if (i < ly)
                my |= 1u << pos++;
            if (i < lx)
                mx |= 1u << pos++;
            if (i < lz)
                mz |= 1u << pos++;
        }
        scatter(r->tx, x0, r->count[0], mx, shift);
        scatter(r->ty, y0, r->count[1], my, shift);
        if (l->target == SGX535_TEXTURE_3D)
            scatter(r->tz, box->z, r->count[2], mz, shift);
    }
    if (l->target != SGX535_TEXTURE_3D)
        linear(r->tz, box->z, r->count[2], l->face_bytes);
    return true;
}

static inline uint16_t ld16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void st16(uint8_t *p, uint32_t v)
{
    uint16_t w = (uint16_t)v;
    memcpy(p, &w, sizeof(w));
}

static inline uint32_t swap_rb(uint32_t v)
{
    return (v & 0xff00ff00u) | (v >> 16 & 0xffu) | (v & 0xffu) << 16;
}

/* Linear src (element step bytes, plane offset off) -> stored elements at d + t[x]. */
static void put_row(enum conversion cv, uint8_t *d, const uint32_t *t, const uint8_t *s, uint32_t n,
                    uint32_t step, uint32_t off)
{
    uint32_t x;
    switch (cv) {
    case CV_COPY8:
        for (x = 0; x < n; x++)
            d[t[x]] = s[x];
        break;
    case CV_COPY16:
        for (x = 0; x < n; x++)
            st16(d + t[x], ld16(s + 2 * x));
        break;
    case CV_COPY32:
        for (x = 0; x < n; x++)
            st32(d + t[x], ld32(s + 4 * x));
        break;
    case CV_COPY64:
        for (x = 0; x < n; x++)
            memcpy(d + t[x], s + 8 * x, 8);
        break;
    case CV_COPY128:
        for (x = 0; x < n; x++)
            memcpy(d + t[x], s + 16 * x, 16);
        break;
    case CV_SWAP_RB:
        for (x = 0; x < n; x++)
            st32(d + t[x], swap_rb(ld32(s + 4 * x)));
        break;
    case CV_OPAQUE:
        for (x = 0; x < n; x++)
            st32(d + t[x], ld32(s + 4 * x) | 0xff000000u);
        break;
    case CV_PLANE32:
        for (x = 0; x < n; x++)
            st32(d + t[x], ld32(s + step * x + off));
        break;
    default:
        break;
    }
}

/* Stored elements at s + t[x] -> linear d (element step bytes, plane offset off). */
static void get_row(enum conversion cv, uint8_t *d, const uint8_t *s, const uint32_t *t, uint32_t n,
                    uint32_t step, uint32_t off)
{
    uint32_t x;
    switch (cv) {
    case CV_COPY8:
        for (x = 0; x < n; x++)
            d[x] = s[t[x]];
        break;
    case CV_COPY16:
        for (x = 0; x < n; x++)
            st16(d + 2 * x, ld16(s + t[x]));
        break;
    case CV_COPY32:
        for (x = 0; x < n; x++)
            st32(d + 4 * x, ld32(s + t[x]));
        break;
    case CV_COPY64:
        for (x = 0; x < n; x++)
            memcpy(d + 8 * x, s + t[x], 8);
        break;
    case CV_COPY128:
        for (x = 0; x < n; x++)
            memcpy(d + 16 * x, s + t[x], 16);
        break;
    case CV_SWAP_RB:
        for (x = 0; x < n; x++)
            st32(d + 4 * x, swap_rb(ld32(s + t[x])));
        break;
    case CV_PLANE32:
        for (x = 0; x < n; x++)
            st32(d + step * x + off, ld32(s + t[x]));
        break;
    default:
        break;
    }
}

static enum sgx535_texture_status transfer(const struct sgx535_texture_layout *l, uint8_t *storage,
                                           uint32_t level, const struct sgx535_texture_box *box,
                                           enum sgx535_texel_format format, uint8_t *data,
                                           uint32_t stride, uint32_t layer_stride, bool upload)
{
    const struct texel_info *t = texel(format, l->tile);
    struct region r;
    enum conversion cv;
    uint32_t plane, z, y, step;

    if (!t || !storage || !data)
        return SGX535_TEXTURE_INVALID;
    cv = t->hw_format == l->hw_format && t->planes == l->planes
             ? (enum conversion)(upload ? t->up : t->down)
             : CV_NONE;
    if (cv == CV_NONE || !region(l, level, box, &r))
        return SGX535_TEXTURE_INVALID;
    step = t->bytes;
    for (plane = 0; plane < l->planes; plane++) {
        uint8_t *base = storage + l->level_offset[level] + plane * l->plane_bytes;
        for (z = 0; z < r.count[2]; z++) {
            for (y = 0; y < r.count[1]; y++) {
                uint8_t *row = base + r.tz[z] + r.ty[y];
                uint8_t *lin = data + z * layer_stride + y * stride;
                if (upload)
                    put_row(cv, row, r.tx, lin, r.count[0], step, plane * 4);
                else
                    get_row(cv, lin, row, r.tx, r.count[0], step, plane * 4);
            }
        }
    }
    return SGX535_TEXTURE_OK;
}

bool sgx535_texture_axes(const struct sgx535_texture_layout *layout, uint32_t level, uint32_t *tx,
                         uint32_t *ty, uint32_t *tz)
{
    struct region r;
    if (level >= layout->levels)
        return false;
    const struct sgx535_texture_box whole = {
        0,
        0,
        0,
        minify(layout->logical_width, level),
        minify(layout->logical_height, level),
        layout->target == SGX535_TEXTURE_3D ? minify(layout->logical_depth, level) : layout->faces};
    if (layout->block > 1 || !region(layout, level, &whole, &r))
        return false;
    memcpy(tx, r.tx, whole.width * sizeof(*tx));
    memcpy(ty, r.ty, whole.height * sizeof(*ty));
    memcpy(tz, r.tz, whole.depth * sizeof(*tz));
    return true;
}

enum sgx535_texture_status
sgx535_texture_upload(const struct sgx535_texture_layout *layout, void *storage, uint32_t level,
                      const struct sgx535_texture_box *box, enum sgx535_texel_format src_format,
                      const void *src, uint32_t src_stride, uint32_t src_layer_stride)
{
    return transfer(layout, storage, level, box, src_format, (uint8_t *)(uintptr_t)src, src_stride,
                    src_layer_stride, true);
}

enum sgx535_texture_status sgx535_texture_readback(const struct sgx535_texture_layout *layout,
                                                   const void *storage, uint32_t level,
                                                   const struct sgx535_texture_box *box,
                                                   enum sgx535_texel_format dst_format, void *dst,
                                                   uint32_t dst_stride, uint32_t dst_layer_stride)
{
    return transfer(layout, (uint8_t *)(uintptr_t)storage, level, box, dst_format, dst, dst_stride,
                    dst_layer_stride, false);
}
