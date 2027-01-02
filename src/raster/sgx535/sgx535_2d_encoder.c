// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// Interface contract: docs/hardware/2d.md

#include "sgx535_2d_encoder.h"

/* Block heads (bits 31:28). */
#define FENCE 0x70000000u
#define FLUSH 0xf0000000u
#define DST_SURF 0xa0000000u
#define SRC_SURF 0x90000000u
#define SRC_OFF 0x30000000u
#define BLIT 0x80000000u
/* BLIT bits 26:25: clockwise quarter turns. */
#define TURN_180 0x04000000u
#define COPY_COLOUR 0xffffffffu
/* An alpha control block: two factor words (alpha and colour), equal here, follow it. A BLIT that
 * names the pattern input (USE_PATTERN) carries no colour word. */
#define ALPHA_CONTROL 0x20000004u
#define ALPHA_ENABLE 0x00020000u
#define USE_PATTERN 0x00010000u
/* Factors: ONE times the source (bits 22:20 zero) and one minus source alpha (code 1 in bits 26:24,
 * inverted by bit 27) times the destination. */
#define FACTORS_OVER 0x09000000u
/* The project's allocation policy, not a hardware minimum. */
#define OFFSET_ALIGN 8u
/* Ternary ROP operand: pattern (bit 2 of the code index) or source (bit 1). */
#define PATTERN 2u
#define SOURCE 1u

/* After clipping: every value fits in 12 bits. */
struct geometry {
    uint32_t dst_x, dst_y, src_x, src_y, width, height;
};

/* Half-open, relative to the rectangle's origin. */
struct axis {
    int64_t lo, hi;
};

/* Surface word format code (bits 18:15), or 0 for an unknown format. */
static uint32_t format_code(enum sgx535_2d_raster_format format)
{
    switch (format) {
    case SGX535_2D_RASTER_ARGB8888:
        return 12u << 15;
    case SGX535_2D_RASTER_XRGB8888:
        return 11u << 15;
    case SGX535_2D_RASTER_RGB565:
        return 10u << 15;
    }
    return 0;
}

static uint32_t bytes_per_pixel(enum sgx535_2d_raster_format format)
{
    return format == SGX535_2D_RASTER_RGB565 ? 2u : 4u;
}

/* Every limit keeps the products below 2^32. */
static enum sgx535_2d_raster_status check_surface(const struct sgx535_2d_raster_surface *s)
{
    uint32_t row;

    if (!s->storage_id)
        return SGX535_2D_RASTER_UNPROVEN_ALIAS;
    if (!format_code(s->format))
        return SGX535_2D_RASTER_UNSUPPORTED;
    if (s->width - 1u >= SGX535_2D_RASTER_MAX_EXTENT ||
        s->height - 1u >= SGX535_2D_RASTER_MAX_EXTENT ||
        s->stride_bytes - 1u >= SGX535_2D_RASTER_MAX_STRIDE ||
        s->offset_bytes >= SGX535_2D_RASTER_ADDRESS_BYTES || !s->allocation_bytes ||
        s->allocation_bytes > SGX535_2D_RASTER_ADDRESS_BYTES - s->offset_bytes)
        return SGX535_2D_RASTER_OUT_OF_RANGE;
    if ((s->offset_bytes & (OFFSET_ALIGN - 1u)) ||
        (s->stride_bytes & (SGX535_2D_RASTER_STRIDE_ALIGN - 1u)))
        return SGX535_2D_RASTER_BAD_ALIGNMENT;
    row = s->width * bytes_per_pixel(s->format);
    if (row > s->stride_bytes || (s->height - 1u) * s->stride_bytes + row > s->allocation_bytes)
        return SGX535_2D_RASTER_OUT_OF_RANGE;
    return SGX535_2D_RASTER_OK;
}

/* One object is one view; different objects keep their allocations apart. */
static int identity_ok(const struct sgx535_2d_raster_surface *src,
                       const struct sgx535_2d_raster_surface *dst)
{
    if (src->storage_id == dst->storage_id)
        return src->offset_bytes == dst->offset_bytes &&
               src->allocation_bytes == dst->allocation_bytes && src->width == dst->width &&
               src->height == dst->height && src->stride_bytes == dst->stride_bytes;
    return src->offset_bytes + src->allocation_bytes <= dst->offset_bytes ||
           dst->offset_bytes + dst->allocation_bytes <= src->offset_bytes;
}

/* Keep origin + t inside [first, end). */
static void keep_inside(struct axis *a, int64_t origin, int64_t first, int64_t end)
{
    if (first - origin > a->lo)
        a->lo = first - origin;
    if (end - origin < a->hi)
        a->hi = end - origin;
}

