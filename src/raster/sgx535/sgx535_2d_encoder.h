// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// Interface contract: docs/hardware/2d.md

#ifndef SGX535_2D_ENCODER_H
#define SGX535_2D_ENCODER_H

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

/* One fill, copy or Over as the SGX535 2D core's slave-port words. Every command is FENCE ... FLUSH
 * and stands alone; its size word is the second-last word. */
#define SGX535_2D_RASTER_FILL_WORDS 8u
#define SGX535_2D_RASTER_COPY_WORDS 11u
#define SGX535_2D_RASTER_OVER_WORDS 13u
#define SGX535_2D_RASTER_MAX_WORDS SGX535_2D_RASTER_OVER_WORDS
/* Offsets are relative to TWOD_REQ_BASE, inside this domain. */
#define SGX535_2D_RASTER_ADDRESS_BYTES 0x10000000ull
/* The core reads the 15-bit stride field as signed (HW-2D-002). */
#define SGX535_2D_RASTER_MAX_STRIDE 16383u
/* Positions and sizes are 12-bit fields. */
#define SGX535_2D_RASTER_MAX_EXTENT 4095u
/* The project's allocation policy for strides, not a hardware minimum. SUBMIT_2D publishes both
 * as POULSBACK_2D_MAX_DIM and POULSBACK_2D_STRIDE_ALIGN (test_poulsback_frame_pbe.c checks they
 * agree). */
#define SGX535_2D_RASTER_STRIDE_ALIGN 128u

enum sgx535_2d_raster_format {
    SGX535_2D_RASTER_ARGB8888 = 1,
    SGX535_2D_RASTER_XRGB8888 = 2,
    SGX535_2D_RASTER_RGB565 = 3
};

/* X11 GX functions in protocol order. */
enum sgx535_2d_raster_rop {
    SGX535_2D_RASTER_CLEAR = 0,
    SGX535_2D_RASTER_AND = 1,
    SGX535_2D_RASTER_AND_REVERSE = 2,
    SGX535_2D_RASTER_COPY = 3,
    SGX535_2D_RASTER_AND_INVERTED = 4,
    SGX535_2D_RASTER_NOOP = 5,
    SGX535_2D_RASTER_XOR = 6,
    SGX535_2D_RASTER_OR = 7,
    SGX535_2D_RASTER_NOR = 8,
    SGX535_2D_RASTER_EQUIV = 9,
    SGX535_2D_RASTER_INVERT = 10,
    SGX535_2D_RASTER_OR_REVERSE = 11,
    SGX535_2D_RASTER_COPY_INVERTED = 12,
    SGX535_2D_RASTER_OR_INVERTED = 13,
    SGX535_2D_RASTER_NAND = 14,
    SGX535_2D_RASTER_SET = 15
};

enum sgx535_2d_raster_status {
    SGX535_2D_RASTER_OK = 0,
    SGX535_2D_RASTER_INVALID_ARGUMENT = 1,
    SGX535_2D_RASTER_UNSUPPORTED = 2,
    SGX535_2D_RASTER_OUT_OF_RANGE = 3,
    SGX535_2D_RASTER_BAD_ALIGNMENT = 4,
    SGX535_2D_RASTER_UNPROVEN_ALIAS = 5,
    SGX535_2D_RASTER_NO_SPACE = 6
};

/* What sgx535_2d_raster_between draws. */
enum sgx535_2d_raster_how {
    /* The source turned by 180 degrees, in the same format. */
    SGX535_2D_RASTER_TURN = 1,
    /* An ARGB8888 source with premultiplied colours Over an ARGB8888 or XRGB8888 destination:
     * source + (1 - its alpha) * destination in every channel. */
    SGX535_2D_RASTER_OVER = 2
};

/* storage_id names the backing object (trusted caller; 0 is refused): equal
 * ids are one object, different ids never alias. offset_bytes is pixel
 * (0, 0) relative to TWOD_REQ_BASE; allocation_bytes are accessible from it. */
struct sgx535_2d_raster_surface {
    uint64_t storage_id;
    uint64_t offset_bytes;
    uint64_t allocation_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    enum sgx535_2d_raster_format format;
};

/* Half-open [x, x + width) x [y, y + height); empty when either extent is 0. */
struct sgx535_2d_raster_rect {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
};

/* clip may be NULL; it clips destination coordinates. On OK, *written is
 * SGX535_2D_RASTER_FILL_WORDS (_COPY_WORDS, _OVER_WORDS) words at the start of out, or 0
 * with out untouched when nothing is left after clipping (any capacity). On
 * any error out and *written are unchanged. Inputs, out and written must not
 * overlap. */
enum sgx535_2d_raster_status sgx535_2d_raster_fill(const struct sgx535_2d_raster_surface *dst,
                                                   const struct sgx535_2d_raster_rect *rect,
                                                   const struct sgx535_2d_raster_rect *clip,
                                                   uint32_t pixel, enum sgx535_2d_raster_rop rop,
                                                   uint32_t *out, size_t capacity, size_t *written);

/* Same storage_id: one view only, copied as if through a temporary. */
enum sgx535_2d_raster_status sgx535_2d_raster_copy(const struct sgx535_2d_raster_surface *src,
                                                   const struct sgx535_2d_raster_rect *src_rect,
                                                   const struct sgx535_2d_raster_surface *dst,
                                                   const struct sgx535_2d_raster_rect *dst_rect,
                                                   const struct sgx535_2d_raster_rect *clip,
                                                   enum sgx535_2d_raster_rop rop, uint32_t *out,
                                                   size_t capacity, size_t *written);

/* Draws src_rect into dst_rect, which has the same extents and is in another object. */
enum sgx535_2d_raster_status sgx535_2d_raster_between(
    enum sgx535_2d_raster_how how, const struct sgx535_2d_raster_surface *src,
    const struct sgx535_2d_raster_rect *src_rect, const struct sgx535_2d_raster_surface *dst,
    const struct sgx535_2d_raster_rect *dst_rect, const struct sgx535_2d_raster_rect *clip,
    uint32_t *out, size_t capacity, size_t *written);

/* The destination pixels the command for the same accepted arguments writes; src and src_rect are
 * NULL for a fill, turned is 1 for a turned copy. 0, out untouched, when nothing is left. */
int sgx535_2d_raster_clipped(const struct sgx535_2d_raster_surface *src,
                             const struct sgx535_2d_raster_rect *src_rect, int turned,
                             const struct sgx535_2d_raster_surface *dst,
                             const struct sgx535_2d_raster_rect *dst_rect,
                             const struct sgx535_2d_raster_rect *clip,
                             struct sgx535_2d_raster_rect *out);

#endif
