// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's Render route table (src/xorg/poulsback_render_route.c): which key
 * is a sized class, a measured-fb family or unmeasured (fb for one small quad), where each
 * sized class flips from fb to the GPU against the crossovers measured on the
 * Dell and the LOOX, and that an operand the CPU could not touch freely keeps
 * the GPU. CPU only. */
#include "poulsback_render_route.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* The reference front the sweeps drew on: 1280 x 800, bands of 32-row groups. */
#define FRONT_WIDTH 1280u
#define FRONT_HEIGHT 800u
#define GROUP_ROWS 32u

struct family {
    enum poulsback_route_class cls;
    enum poulsback_route_op op;
    struct sgx535_render_key key;
    /* Quad pixels at which composites queued back to back break even (measured
     * on the Dell and the LOOX), and the sides of square quads measured on
     * either side of it with the winning route: fb below, the GPU above. */
    unsigned dell, loox, fb_side, gpu_side;
};

#define KEY(source, mask, source_repeat) {0, source, mask, source_repeat, SGX535_RENDER_NONE, 1, 0}
static const struct family sized[] = {
    {POULSBACK_ROUTE_OVER_ARGB, POULSBACK_ROUTE_OVER,
     KEY(SGX535_RENDER_ARGB, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NONE), 93700, 96900, 288, 320},
    {POULSBACK_ROUTE_OVER_SOLID_A8, POULSBACK_ROUTE_OVER,
     KEY(SGX535_RENDER_SOLID, SGX535_RENDER_MASK_A8, SGX535_RENDER_NONE), 85000, 98700, 288, 320},
    /* The solid's and the tile's programs (3 and 13 instructions): the cost model's
     * crossovers from their full-screen rates (Dell, LOOX), not swept. */
    {POULSBACK_ROUTE_OVER_SOLID, POULSBACK_ROUTE_OVER,
     KEY(SGX535_RENDER_SOLID, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NONE), 31300, 31300, 160, 192},
    {POULSBACK_ROUTE_OVER_TILE, POULSBACK_ROUTE_OVER,
     KEY(SGX535_RENDER_ARGB, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NORMAL), 34600, 34600, 170,
     202},
    /* A8 Over: GPU 1.11 x / 1.09 x fb at 256 x 256, 0.80 x / 0.79 x at 512 x 512 (Dell) */
    {POULSBACK_ROUTE_BLEND, POULSBACK_ROUTE_OVER,
     KEY(SGX535_RENDER_A8, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NONE), 107000, 117000, 256, 512},
    {POULSBACK_ROUTE_BLEND, POULSBACK_ROUTE_ATOP,
     KEY(SGX535_RENDER_ARGB, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NONE), 99000, 104000, 256, 512},
};
#define SIZED (sizeof(sized) / sizeof(sized[0]))

/* The inside twins of the classes with a None read (a job whose every rectangle reads inside):
 * the cost model's crossovers from the twins' full-screen rates (Dell, LOOX), not swept. */
static const struct {
    enum poulsback_route_class base, twin;
    unsigned model, fb_side, gpu_side;
} twins[] = {
    {POULSBACK_ROUTE_OVER_ARGB, POULSBACK_ROUTE_OVER_ARGB_INSIDE, 28600, 153, 185},
    {POULSBACK_ROUTE_OVER_SOLID_A8, POULSBACK_ROUTE_OVER_SOLID_A8_INSIDE, 33500, 167, 199},
    {POULSBACK_ROUTE_BLEND, POULSBACK_ROUTE_BLEND_INSIDE, 30600, 159, 191},
};