/* Keep the source coordinate that offset t reads, FIRST + t or, turned, FIRST - t, inside
 * [0, limit). */
static void keep_source(struct axis *a, int64_t first, uint32_t limit, int turned)
{
    if (turned)
        keep_inside(a, -first, 1 - (int64_t)limit, 1);
    else
        keep_inside(a, first, 0, limit);
}

/* Clips src_rect, when src is given, and dst_rect together: each destination pixel keeps its source
 * pixel, which TURNED counts backwards from src_rect's far corner. src_x and src_y are the one the
 * first destination pixel reads. Returns 0 when nothing is left. */
static int clip_geometry(const struct sgx535_2d_raster_surface *src,
                         const struct sgx535_2d_raster_rect *src_rect, int turned,
                         const struct sgx535_2d_raster_surface *dst,
                         const struct sgx535_2d_raster_rect *dst_rect,
                         const struct sgx535_2d_raster_rect *clip, struct geometry *g)
{
    struct axis x = {0, dst_rect->width}, y = {0, dst_rect->height};
    int64_t first_x = 0, first_y = 0; /* the source pixel of offset (0, 0) */

    keep_inside(&x, dst_rect->x, 0, dst->width);
    keep_inside(&y, dst_rect->y, 0, dst->height);
    if (src) {
        first_x = turned ? (int64_t)src_rect->x + src_rect->width - 1 : src_rect->x;
        first_y = turned ? (int64_t)src_rect->y + src_rect->height - 1 : src_rect->y;
        keep_source(&x, first_x, src->width, turned);
        keep_source(&y, first_y, src->height, turned);
    }
    if (clip) {
        keep_inside(&x, dst_rect->x, clip->x, (int64_t)clip->x + clip->width);
        keep_inside(&y, dst_rect->y, clip->y, (int64_t)clip->y + clip->height);
    }
    if (x.lo >= x.hi || y.lo >= y.hi)
        return 0;
    g->dst_x = (uint32_t)(dst_rect->x + x.lo);
    g->dst_y = (uint32_t)(dst_rect->y + y.lo);
    g->src_x = (uint32_t)(turned ? first_x - x.lo : first_x + x.lo);
    g->src_y = (uint32_t)(turned ? first_y - y.lo : first_y + y.lo);
    g->width = (uint32_t)(x.hi - x.lo);
    g->height = (uint32_t)(y.hi - y.lo);
    return 1;
}

static uint32_t pair(uint32_t a, uint32_t b)
{
    return (a << 12) | b;
}

static uint32_t surface_word(uint32_t head, const struct sgx535_2d_raster_surface *s)
{
    return head | format_code(s->format) | s->stride_bytes;
}

/* Bit i of the code is GX function g applied to the operand bit
 * (i >> operand) & 1 and the destination bit i & 1. */
static uint32_t ternary_rop(enum sgx535_2d_raster_rop rop, uint32_t operand)
{
    uint32_t g = (uint32_t)rop, code = 0, i;

    for (i = 0; i < 8u; i++) {
        uint32_t s = (i >> operand) & 1u, d = i & 1u;
        code |= ((g >> (2u * (1u - s) + (1u - d))) & 1u) << i;
    }
    return code;
}

static uint32_t blit_word(uint32_t order, uint32_t code)
{
    return BLIT | (order << 23) | (code << 8) | code;
}

/* RGB565 field widened to 8 bits; the vacated low bits copy its lowest bit. */
static uint32_t widen(uint32_t field, uint32_t bits)
{
    uint32_t pad = 8u - bits;

    return (field << pad) | ((field & 1u) ? (1u << pad) - 1u : 0u);
}

/* The colour word is A8R8G8B8 whatever the destination format. */
static uint32_t fill_colour(enum sgx535_2d_raster_format format, uint32_t pixel)
{
    if (format == SGX535_2D_RASTER_ARGB8888)
        return pixel;
    if (format == SGX535_2D_RASTER_XRGB8888)
        return pixel | 0xff000000u;
    return 0xff000000u | (widen(pixel >> 11, 5) << 16) | (widen((pixel >> 5) & 63u, 6) << 8) |
           widen(pixel & 31u, 5);
}

