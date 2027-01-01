// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Whether the GPU or fb draws a Render composite onto a write-combined target
 * (docs/internals/mesa/index.md#cpu-routes): the GPU, but for families measured slower there and
 * jobs too small to repay it. */
#ifndef POULSBACK_RENDER_ROUTE_H
#define POULSBACK_RENDER_ROUTE_H

#include "sgx535_render.h"
#include <stdbool.h>
#include <stdint.h>

enum poulsback_route_op {
    POULSBACK_ROUTE_OTHER,
    POULSBACK_ROUTE_SRC,
    POULSBACK_ROUTE_OVER,
    POULSBACK_ROUTE_ATOP,
    POULSBACK_ROUTE_ADD
};

enum poulsback_route_class {
    POULSBACK_ROUTE_UNMEASURED, /* no row: fb for one small quad, else the GPU */
    POULSBACK_ROUTE_FB,         /* measured: fb at every size */
    POULSBACK_ROUTE_OVER_ARGB,
    POULSBACK_ROUTE_OVER_SOLID_A8,
    POULSBACK_ROUTE_OVER_SOLID,
    POULSBACK_ROUTE_OVER_TILE,
    POULSBACK_ROUTE_BLEND, /* Over of an A8 source, Atop of an ARGB one */
    /* The classes above for a job whose every None read stays inside its operand
     * (sgx535_render_key_inside): the same fb cost at the twin program's GPU cost. */
    POULSBACK_ROUTE_OVER_ARGB_INSIDE,
    POULSBACK_ROUTE_OVER_SOLID_A8_INSIDE,
    POULSBACK_ROUTE_BLEND_INSIDE,
    POULSBACK_ROUTE_OVER_2D, /* OVER_ARGB on the 2D core: no band, any target without alpha */
    POULSBACK_ROUTE_CLASSES
};

/* The class of an operator with KEY's source, mask and repeats onto an RGB24 target; KEY's own op
 * is not used. opaque_solid: a solid source of alpha one, which pixman fills without reading the
 * target. */
enum poulsback_route_class poulsback_route_class_of(enum poulsback_route_op, bool opaque_solid,
                                                    const struct sgx535_render_key *);

/* The _INSIDE class of CLS where it has one, else CLS. */
enum poulsback_route_class poulsback_route_inside(enum poulsback_route_class);

/* Whether the GPU draws a job of QUADS quads of PX pixels together. BAND_PX is the job's whole
 * band: the pixels the job loads and stores (poulsback_render_band_of). must_gpu:
 * an operand is slow for the CPU to read or would make it wait for the GPU. */
bool poulsback_route_gpu(enum poulsback_route_class, bool must_gpu, uint64_t px, uint64_t band_px,
                         uint32_t quads);

/* The same for a pixmap promoted to scanout memory, whose flips wait for its GPU work: fb draws a
 * family without a row, and an Over the 2D core would draw, up to ROUTE_PROMOTED_FB_PX pixels,
 * whatever the quad count. */
bool poulsback_route_gpu_promoted(enum poulsback_route_class, bool must_gpu, uint64_t px,
                                  uint64_t band_px, uint32_t quads);

/* An Over with a mask that PrepareComposite left to fb. EXA would then split one with a solid
 * source and an a8 mask into OutReverse and Add, which pixman draws more slowly than the Over;
 * refusing that pair makes EXA run the Over on fb. The pictures are compared by address, so a note
 * must not outlive its exaComposite. */
struct poulsback_route_fb_over {
    const void *src, *mask, *dst;
};

void poulsback_route_fb_over_note(struct poulsback_route_fb_over *, const void *src,
                                  const void *mask, const void *dst);
/* Called by every CheckComposite. An Over clears the note; an OutReverse or Add (SPLIT) of the
 * noted pictures is refused (true) and clears it. */
bool poulsback_route_fb_over_refuses(struct poulsback_route_fb_over *, bool over, bool split,
                                     const void *src, const void *mask, const void *dst);

/* Whether the class's fb cost depends on the source's pixels: pixman blends only the groups of four
 * that are neither all opaque nor all zero. The table's costs are for data that blends
 * everywhere. */
bool poulsback_route_data_dependent(enum poulsback_route_class);

/* poulsback_route_gpu() without must_gpu when BLEND_PCT percent of the source's pixel groups
 * blend. */
bool poulsback_route_gpu_data(enum poulsback_route_class, uint64_t px, uint64_t band_px,
                              unsigned blend_pct);

/* On a GPU without a 2D core, whether an operation that copies PX pixels out of write-combined
 * memory between pixmaps that no job uses is the 3D core's: it costs the CPU more than a job with
 * its band, or would keep X from everything else for more than about 2 ms. */
bool poulsback_route_copy(uint64_t px, uint64_t band_px);

/* Where to sample a source: the K-th position in [0, TOTAL), TOTAL < 2^31, of the rectangles'
 * pixels in order, and the K-th point of a WIDTH x HEIGHT rectangle. Both are hashes, so that a
 * source with a period (a tile) is not read at one phase only. */
uint64_t poulsback_route_sample_pick(unsigned k, uint64_t total);
void poulsback_route_sample_point(unsigned k, uint32_t width, uint32_t height, uint32_t *x,
                                  uint32_t *y);

/* Whether pixman's SSE2 Over blends these four consecutive ARGB pixels, rather than copies (all
 * opaque) or skips them (all zero). */
bool poulsback_route_group_blends(const uint32_t pixels[4]);

#endif