/* Measured slower on the GPU at every size up to 512 x 512 on both devices. */
static const struct family measured_fb[] = {
    {POULSBACK_ROUTE_FB, POULSBACK_ROUTE_SRC,
     KEY(SGX535_RENDER_ARGB, SGX535_RENDER_MASK_A8, SGX535_RENDER_NONE), 0, 0, 0, 0},
    {POULSBACK_ROUTE_FB, POULSBACK_ROUTE_OVER,
     KEY(SGX535_RENDER_ARGB, SGX535_RENDER_MASK_A8, SGX535_RENDER_NONE), 0, 0, 0, 0},
    {POULSBACK_ROUTE_FB, POULSBACK_ROUTE_ADD,
     KEY(SGX535_RENDER_ARGB, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NONE), 0, 0, 0, 0},
    {POULSBACK_ROUTE_FB, POULSBACK_ROUTE_OVER,
     KEY(SGX535_RENDER_XRGB, SGX535_RENDER_MASK_A8, SGX535_RENDER_NONE), 0, 0, 0, 0},
    {POULSBACK_ROUTE_FB, POULSBACK_ROUTE_SRC,
     KEY(SGX535_RENDER_ARGB, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NORMAL), 0, 0, 0, 0},
    {POULSBACK_ROUTE_FB, POULSBACK_ROUTE_SRC,
     KEY(SGX535_RENDER_SOLID, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NONE), 0, 0, 0, 0},
    {POULSBACK_ROUTE_FB, POULSBACK_ROUTE_SRC,
     KEY(SGX535_RENDER_A8, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NONE), 0, 0, 0, 0},
    {POULSBACK_ROUTE_FB, POULSBACK_ROUTE_SRC,
     KEY(SGX535_RENDER_XBGR, SGX535_RENDER_MASK_NONE, SGX535_RENDER_NONE), 0, 0, 0, 0},
    {POULSBACK_ROUTE_FB, POULSBACK_ROUTE_OVER,
     KEY(SGX535_RENDER_ARGB, SGX535_RENDER_MASK_ARGB, SGX535_RENDER_NONE), 0, 0, 0, 0},
};
#define MEASURED_FB (sizeof(measured_fb) / sizeof(measured_fb[0]))

static uint64_t band_px(unsigned rows)
{
    return (uint64_t)(rows < FRONT_HEIGHT ? rows : FRONT_HEIGHT) * FRONT_WIDTH;
}

/* A job of one quad. */
static bool one_quad(enum poulsback_route_class cls, bool must_gpu, uint64_t px, uint64_t band_px)
{
    return poulsback_route_gpu(cls, must_gpu, px, band_px, 1);
}

/* A square quad of the given side at a random row: its job's band is the rows it touches
 * rounded out to whole row groups, which averaged over the 32 alignments of its first row is
 * about the side plus one group. */
static bool gpu_at(enum poulsback_route_class cls, unsigned side)
{
    uint64_t rows = 0;
    for (unsigned first = 0; first < GROUP_ROWS; first++)
        rows += (first + side + GROUP_ROWS - 1) / GROUP_ROWS * GROUP_ROWS;
    rows = rows < (uint64_t)FRONT_HEIGHT * GROUP_ROWS ? rows : (uint64_t)FRONT_HEIGHT * GROUP_ROWS;
    return one_quad(cls, false, (uint64_t)side * side, rows * FRONT_WIDTH / GROUP_ROWS);
}

static unsigned flip(enum poulsback_route_class cls)
{
    unsigned side = 1;
    while (side < FRONT_HEIGHT - GROUP_ROWS && !gpu_at(cls, side))
        side++;
    return side;
}

/* The class a key must have: from the two lists above, else unmeasured. */
static enum poulsback_route_class expected(enum poulsback_route_op op,
                                           const struct sgx535_render_key *key)
{
    for (unsigned f = 0; f < SIZED + MEASURED_FB; f++) {
        const struct family *fam = f < SIZED ? &sized[f] : &measured_fb[f - SIZED];
        if (fam->op == op && fam->key.source == key->source && fam->key.mask == key->mask &&
            fam->key.source_repeat == key->source_repeat &&
            key->mask_repeat == SGX535_RENDER_NONE && key->target_opaque)
            return fam->cls;
    }
    return POULSBACK_ROUTE_UNMEASURED;
}

