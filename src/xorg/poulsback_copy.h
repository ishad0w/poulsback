// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU copies between write-back buffers; small ones out of write-combined memory too. */
#ifndef POULSBACK_COPY_H
#define POULSBACK_COPY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* From this many bytes on, the L2 of the Atoms beside the GMA 500 and 600, a copy is written past
 * the cache: a store through it first reads the line it replaces, and the copy evicts it before
 * anything reads it. At 256 KiB that was measured slower on a GMA 600 machine. */
#define POULSBACK_COPY_STREAM_MIN ((size_t)512 << 10)

/* Pixels are 32-bit, pitches in bytes; a negative pitch walks up. The buffers must not overlap. */
void poulsback_copy_rows(void *dst, ptrdiff_t dst_pitch, const void *src, ptrdiff_t src_pitch,
                         size_t width, size_t rows);

/* Sets each pixel's alpha byte: an xRGB picture drawn opaque onto an ARGB one. */
void poulsback_copy_rows_opaque(void *dst, ptrdiff_t dst_pitch, const void *src,
                                ptrdiff_t src_pitch, size_t width, size_t rows);

/* Writes past the cache; false, and nothing written, below POULSBACK_COPY_STREAM_MIN bytes. */
bool poulsback_fill_rows(void *dst, ptrdiff_t pitch, size_t width, size_t rows, uint32_t pixel);

/* Within one buffer; the areas may overlap. */
void poulsback_copy_within(void *map, ptrdiff_t pitch, int sx, int sy, int dx, int dy, int width,
                           int height);

/* Whether a 16.16 picture TRANSFORM only reverses the rows, so that row y samples row *ROWS - 1 -
 * y. */
bool poulsback_copy_flips(const int32_t transform[3][3], int *rows);

/* Whether a 16.16 picture TRANSFORM turns its source by 180 degrees and moves it by whole pixels. */
bool poulsback_copy_turn(const int32_t transform[3][3]);

/* The top left corner of the source rectangle that such a TRANSFORM turns into the WIDTH x HEIGHT
 * one at (*X, *Y). */
void poulsback_copy_turned_from(const int32_t transform[3][3], int width, int height, int *x,
                                int *y);

#endif