enum sgx535_2d_raster_status sgx535_2d_raster_fill(const struct sgx535_2d_raster_surface *dst,
                                                   const struct sgx535_2d_raster_rect *rect,
                                                   const struct sgx535_2d_raster_rect *clip,
                                                   uint32_t pixel, enum sgx535_2d_raster_rop rop,
                                                   uint32_t *out, size_t capacity, size_t *written)
{
    enum sgx535_2d_raster_status status;
    struct geometry g;
    uint32_t code;

    if (!dst || !rect || !out || !written)
        return SGX535_2D_RASTER_INVALID_ARGUMENT;
    if ((uint32_t)rop > (uint32_t)SGX535_2D_RASTER_SET)
        return SGX535_2D_RASTER_UNSUPPORTED;
    status = check_surface(dst);
    if (status != SGX535_2D_RASTER_OK)
        return status;
    if (dst->format == SGX535_2D_RASTER_RGB565 && pixel > 0xffffu)
        return SGX535_2D_RASTER_OUT_OF_RANGE;
    if (!clip_geometry(NULL, NULL, 0, dst, rect, clip, &g)) {
        *written = 0;
        return SGX535_2D_RASTER_OK;
    }
    if (capacity < SGX535_2D_RASTER_FILL_WORDS)
        return SGX535_2D_RASTER_NO_SPACE;
    code = ternary_rop(rop, PATTERN);
    out[0] = FENCE;
    out[1] = surface_word(DST_SURF, dst);
    out[2] = (uint32_t)dst->offset_bytes;
    out[3] = blit_word(0, code);
    out[4] = fill_colour(dst->format, pixel);
    out[5] = pair(g.dst_x, g.dst_y);
    out[6] = pair(g.width, g.height);
    out[7] = FLUSH;
    *written = SGX535_2D_RASTER_FILL_WORDS;
    return SGX535_2D_RASTER_OK;
}

/* What a copy, a turned copy and an Over share: checks its arguments (known: whether the caller
 * takes its ROP), clips it into *g, which stays empty when nothing is left, and sets
 * *written. A turned copy and an Over read another object. */
static enum sgx535_2d_raster_status
transfer(int known, const struct sgx535_2d_raster_surface *src,
         const struct sgx535_2d_raster_rect *src_rect, int turned, int over,
         const struct sgx535_2d_raster_surface *dst, const struct sgx535_2d_raster_rect *dst_rect,
         const struct sgx535_2d_raster_rect *clip, const uint32_t *out, size_t capacity,
         size_t *written, struct geometry *g)
{
    const size_t words = over ? SGX535_2D_RASTER_OVER_WORDS : SGX535_2D_RASTER_COPY_WORDS;
    enum sgx535_2d_raster_status status;

    if (!src || !src_rect || !dst || !dst_rect || !out || !written)
        return SGX535_2D_RASTER_INVALID_ARGUMENT;
    if (!known)
        return SGX535_2D_RASTER_UNSUPPORTED;
    status = check_surface(src);
    if (status == SGX535_2D_RASTER_OK)
        status = check_surface(dst);
    if (status != SGX535_2D_RASTER_OK)
        return status;
    if (over ? src->format != SGX535_2D_RASTER_ARGB8888 || dst->format == SGX535_2D_RASTER_RGB565
             : src->format != dst->format)
        return SGX535_2D_RASTER_UNSUPPORTED;
    if (src_rect->width != dst_rect->width || src_rect->height != dst_rect->height)
        return SGX535_2D_RASTER_UNSUPPORTED;
    if (!identity_ok(src, dst) || ((over || turned) && src->storage_id == dst->storage_id))
        return SGX535_2D_RASTER_UNPROVEN_ALIAS;
    if (!clip_geometry(src, src_rect, turned, dst, dst_rect, clip, g)) {
        g->width = 0;
        *written = 0;
        return SGX535_2D_RASTER_OK;
    }
    if (capacity < words)
        return SGX535_2D_RASTER_NO_SPACE;
    *written = words;
    return SGX535_2D_RASTER_OK;
}

/* The source surface and the first pixel read: three words. */
static void emit_source(const struct sgx535_2d_raster_surface *src, const struct geometry *g,
                        uint32_t *out)
{
    out[0] = surface_word(SRC_SURF, src);
    out[1] = (uint32_t)src->offset_bytes;
    out[2] = SRC_OFF | pair(g->src_x, g->src_y);
}

/* The copy layout's eleven words. */
static void emit_copy(const struct sgx535_2d_raster_surface *src,
                      const struct sgx535_2d_raster_surface *dst, const struct geometry *g,
                      uint32_t blit, uint32_t *out)
{
    out[0] = FENCE;
    out[1] = surface_word(DST_SURF, dst);
    out[2] = (uint32_t)dst->offset_bytes;
    emit_source(src, g, out + 3);
    out[6] = blit;
    out[7] = COPY_COLOUR;
    out[8] = pair(g->dst_x, g->dst_y);
    out[9] = pair(g->width, g->height);
    out[10] = FLUSH;
}