static void classes(void)
{
    for (unsigned f = 0; f < SIZED + MEASURED_FB; f++) {
        const struct family *fam = f < SIZED ? &sized[f] : &measured_fb[f - SIZED];
        struct sgx535_render_key key = fam->key;
        CHECK(poulsback_route_class_of(fam->op, false, &key) == fam->cls);
        /* The same key under another operator is another family. */
        CHECK(poulsback_route_class_of(POULSBACK_ROUTE_OTHER, false, &key) ==
              POULSBACK_ROUTE_UNMEASURED);
        /* Only an RGB24 target was measured. */
        key.target_opaque = 0;
        CHECK(poulsback_route_class_of(fam->op, false, &key) == POULSBACK_ROUTE_UNMEASURED);
        /* A repeating mask was not measured. */
        key = fam->key;
        key.mask_repeat = SGX535_RENDER_NORMAL;
        CHECK(poulsback_route_class_of(fam->op, false, &key) == POULSBACK_ROUTE_UNMEASURED);
        /* An opaque solid without a mask is pixman's fill, which no GPU job beats; under a
         * mask it still reads the target, and an opaque ARGB source cannot be told. */
        CHECK(poulsback_route_class_of(fam->op, true, &fam->key) ==
              (fam->cls == POULSBACK_ROUTE_OVER_SOLID ? POULSBACK_ROUTE_FB : fam->cls));
    }
    /* Every key of every operator: a sized class, a measured-fb family or unmeasured, as listed. */
    unsigned found[POULSBACK_ROUTE_CLASSES] = {0};
    for (unsigned op = POULSBACK_ROUTE_OTHER; op <= POULSBACK_ROUTE_ADD; op++)
        for (unsigned source = SGX535_RENDER_ARGB; source <= SGX535_RENDER_XBGR; source++)
            for (unsigned mask = SGX535_RENDER_MASK_NONE; mask <= SGX535_RENDER_MASK_XRGB; mask++)
                for (unsigned sr = SGX535_RENDER_NONE; sr <= SGX535_RENDER_PAD; sr++)
                    for (unsigned mr = SGX535_RENDER_NONE; mr <= SGX535_RENDER_PAD; mr++)
                        for (unsigned opaque = 0; opaque < 2; opaque++) {
                            const struct sgx535_render_key key = {SGX535_RENDER_SRC,
                                                                  (uint8_t)source,
                                                                  (uint8_t)mask,
                                                                  (uint8_t)sr,
                                                                  (uint8_t)mr,
                                                                  (uint8_t)opaque,
                                                                  0};
                            const enum poulsback_route_class cls =
                                poulsback_route_class_of((enum poulsback_route_op)op, false, &key);
                            CHECK(cls == expected((enum poulsback_route_op)op, &key));
                            found[cls]++;
                        }
    CHECK(found[POULSBACK_ROUTE_FB] == MEASURED_FB);
    for (unsigned f = 0; f < SIZED; f++) {
        unsigned same = 0;
        for (unsigned g = 0; g < SIZED; g++)
            same += sized[g].cls == sized[f].cls;
        CHECK(found[sized[f].cls] == same);
    }
}

