// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_render_route.h"

/* fb draws a family without a row up to this size, one quad a job: the GPU's hooks cost 250-520 us
 * of CPU per quad, and fb at its dearest measured rate (119 ns per pixel) takes 0.24 ms for it.
 * Not measured: larger quads and jobs of several, which go to the GPU. */
#define ROUTE_UNMEASURED_FB_PX 2048u
/* On a promoted root buffer a GPU job costs about 0.8 ms of CPU (measured on a GMA 500) and the
 * flip waits for it; fb draws this many pixels in about 2 ms. */
#define ROUTE_PROMOTED_FB_PX 16384u
/* The GPU draws a job of a sized class when
 *
 * fb_ns * px > ROUTE_FIXED_NS + ROUTE_BAND_DNS / 10 * band_px + gpu_ns * px
 *
 * The costs were measured on a GMA 500, onto the write-combined RGB24 front from idle WB sources
 * that blend everywhere; a second GMA 500 machine's fb and band costs were within 12 %.
 * ROUTE_FIXED_NS is fitted to the quad sizes from which queued composites are no slower on the GPU,
 * which the formula meets within 10 %. px is the sum of a job's rectangles.
 * Not measured: a job of several rectangles. */
#define ROUTE_FIXED_NS 80000u
#define ROUTE_BAND_DNS 114u /* tenths of a nanosecond per band pixel */
/* The 2D core's own fixed cost, for an Over that is waited for: one of 45 x 45 took 282 us alone in
 * its job and one of 128 x 128 480 us, so about 250 us are fixed, less the 25 or so that an Over
 * costs fb beside its pixels. Both take as long at about 2,300 pixels. In a queue the fixed cost is
 * about 20 us, and one of 32 x 32 took 33 us instead of fb's 139; but the first Over of a queue
 * looks like one that is waited for. */
#define ROUTE_2D_FIXED_NS 225000u

/* X's own copies of an idle write-combined pixmap follow the formula with the CPU's best read there,
 * 95 MB/s (docs/internals/kernel/memory.md#reading-gpu-memory-on-atom), for fb_ns. Not measured: a
 * copy by the 3D core, whose gpu_ns is left out. The formula compares times only, and a band wide
 * beside its rectangles leaves them to the CPU at any height; but X stands still while it copies and
 * goes on beside a job. So the CPU copies no more than about 2 ms' worth, whatever the job costs. */
#define ROUTE_WC_READ_NS 42u
#define ROUTE_COPY_CPU_PX 48000u

/* Nanoseconds per quad pixel. The crossovers of OVER_ARGB, OVER_SOLID_A8 and BLEND are measured
 * (about 85,000 to 117,000 pixels); those of the other rows follow from the formula only.
 * BLEND_INSIDE has the cost of the dearer of its two families. OVER_2D's gpu_ns is that of
 * queued Overs from 160 x 160 to the whole screen (13.9 to 15.4 ns). */
struct route_cost {
    uint16_t fb_ns, gpu_ns;
};
static const struct route_cost cost[POULSBACK_ROUTE_CLASSES] = {
    [POULSBACK_ROUTE_OVER_ARGB] = {113, 59},
    [POULSBACK_ROUTE_OVER_SOLID_A8] = {111, 57},
    [POULSBACK_ROUTE_OVER_SOLID] = {102, 2},
    [POULSBACK_ROUTE_OVER_TILE] = {119, 25},
    [POULSBACK_ROUTE_BLEND] = {.fb_ns = 111, .gpu_ns = 61},
    [POULSBACK_ROUTE_OVER_ARGB_INSIDE] = {113, 8},
    [POULSBACK_ROUTE_OVER_SOLID_A8_INSIDE] = {111, 15},
    [POULSBACK_ROUTE_BLEND_INSIDE] = {111, 10},
    [POULSBACK_ROUTE_OVER_2D] = {113, 15},
};

/* fb's nanoseconds per quad pixel when no group of pixels blends: an opaque source is a copy, a
 * transparent one a skip. */
