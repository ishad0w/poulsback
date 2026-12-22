// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Splits a trapezoid request with an A8 mask so that its largest pixel-aligned box needs no mask.
 * pixman samples a pixel 15 x 17 times and saturates the sum at 255, so such a box is 255 all over
 * whatever else covers it, and a mask of 255 leaves the source as it is. A trapezoid with a
 * horizontal edge or no height draws nothing, nor does one whose vertical edges meet or cross. */
#ifndef POULSBACK_RENDER_TRAP_H
#define POULSBACK_RENDER_TRAP_H

#include <stdbool.h>
#include <stdint.h>

/* 16.16 fixed point, laid out as X's xTrapezoid and pixman's pixman_trapezoid_t. */
struct poulsback_trap {
    int32_t top, bottom;
    int32_t left_x1, left_y1, left_x2, left_y2;
    int32_t right_x1, right_y1, right_x2, right_y2;
};

/* x2 and y2 are exclusive. */
struct poulsback_trap_box {
    int x1, y1, x2, y2;
};

/* The most trapezoids a request is split for, and the fewest pixels a box is drawn apart for. */
#define POULSBACK_TRAP_SPLIT_MAX 64
#define POULSBACK_TRAP_BOX_MIN 4096

bool poulsback_trap_empty(const struct poulsback_trap *);

/* The box a trapezoid covers with every sample, if it is one. */
bool poulsback_trap_box(const struct poulsback_trap *, struct poulsback_trap_box *);

/* What is drawn outside the box: the kept trapezoids, a clear (Src writes transparent black where
 * no sample is covered) or nothing (Over). */
enum poulsback_trap_rest {
    POULSBACK_TRAP_REST_NONE,
    POULSBACK_TRAP_REST_KEPT,
    POULSBACK_TRAP_REST_CLEAR
};

/* The parts of a request: BOX, when HAS_BOX, as the operator without a mask, its source at BOX_SX,
 * BOX_SY for the box's corner; and REST through the clip less the box, where the N trapezoids of
 * KEPT have their source at KEPT_SX, KEPT_SY for kept[0]'s left top point. The two do not
 * overlap. */
struct poulsback_trap_plan {
    bool has_box;
    struct poulsback_trap_box box;
    int box_sx, box_sy;
    enum poulsback_trap_rest rest;
    int n, kept_sx, kept_sy;
};

/* From a PictFormatRec's code and depth: that code leaves out the bits per pixel that Render's
 * PICT_ codes hold. */
bool poulsback_trap_mask_a8(uint32_t format, unsigned depth);

/* Plans a Src (1) or Over (3) of COUNT trapezoids whose source is at SX, SY for the first one's
 * left top point. KEPT needs room for COUNT. False, PLAN undefined, when a split is not possible or
 * gains nothing. */
bool poulsback_trap_plan(uint8_t op, const struct poulsback_trap *traps, int count, int sx, int sy,
                         struct poulsback_trap *kept, struct poulsback_trap_plan *plan);

#endif