static void flips(void)
{
    for (unsigned f = 0; f < SIZED; f++) {
        const struct family *fam = &sized[f];
        const unsigned side = flip(fam->cls);
        const double px = (double)side * side;
        /* Within 10 % of both devices' crossover; the sides measured on either side. */
        CHECK(px >= 0.9 * fam->dell && px <= 1.1 * fam->dell);
        CHECK(px >= 0.9 * fam->loox && px <= 1.1 * fam->loox);
        CHECK(!gpu_at(fam->cls, fam->fb_side) && gpu_at(fam->cls, fam->gpu_side));
        CHECK(gpu_at(fam->cls, 512 - GROUP_ROWS));
        /* Once the GPU wins at a band, more pixels keep it. */
        for (uint64_t n = 1; n < (uint64_t)1 << 30; n <<= 1)
            CHECK(!one_quad(fam->cls, false, n, band_px(side)) ||
                  one_quad(fam->cls, false, n << 1, band_px(side)));
        /* For a fixed number of pixels, a larger band never flips the decision to the GPU;
         * somewhere it flips to fb. */
        unsigned drops = 0;
        for (uint64_t n = 1000; n < (uint64_t)1 << 28; n *= 3)
            for (unsigned rows = GROUP_ROWS; rows <= FRONT_HEIGHT; rows += GROUP_ROWS) {
                const bool less = one_quad(fam->cls, false, n, band_px(rows - GROUP_ROWS));
                const bool more = one_quad(fam->cls, false, n, band_px(rows));
                CHECK(!more || less);
                drops += less && !more;
            }
        CHECK(drops > 0);
        printf("  class %u flips at %ux%u = %.0f px (Dell %u, LOOX %u)\n", (unsigned)fam->cls, side,
               side, px, fam->dell, fam->loox);
    }
    for (unsigned t = 0; t < sizeof(twins) / sizeof(twins[0]); t++) {
        const unsigned side = flip(twins[t].twin);
        const double px = (double)side * side;
        CHECK(poulsback_route_inside(twins[t].base) == twins[t].twin);
        CHECK(poulsback_route_inside(twins[t].twin) == twins[t].twin);
        CHECK(px >= 0.9 * twins[t].model && px <= 1.1 * twins[t].model);
        CHECK(!gpu_at(twins[t].twin, twins[t].fb_side) && gpu_at(twins[t].twin, twins[t].gpu_side));
        /* The twin is never dearer: where the coverage job goes to the GPU, the twin does. */
        CHECK(side < flip(twins[t].base));
        for (uint64_t n = 1; n < (uint64_t)1 << 30; n <<= 1)
            for (unsigned rows = GROUP_ROWS; rows <= FRONT_HEIGHT; rows += 4 * GROUP_ROWS)
                CHECK(!one_quad(twins[t].base, false, n, band_px(rows)) ||
                      one_quad(twins[t].twin, false, n, band_px(rows)));
        CHECK(poulsback_route_data_dependent(twins[t].twin) ==
              poulsback_route_data_dependent(twins[t].base));
        printf("  class %u (twin of %u) flips at %ux%u = %.0f px (model %u)\n",
               (unsigned)twins[t].twin, (unsigned)twins[t].base, side, side, px, twins[t].model);
    }
    /* Classes without a twin keep their own. */
    for (unsigned c = POULSBACK_ROUTE_UNMEASURED; c <= POULSBACK_ROUTE_OVER_TILE; c++)
        if (c != POULSBACK_ROUTE_OVER_ARGB && c != POULSBACK_ROUTE_OVER_SOLID_A8)
            CHECK(poulsback_route_inside((enum poulsback_route_class)c) == c);
    /* A copy by the CPU, 42 ns a pixel: a job's fixed 80 us, then with one row group of the front. */
    CHECK(!poulsback_route_copy(1904, 0) && poulsback_route_copy(1905, 0));
    const uint64_t group_ns = 80000 + band_px(GROUP_ROWS) * 114 / 10;
    CHECK(!poulsback_route_copy(group_ns / 42, band_px(GROUP_ROWS)) &&
          poulsback_route_copy(group_ns / 42 + 1, band_px(GROUP_ROWS)));
    CHECK(!poulsback_route_copy(44 * 44, band_px(GROUP_ROWS)));
    CHECK(poulsback_route_copy((uint64_t)FRONT_WIDTH * FRONT_HEIGHT, band_px(FRONT_HEIGHT)));
    /* Never more than 48,000 pixels, about 2 ms, however dear the band is. */
    for (unsigned rows = 5 * GROUP_ROWS; rows <= FRONT_HEIGHT; rows += GROUP_ROWS)
        CHECK(!poulsback_route_copy(48000, band_px(rows)) &&
              poulsback_route_copy(48001, band_px(rows)));
    CHECK(!poulsback_route_copy(48000, UINT32_MAX) && poulsback_route_copy(48001, UINT32_MAX));
    /* A narrow scroll over the whole height, its band two groups of columns: the job's from the 20th
     * column on. */
    CHECK(!poulsback_route_copy(19 * FRONT_HEIGHT, 64 * FRONT_HEIGHT) &&
          poulsback_route_copy(20 * FRONT_HEIGHT, 64 * FRONT_HEIGHT));
    /* Rectangles at both sides, their band the whole front: 48,000 pixels are 60 columns. */
    CHECK(!poulsback_route_copy(60 * FRONT_HEIGHT, band_px(FRONT_HEIGHT)) &&
          poulsback_route_copy(61 * FRONT_HEIGHT, band_px(FRONT_HEIGHT)));
    /* Small boxes from the top to the bottom, added up: the 26th of 43 x 43 is one too many. */
    unsigned boxes = 1;
    while (!poulsback_route_copy(boxes * 43 * 43, band_px(FRONT_HEIGHT)))
        boxes++;
    CHECK(boxes == 26);
    /* A text-sized mask (8 x 12) and a line of 40 of them stay on fb. */
    CHECK(!one_quad(POULSBACK_ROUTE_OVER_SOLID_A8, false, 8 * 12, band_px(GROUP_ROWS)));
    CHECK(!one_quad(POULSBACK_ROUTE_OVER_SOLID_A8, false, 8 * 12 * 40, band_px(GROUP_ROWS)));
    /* A tiny quad is 40 times cheaper on fb, a whole front cheaper on the GPU. */
    CHECK(!one_quad(POULSBACK_ROUTE_OVER_ARGB, false, 16, band_px(GROUP_ROWS)));
    CHECK(one_quad(POULSBACK_ROUTE_OVER_ARGB, false, (uint64_t)FRONT_WIDTH * FRONT_HEIGHT,
                   band_px(FRONT_HEIGHT)));
    /* No overflow at the most one batch can hold. */
    CHECK(one_quad(POULSBACK_ROUTE_OVER_SOLID_A8, false, (uint64_t)160 * 2047 * 2047,
                   (uint64_t)2047 * 2047));
}

