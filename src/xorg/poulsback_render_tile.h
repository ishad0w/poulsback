// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Render's rectangles, and their cut into tiles for a target over the 3D core's size
 * (docs/internals/mesa/x-rendering.md#targets-over-2048). */
#ifndef POULSBACK_RENDER_TILE_H
#define POULSBACK_RENDER_TILE_H

#include <stdbool.h>
#include <stdint.h>

/* A destination box in pixels and, for coordinate set t, the texel coordinates of its top-left and
 * bottom-right corners, tc[t][corner][axis], in sampler t's layout. The integer origins stay for
 * fb's redraw. */
struct poulsback_render_rect {
    int sx, sy, mx, my, dx, dy, width, height;
    float tc[2][2][2];
};

/* x2 and y2 are exclusive. */
struct poulsback_render_box {
    int x1, y1, x2, y2;
};

/* The extent of the first COUNT rectangles within a WIDTH x HEIGHT target; false when none has a
 * pixel in it. */
bool poulsback_render_extent(const struct poulsback_render_rect *rect, uint32_t count, int width,
                             int height, struct poulsback_render_box *out);

/* Tile I of EXTENT, in rows from the top left, at most MAX pixels each way; false past the last. */
bool poulsback_render_tile(const struct poulsback_render_box *extent, int max, uint32_t i,
                           struct poulsback_render_box *out);

/* The parts of the first COUNT rectangles inside TILE, in their order, each with its operands'
 * origins and texel corners moved along, and their extent into TOUCHED. Returns how many; OUT needs
 * room for COUNT. */
uint32_t poulsback_render_clip(const struct poulsback_render_rect *rect, uint32_t count,
                               const struct poulsback_render_box *tile,
                               struct poulsback_render_rect *out,
                               struct poulsback_render_box *touched);

/* A job's box of its target. A job loads and stores every tile of its frame, so the frame is only
 * the rows its rectangles touch, in whole groups of POULSBACK_RENDER_BAND_ROWS, at full width or in
 * whole groups of POULSBACK_RENDER_BAND_COLUMNS: rows of the frame writer's textures and targets
 * begin and end at 32 pixels. */
#define POULSBACK_RENDER_BAND_ROWS 32
#define POULSBACK_RENDER_BAND_COLUMNS 32
struct poulsback_render_band {
    int x, y;
    uint32_t width, height;
};

/* The band, at full width, of the first COUNT rectangles in a WIDTH x HEIGHT target whose row 0 is
 * the rectangles' row OY; the whole target when none meets it. */
struct poulsback_render_band poulsback_render_band_of(const struct poulsback_render_rect *rect,
                                                      uint32_t count, int width, int height,
                                                      int oy);

/* Cuts such a BAND to the columns that the first COUNT rectangles, in the target's own coordinates,
 * touch; none: it stays. */
void poulsback_render_band_columns(const struct poulsback_render_rect *rect, uint32_t count,
                                   struct poulsback_render_band *band);

/* RECT's two triangles in BAND of a target whose origin is the rectangles' OX, OY: per vertex the
 * clip position x, y, z, w, then TC0 and TC1 normalised by SIZE[t][axis] (0 for an absent
 * sampler). */
void poulsback_render_vertices(const struct poulsback_render_rect *rect,
                               const struct poulsback_render_band *band, int ox, int oy,
                               const float size[2][2], float out[6][8]);

/* What a composite drawn through a stage asks of the driver. */
struct poulsback_render_stage_ops {
    /* Makes a stage of at least WIDTH x HEIGHT, at most POULSBACK_RENDER_STAGE_MAX each way. */
    bool (*stage)(void *user, int width, int height);
    /* Copies BOX by the 2D core from the target to the stage's origin, or BACK. */
    bool (*copy)(void *user, bool back, const struct poulsback_render_box *box);
    /* Draws the first N PARTS into the stage, whose origin is the target's OX, OY; returns how many
     * leading ones were drawn. */
    uint32_t (*draw)(void *user, struct poulsback_render_rect *parts, uint32_t n, int ox, int oy);
    /* fb draws PARTS FIRST up to FIRST + COUNT onto the target. */
    void (*fallback)(void *user, struct poulsback_render_rect *parts, uint32_t first,
                     uint32_t count);
    /* The GPU's state is unknown: nothing more may be drawn. */
    bool (*held)(void *user);
};
#define POULSBACK_RENDER_STAGE_MAX 2048
/* Tiles drawn through the stage, their quads the GPU drew, and quads fb drew instead. */
struct poulsback_render_staged {
    unsigned long tiles, quads, fb;
};

/* Draws the first COUNT rectangles onto a WIDTH x HEIGHT target, tile by tile: the 2D core fills
 * the stage from the box the tile's parts touch, since the job blends with it, and copies it back.
 * fb draws the parts the GPU did not, after the copy back and in their order. PARTS needs room for
 * COUNT. */
void poulsback_render_staged(const struct poulsback_render_stage_ops *ops, void *user,
                             const struct poulsback_render_rect *rect, uint32_t count,
                             struct poulsback_render_rect *parts, int width, int height,
                             struct poulsback_render_staged *counts);

#endif
