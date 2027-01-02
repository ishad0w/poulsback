// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What a frame's render is beside its draws: poulsback_frame_end fills it after the TA stream
 * (docs/internals/mesa/frames.md#what-the-writer-builds), and sgx535_frame_emit.c or
 * sgx545_frame_emit.c turns it into its core's target, register and background words. Only a sampled
 * background's texture is in the hardware's words already. A BO is named by its 1-based place in the
 * job's list. */
#ifndef POULSBACK_FRAME_DESC_H
#define POULSBACK_FRAME_DESC_H
#include <stdbool.h>
#include <stdint.h>
#include "poulsback_frame.h"

/* The depth and stencil a render loads and stores: the attachment's planes in BO, or on a side that
 * a split chain keeps in its scratch, F32 planes in SCRATCH_BO. */
struct poulsback_frame_zs {
    uint32_t pitch; /* pixels a row, a multiple of 32 */
    bool load, store;
    bool store_untouched; /* store also the tiles that no object covers */
    bool tiled;
    bool load_scratch, store_scratch;
    bool scratch_stencil; /* the scratch has a stencil plane, at SCRATCH_STENCIL_AT */
    uint32_t bo, scratch_bo, scratch_stencil_at;
    uint32_t stencil_at; /* the attachment's stencil plane where it lies apart; 0: none */
};

/* What a render's pixels are before its first object: a colour, or with SAMPLED one texture at the
 * render's size, the coordinates UV at its edges (U left, U right, V top, V bottom). REPLICATE: the
 * texel is one byte, which the unit returns in the lowest place; the program puts it into all
 * four of the pixel. */
struct poulsback_frame_background {
    bool sampled, replicate;
    uint32_t colour; /* packed ARGB */
    struct sgx_texture_words texture;
    float uv[4];
};

/* The target's memory. TWIDDLED: a texture level of WIDTH x HEIGHT, powers of two, of which the
 * frame may cover only the top-left part; TAIL: a level smaller than a tile, which the frame covers
 * whole. */
struct poulsback_frame_surface {
    uint64_t address;
    enum poulsback_frame_target format;
    uint32_t row; /* pixels from one row to the next; a twiddled level's width */
    bool twiddled, tail;
    uint32_t width, height;
    /* for a target in rows: the first columns of the render, which it leaves as they are */
    uint32_t left;
};

struct poulsback_frame_desc {
    uint32_t width, height;
    struct poulsback_frame_surface target;
    struct poulsback_frame_zs zs;
    /* the background alone draws the frame, in every tile; no depth or stencil */
    bool raster_only;
    uint32_t order;     /* with raster_only: of its tiles, as poulsback_frame_copy has it */
    bool sampled;       /* the background is a texture */
    uint32_t offset[3]; /* the SGX545's (poulsback_frame_offset) */
};
#endif