static void forced(void)
{
    for (unsigned c = POULSBACK_ROUTE_UNMEASURED; c < POULSBACK_ROUTE_CLASSES; c++) {
        CHECK(one_quad((enum poulsback_route_class)c, true, 0, 0));
        CHECK(one_quad((enum poulsback_route_class)c, true, 1, band_px(FRONT_HEIGHT)));
    }
    /* A family without a row is not measured: fb draws a job of one quad of up to 2,048 pixels at
     * any band (the smaller of the 1 to 8,000 pixel quads rendercheck's composite tests drew), the GPU a
     * larger one. A measured-fb family is never sent to the GPU by its size. */
    static const unsigned probed[] = {1, 8, 192, 889, 1024, 2048};
    for (unsigned i = 0; i < sizeof(probed) / sizeof(probed[0]); i++) {
        CHECK(!one_quad(POULSBACK_ROUTE_UNMEASURED, false, probed[i], band_px(GROUP_ROWS)));
        CHECK(!one_quad(POULSBACK_ROUTE_UNMEASURED, false, probed[i], band_px(FRONT_HEIGHT)));
    }
    for (uint64_t px = 2049; px <= (uint64_t)1 << 40; px = px * 3 + 1) {
        CHECK(one_quad(POULSBACK_ROUTE_UNMEASURED, false, px, band_px(GROUP_ROWS)));
        CHECK(one_quad(POULSBACK_ROUTE_UNMEASURED, false, px, band_px(FRONT_HEIGHT)));
        CHECK(!one_quad(POULSBACK_ROUTE_FB, false, px, 0));
    }
    /* Only a job of one quad was measured: two or more keep the GPU whatever their size, and
     * must_gpu always wins. */
    CHECK(poulsback_route_gpu(POULSBACK_ROUTE_UNMEASURED, false, 2 * 30 * 30, band_px(GROUP_ROWS),
                              2));
    CHECK(poulsback_route_gpu(POULSBACK_ROUTE_UNMEASURED, false, 160, band_px(FRONT_HEIGHT), 160));
    CHECK(poulsback_route_gpu(POULSBACK_ROUTE_UNMEASURED, true, 3, band_px(GROUP_ROWS), 1));
    /* A promoted root buffer: a family without a row stays on fb up to 16,384 pixels whatever
     * its quad count (xfwm4's shadows), must_gpu still wins, measured families keep their rule. */
    CHECK(!poulsback_route_gpu_promoted(POULSBACK_ROUTE_UNMEASURED, false, 16384,
                                        band_px(GROUP_ROWS), 7));
    CHECK(poulsback_route_gpu_promoted(POULSBACK_ROUTE_UNMEASURED, false, 16385,
                                       band_px(GROUP_ROWS), 7));
    CHECK(
        poulsback_route_gpu_promoted(POULSBACK_ROUTE_UNMEASURED, true, 3, band_px(GROUP_ROWS), 2));
    CHECK(!poulsback_route_gpu_promoted(POULSBACK_ROUTE_OVER_2D, false, 16384, 0, 1) &&
          poulsback_route_gpu_promoted(POULSBACK_ROUTE_OVER_2D, false, 16385, 0, 1) &&
          poulsback_route_gpu_promoted(POULSBACK_ROUTE_OVER_2D, true, 3, 0, 1));
    for (int c = POULSBACK_ROUTE_FB; c < POULSBACK_ROUTE_OVER_2D; c++)
        for (uint64_t px = 1; px <= (uint64_t)1 << 24; px *= 4)
            CHECK(poulsback_route_gpu_promoted((enum poulsback_route_class)c, false, px,
                                               band_px(FRONT_HEIGHT), 3) ==
                  poulsback_route_gpu((enum poulsback_route_class)c, false, px,
                                      band_px(FRONT_HEIGHT), 3));
    CHECK(!poulsback_route_gpu(POULSBACK_ROUTE_FB, false, (uint64_t)160 * 2048 * 2048,
                               band_px(GROUP_ROWS), 160));
    CHECK(!one_quad(POULSBACK_ROUTE_FB, false, 1, 0));
    CHECK(!one_quad(POULSBACK_ROUTE_FB, false, (uint64_t)1 << 22, band_px(GROUP_ROWS)));
}