enum sgx535_2d_raster_status sgx535_2d_raster_copy(const struct sgx535_2d_raster_surface *src,
                                                   const struct sgx535_2d_raster_rect *src_rect,
                                                   const struct sgx535_2d_raster_surface *dst,
                                                   const struct sgx535_2d_raster_rect *dst_rect,
                                                   const struct sgx535_2d_raster_rect *clip,
                                                   enum sgx535_2d_raster_rop rop, uint32_t *out,
                                                   size_t capacity, size_t *written)
{
    enum sgx535_2d_raster_status status;
    struct geometry g;
    uint32_t order = 0;
    status = transfer((uint32_t)rop <= (uint32_t)SGX535_2D_RASTER_SET, src, src_rect, 0, 0, dst,
                      dst_rect, clip, out, capacity, written, &g);
    if (status != SGX535_2D_RASTER_OK || !g.width)
        return status;
    /* Inside one view, run against the displacement from the far corner. Copy order 1 reverses x
     * and y, 2 only x, 3 only y. */
    if (src->storage_id == dst->storage_id) {
        int reverse_x = g.src_x < g.dst_x, reverse_y = g.src_y < g.dst_y;

        if (reverse_x) {
            g.src_x += g.width - 1u;
            g.dst_x += g.width - 1u;
        }
        if (reverse_y) {
            g.src_y += g.height - 1u;
            g.dst_y += g.height - 1u;
        }
        order = reverse_x ? (reverse_y ? 1u : 2u) : (reverse_y ? 3u : 0u);
    }
    emit_copy(src, dst, &g, blit_word(order, ternary_rop(rop, SOURCE)), out);
    return SGX535_2D_RASTER_OK;
}

/* An Over's thirteen words. */
static void emit_over(const struct sgx535_2d_raster_surface *src,
                      const struct sgx535_2d_raster_surface *dst, const struct geometry *g,
                      uint32_t *out)
{
    out[0] = FENCE;
    /* An XRGB8888 target blends as ARGB8888: its unused byte holds no defined value anyway. */
    out[1] = DST_SURF | format_code(SGX535_2D_RASTER_ARGB8888) | dst->stride_bytes;
    out[2] = (uint32_t)dst->offset_bytes;
    out[3] = ALPHA_CONTROL;
    out[4] = FACTORS_OVER;
    out[5] = FACTORS_OVER;
    emit_source(src, g, out + 6);
    out[9] = blit_word(0, ternary_rop(SGX535_2D_RASTER_COPY, SOURCE)) | ALPHA_ENABLE | USE_PATTERN;
    out[10] = pair(g->dst_x, g->dst_y);
    out[11] = pair(g->width, g->height);
    out[12] = FLUSH;
}

enum sgx535_2d_raster_status sgx535_2d_raster_between(
    enum sgx535_2d_raster_how how, const struct sgx535_2d_raster_surface *src,
    const struct sgx535_2d_raster_rect *src_rect, const struct sgx535_2d_raster_surface *dst,
    const struct sgx535_2d_raster_rect *dst_rect, const struct sgx535_2d_raster_rect *clip,
    uint32_t *out, size_t capacity, size_t *written)
{
    const int turned = how == SGX535_2D_RASTER_TURN, over = how == SGX535_2D_RASTER_OVER;
    struct geometry g;
    enum sgx535_2d_raster_status status = transfer(turned || over, src, src_rect, turned, over, dst,
                                                   dst_rect, clip, out, capacity, written, &g);

    if (status != SGX535_2D_RASTER_OK || !g.width)
        return status;
    if (over)
        emit_over(src, dst, &g, out);
    else
        emit_copy(src, dst, &g, blit_word(0, ternary_rop(SGX535_2D_RASTER_COPY, SOURCE)) | TURN_180,
                  out);
    return SGX535_2D_RASTER_OK;
}

int sgx535_2d_raster_clipped(const struct sgx535_2d_raster_surface *src,
                             const struct sgx535_2d_raster_rect *src_rect, int turned,
                             const struct sgx535_2d_raster_surface *dst,
                             const struct sgx535_2d_raster_rect *dst_rect,
                             const struct sgx535_2d_raster_rect *clip,
                             struct sgx535_2d_raster_rect *out)
{
    struct geometry g;

    if (!clip_geometry(src, src_rect, turned, dst, dst_rect, clip, &g))
        return 0;
    *out = (struct sgx535_2d_raster_rect){(int32_t)g.dst_x, (int32_t)g.dst_y, g.width, g.height};
    return 1;
}