static const uint8_t plain_ns[POULSBACK_ROUTE_CLASSES] = {
    [POULSBACK_ROUTE_OVER_ARGB] = 8,    [POULSBACK_ROUTE_OVER_TILE] = 31,
    [POULSBACK_ROUTE_BLEND] = 8,        [POULSBACK_ROUTE_OVER_ARGB_INSIDE] = 8,
    [POULSBACK_ROUTE_BLEND_INSIDE] = 8, [POULSBACK_ROUTE_OVER_2D] = 8,
};

/* The measured families onto the RGB24 front, none with a repeating mask. Any other is
 * POULSBACK_ROUTE_UNMEASURED. */
struct route_family {
    enum poulsback_route_op op;
    uint8_t source, mask, source_repeat;
    enum poulsback_route_class cls;
};
#define ROW(op, source, mask, repeat, cls)                                                         \
    {POULSBACK_ROUTE_##op, SGX535_RENDER_##source, SGX535_RENDER_MASK_##mask,                      \
     SGX535_RENDER_##repeat, POULSBACK_ROUTE_##cls}
#define FB2(op, source) ROW(op, source, NONE, NONE, FB)
#define FB3(op, source, mask) ROW(op, source, mask, NONE, FB)
static const struct route_family families[] = {
    /* OVER_TILE was measured with an 8 x 8 tile. Not measured: a 1 x 1 one, which gets that class
     * too though pixman treats it as a solid. Atop onto an opaque target is pixman's Over. */
    ROW(OVER, ARGB, NONE, NONE, OVER_ARGB),
    FB3(OVER, ARGB, A8),
    ROW(OVER, ARGB, NONE, NORMAL, OVER_TILE),
    FB3(OVER, ARGB, ARGB),
    ROW(ATOP, ARGB, NONE, NONE, BLEND),
    FB3(SRC, ARGB, A8),
    FB2(ADD, ARGB),
    ROW(SRC, ARGB, NONE, NORMAL, FB),
    ROW(OVER, A8, NONE, NONE, BLEND),
    FB2(SRC, A8),
    FB3(OVER, XRGB, A8),
    FB2(SRC, XBGR),
    ROW(OVER, SOLID, A8, NONE, OVER_SOLID_A8),
    ROW(OVER, SOLID, NONE, NONE, OVER_SOLID),
    FB2(SRC, SOLID),
};

enum poulsback_route_class poulsback_route_class_of(enum poulsback_route_op op, bool opaque_solid,
                                                    const struct sgx535_render_key *key)
{
    if (!key->target_opaque || key->mask_repeat != SGX535_RENDER_NONE)
        return POULSBACK_ROUTE_UNMEASURED;
    for (unsigned f = 0; f < sizeof(families) / sizeof(families[0]); f++) {
        const struct route_family *family = &families[f];
        if (op == family->op && key->source == family->source && key->mask == family->mask &&
            key->source_repeat == family->source_repeat)
            return family->cls == POULSBACK_ROUTE_OVER_SOLID && opaque_solid ? POULSBACK_ROUTE_FB
                                                                             : family->cls;
    }
    return POULSBACK_ROUTE_UNMEASURED;
}

/* The formula at an fb cost of FB_X100 hundredths of a nanosecond per quad pixel. */
static bool sized_gpu(enum poulsback_route_class cls, uint64_t fb_x100, uint64_t px,
                      uint64_t band_px)
{
    const uint64_t gpu_x100 = (uint64_t)cost[cls].gpu_ns * 100u;
    const uint64_t fixed_ns = cls == POULSBACK_ROUTE_OVER_2D ? ROUTE_2D_FIXED_NS : ROUTE_FIXED_NS;
    if (fb_x100 <= gpu_x100)
        return false;
    return (fb_x100 - gpu_x100) * px * 10u >
           (fixed_ns * 10u + (uint64_t)ROUTE_BAND_DNS * band_px) * 100u;
}

bool poulsback_route_gpu(enum poulsback_route_class cls, bool must_gpu, uint64_t px,
                         uint64_t band_px, uint32_t quads)
{
    if (cls == POULSBACK_ROUTE_FB)
        return must_gpu;
    if (cls == POULSBACK_ROUTE_UNMEASURED)
        return must_gpu || quads != 1 || px > ROUTE_UNMEASURED_FB_PX;
    return must_gpu || sized_gpu(cls, (uint64_t)cost[cls].fb_ns * 100u, px, band_px);
}

bool poulsback_route_gpu_promoted(enum poulsback_route_class cls, bool must_gpu, uint64_t px,
                                  uint64_t band_px, uint32_t quads)
{
    if (cls == POULSBACK_ROUTE_UNMEASURED || cls == POULSBACK_ROUTE_OVER_2D)
        return must_gpu || px > ROUTE_PROMOTED_FB_PX;
    return poulsback_route_gpu(cls, must_gpu, px, band_px, quads);
}

bool poulsback_route_copy(uint64_t px, uint64_t band_px)
{
    return px > ROUTE_COPY_CPU_PX ||
           ROUTE_WC_READ_NS * px * 10u > ROUTE_FIXED_NS * 10u + ROUTE_BAND_DNS * band_px;
}

void poulsback_route_fb_over_note(struct poulsback_route_fb_over *n, const void *src,
                                  const void *mask, const void *dst)
{
    *n = (struct poulsback_route_fb_over){src, mask, dst};
}

bool poulsback_route_fb_over_refuses(struct poulsback_route_fb_over *n, bool over, bool split,
                                     const void *src, const void *mask, const void *dst)
{
    const bool match =
        split && mask && n->mask && n->src == src && n->mask == mask && n->dst == dst;
    if (over || match)
        *n = (struct poulsback_route_fb_over){0};
    return match;
}

bool poulsback_route_data_dependent(enum poulsback_route_class cls)
{
    return cls == POULSBACK_ROUTE_OVER_ARGB || cls == POULSBACK_ROUTE_OVER_TILE ||
           cls == POULSBACK_ROUTE_BLEND || cls == POULSBACK_ROUTE_OVER_ARGB_INSIDE ||
           cls == POULSBACK_ROUTE_BLEND_INSIDE || cls == POULSBACK_ROUTE_OVER_2D;
}

enum poulsback_route_class poulsback_route_inside(enum poulsback_route_class cls)
{
    return cls == POULSBACK_ROUTE_OVER_ARGB       ? POULSBACK_ROUTE_OVER_ARGB_INSIDE
           : cls == POULSBACK_ROUTE_OVER_SOLID_A8 ? POULSBACK_ROUTE_OVER_SOLID_A8_INSIDE
           : cls == POULSBACK_ROUTE_BLEND         ? POULSBACK_ROUTE_BLEND_INSIDE
                                                  : cls;
}

bool poulsback_route_gpu_data(enum poulsback_route_class cls, uint64_t px, uint64_t band_px,
                              unsigned blend_pct)
{
    const uint64_t fb_x100 =
        (uint64_t)plain_ns[cls] * 100u + (uint64_t)(cost[cls].fb_ns - plain_ns[cls]) * blend_pct;
    return sized_gpu(cls, fb_x100, px, band_px);
}

static uint32_t mix(uint32_t v)
{
    v = v * 0x9e3779b9u + 0x7f4a7c15u;
    v ^= v << 13;
    v ^= v >> 17;
    v *= 0xc2b2ae35u;
    v ^= v << 5;
    return v ^ v >> 15;
}

uint64_t poulsback_route_sample_pick(unsigned k, uint64_t total)
{
    return (uint64_t)mix(3u * k) * total >> 32;
}

void poulsback_route_sample_point(unsigned k, uint32_t width, uint32_t height, uint32_t *x,
                                  uint32_t *y)
{
    *x = (uint32_t)((uint64_t)mix(3u * k + 1u) * width >> 32);
    *y = (uint32_t)((uint64_t)mix(3u * k + 2u) * height >> 32);
}

bool poulsback_route_group_blends(const uint32_t pixels[4])
{
    const uint32_t alpha = pixels[0] & pixels[1] & pixels[2] & pixels[3];
    const uint32_t any = pixels[0] | pixels[1] | pixels[2] | pixels[3];
    return (alpha >> 24) != 0xffu && any != 0;
}