/* The sources the size sweeps drew on both boards: an opaque ARGB pixmap and an
 * opaque 8 x 8 tile cost fb a copy, 7.1 / 5.9 and 30.6 / 27.6 ns per pixel at 512 x 512, while
 * the GPU took 12.8 x / 14.8 x and 2.1 x / 2.2 x the fb time there: a source with no blending
 * pixel never goes to the GPU, one that blends everywhere keeps the table's rule. Atop of an ARGB
 * source onto the opaque front is pixman's Over (optimize_operator), and an A8 source under Over
 * combines in the same groups (opaque 512 x 512: fb 7.2 ns per pixel, the GPU 12.6 x the fb time
 * on the Dell), so the BLEND class is sampled alike. */
static void data(void)
{
    const enum poulsback_route_class cls[5] = {
        POULSBACK_ROUTE_OVER_ARGB, POULSBACK_ROUTE_OVER_TILE, POULSBACK_ROUTE_BLEND,
        POULSBACK_ROUTE_OVER_ARGB_INSIDE, POULSBACK_ROUTE_BLEND_INSIDE};
    for (unsigned c = 0; c < 5; c++) {
        CHECK(poulsback_route_data_dependent(cls[c]));
        for (unsigned side = 4; side <= 2048; side += 4) {
            const uint64_t px = (uint64_t)side * side;
            const uint64_t band = band_px(side + GROUP_ROWS);
            /* All of it blends: the table. None of it: never the GPU, at any size; an opaque tile
             * (fb 31 ns per pixel, the 13-instruction program 25 plus the band) not within a
             * front's area. */
            CHECK(poulsback_route_gpu_data(cls[c], px, band, 100) ==
                  one_quad(cls[c], false, px, band));
            CHECK(
                !poulsback_route_gpu_data(cls[c], px, band, 0) ||
                (cls[c] == POULSBACK_ROUTE_OVER_TILE && px > (uint64_t)FRONT_WIDTH * FRONT_HEIGHT));
            /* More blending pixels never move a quad from the GPU to fb. */
            for (unsigned pct = 0; pct < 100; pct++)
                CHECK(!poulsback_route_gpu_data(cls[c], px, band, pct) ||
                      poulsback_route_gpu_data(cls[c], px, band, pct + 1));
        }
    }
    /* The sweep's cases: opaque ARGB 384 and 512 (GPU 15 x slower), opaque tile 192..512. */
    CHECK(one_quad(POULSBACK_ROUTE_OVER_ARGB, false, 384 * 384, band_px(384 + GROUP_ROWS)));
    CHECK(!poulsback_route_gpu_data(POULSBACK_ROUTE_OVER_ARGB, 384 * 384, band_px(384 + GROUP_ROWS),
                                    0));
    CHECK(!poulsback_route_gpu_data(POULSBACK_ROUTE_OVER_ARGB, 512 * 512, band_px(512 + GROUP_ROWS),
                                    0));
    CHECK(
        !poulsback_route_gpu_data(POULSBACK_ROUTE_BLEND, 512 * 512, band_px(512 + GROUP_ROWS), 0));
    for (unsigned side = 192; side <= 512; side += 64)
        CHECK(!poulsback_route_gpu_data(POULSBACK_ROUTE_OVER_TILE, (uint64_t)side * side,
                                        band_px(side + GROUP_ROWS), 0));
    /* A photograph with a soft edge: a 1 % blend repays nothing at 512 x 512, nor does half of
     * its pixels (fb costs 61 ns per pixel then, the GPU 59 plus the band); nine tenths do. */
    CHECK(!poulsback_route_gpu_data(POULSBACK_ROUTE_OVER_ARGB, 512 * 512, band_px(512 + GROUP_ROWS),
                                    1));
    CHECK(!poulsback_route_gpu_data(POULSBACK_ROUTE_OVER_ARGB, 512 * 512, band_px(512 + GROUP_ROWS),
                                    50));
    CHECK(poulsback_route_gpu_data(POULSBACK_ROUTE_OVER_ARGB, 512 * 512, band_px(512 + GROUP_ROWS),
                                   90));
    /* The other classes do not read the source's pixels. */
    CHECK(!poulsback_route_data_dependent(POULSBACK_ROUTE_UNMEASURED));
    CHECK(!poulsback_route_data_dependent(POULSBACK_ROUTE_FB));
    CHECK(!poulsback_route_data_dependent(POULSBACK_ROUTE_OVER_SOLID_A8));
    CHECK(!poulsback_route_data_dependent(POULSBACK_ROUTE_OVER_SOLID));
}

/* An Over on the 2D core: no key names it, small ones stay on fb, which a wait makes no dearer, the
 * band never matters, and it wins from a smaller size than any class of the 3D core. */
static void over_2d(void)
{
    const enum poulsback_route_class cls = POULSBACK_ROUTE_OVER_2D;
    CHECK(!one_quad(cls, false, 2280, 0) && one_quad(cls, false, 2310, 0));
    CHECK(poulsback_route_data_dependent(cls) && poulsback_route_inside(cls) == cls);
    for (uint64_t px = 1; px <= (uint64_t)1 << 24; px *= 2) {
        CHECK(!poulsback_route_gpu_data(cls, px, 0, 0)); /* a copy or a skip for fb */
        CHECK(!one_quad(POULSBACK_ROUTE_OVER_ARGB_INSIDE, false, px, band_px(GROUP_ROWS)) ||
              one_quad(cls, false, px, 0));
    }
}

/* The sampling: every point inside its rectangle, a source with a period read at every phase
 * whatever the rectangle's size (a 544 x 544 quad over an 8 x 8 tile, which a lattice of 17 columns
 * read at one column of the tile), the picks spread in proportion to the areas. */
static void sampling(void)
{
    for (uint32_t w = 1; w <= 70; w++)
        for (uint32_t h = 1; h <= 70; h++)
            for (unsigned k = 0; k < 256; k++) {
                uint32_t x, y;
                poulsback_route_sample_point(k, w, h, &x, &y);
                CHECK(x < w && y < h);
            }
    static const uint32_t sizes[] = {136, 272, 512, 544, 1024, 2040, 2047};
    for (unsigned a = 0; a < sizeof(sizes) / sizeof(sizes[0]); a++)
        for (unsigned b = 0; b < sizeof(sizes) / sizeof(sizes[0]); b++) {
            bool phase[8][8] = {{false}};
            unsigned phases = 0;
            for (unsigned k = 0; k < 256; k++) {
                uint32_t x, y;
                poulsback_route_sample_point(k, sizes[a], sizes[b], &x, &y);
                CHECK(x < sizes[a] && y < sizes[b]);
                phases += !phase[y % 8][x % 8];
                phase[y % 8][x % 8] = true;
            }
            CHECK(phases >= 56); /* of 64: 256 uniform samples miss about one */
        }
    /* The picks cover [0, total) evenly: each quarter holds 64 +- 16, and two rectangles of areas
     * 999 and 1 hold 256 samples in that proportion. */
    unsigned quarter[4] = {0};
    unsigned big = 0;
    for (unsigned k = 0; k < 256; k++) {
        const uint64_t at = poulsback_route_sample_pick(k, 1 << 20);
        CHECK(at < (1u << 20));
        quarter[at >> 18]++;
        big += poulsback_route_sample_pick(k, 1000) < 999;
    }
    for (unsigned q = 0; q < 4; q++)
        CHECK(quarter[q] >= 48 && quarter[q] <= 80);
    CHECK(big >= 250);
    CHECK(poulsback_route_sample_pick(0, 1) == 0 && poulsback_route_sample_pick(255, 1) == 0);
}

/* pixman's Over (SSE2) takes four pixels at a time: it copies the group when every alpha is one and
 * skips it when every pixel is zero, else blends all four. */
static void groups(void)
{
    const uint32_t opaque[4] = {0xff000000u, 0xff123456u, 0xffffffffu, 0xff000001u};
    const uint32_t zero[4] = {0, 0, 0, 0};
    CHECK(!poulsback_route_group_blends(opaque));
    CHECK(!poulsback_route_group_blends(zero));
    for (unsigned i = 0; i < 4; i++) {
        uint32_t one_soft[4] = {0xff102030u, 0xff102030u, 0xff102030u, 0xff102030u};
        one_soft[i] = 0x80102030u;
        CHECK(poulsback_route_group_blends(one_soft));
        uint32_t one_set[4] = {0, 0, 0, 0};
        one_set[i] = 0x01000000u; /* a pixel of alpha 1 */
        CHECK(poulsback_route_group_blends(one_set));
        one_set[i] = 0x00000001u; /* alpha 0 but not zero: pixman blends it */
        CHECK(poulsback_route_group_blends(one_set));
        uint32_t soft_zero[4] = {0xff102030u, 0xff102030u, 0xff102030u, 0xff102030u};
        soft_zero[i] = 0;
        CHECK(poulsback_route_group_blends(soft_zero));
    }
}

/* An Over declined with a mask makes the OutReverse/Add pair of the same pictures refuse, once. */
static void fb_over(void)
{
    int s, m, d, other;
    struct poulsback_route_fb_over n = {0};
    CHECK(!poulsback_route_fb_over_refuses(&n, false, true, &s, &m, &d)); /* nothing noted */
    poulsback_route_fb_over_note(&n, &s, &m, &d);
    CHECK(!poulsback_route_fb_over_refuses(&n, false, false, &s, &m,
                                           &d)); /* Src, Add of a solid... */
    CHECK(!poulsback_route_fb_over_refuses(&n, false, true, &s, &m, &other)); /* another picture */
    CHECK(!poulsback_route_fb_over_refuses(&n, false, true, &s, NULL, &d));
    CHECK(poulsback_route_fb_over_refuses(&n, false, true, &s, &m, &d));
    CHECK(!poulsback_route_fb_over_refuses(&n, false, true, &s, &m, &d)); /* cleared by the match */
    poulsback_route_fb_over_note(&n, &s, &m, &d);
    CHECK(!poulsback_route_fb_over_refuses(&n, true, false, &s, &m, &d)); /* a new Over clears it */
    CHECK(!poulsback_route_fb_over_refuses(&n, false, true, &s, &m, &d));
    poulsback_route_fb_over_note(&n, &s, NULL, &d); /* no mask is never noted as a match */
    CHECK(!poulsback_route_fb_over_refuses(&n, false, true, &s, NULL, &d));
}

int main(void)
{
    classes();
    flips();
    data();
    over_2d();
    sampling();
    groups();
    forced();
    fb_over();
    printf("PASS: Render route table (%lu checks)\n", checks);
    return 0;
}
