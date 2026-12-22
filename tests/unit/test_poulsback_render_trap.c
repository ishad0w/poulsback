// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's trapezoid split (src/xorg/poulsback_render_trap.c): which trapezoids cover no sample
 * and which cover a whole box, and the plan for a Src or Over request: the largest box of at least
 * 4096 pixels without a mask, the box's own trapezoid and those that cover nothing left out, the
 * sources anchored as X anchors them. Drawn as the DDX draws a plan (the box, then the kept
 * trapezoids or Src's clear through the clip less the box), every request gives pixman's own
 * pixels: GTK's rounded background and shadow sides, and random ones of boxes, sloped and empty
 * trapezoids onto A8, xRGB and ARGB, with solid, image and repeating sources, through clips of one
 * and two boxes. CPU only; pixman is the reference. */
#include "poulsback_render_trap.h"
#include <pixman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks, splits;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define FX(v) ((int32_t)((v) * 65536.0 + ((v) < 0 ? -0.5 : 0.5)))

static struct poulsback_trap trap(double top, double bottom, double lx1, double ly1, double lx2,
                                  double ly2, double rx1, double ry1, double rx2, double ry2)
{
    return (struct poulsback_trap){FX(top), FX(bottom), FX(lx1), FX(ly1), FX(lx2),
                                   FX(ly2), FX(rx1),    FX(ry1), FX(rx2), FX(ry2)};
}

static struct poulsback_trap *kept_many(void)
{
    static struct poulsback_trap kept[POULSBACK_TRAP_SPLIT_MAX + 1];
    return kept;
}

static void rules(void)
{
    struct poulsback_trap_box box;
    /* X's A8 PictFormat, as a trapezoid request names it, and pixman's code of the same format */
    CHECK(poulsback_trap_mask_a8(0x18000u, 8) && poulsback_trap_mask_a8(PIXMAN_a8, 8));
    CHECK(!poulsback_trap_mask_a8(0x18000u, 1) && !poulsback_trap_mask_a8(0x1000u, 1) &&
          !poulsback_trap_mask_a8(0x28888u, 32));
    const struct poulsback_trap body = trap(0, 666, 0, -86, 0, 666, 1024, -86, 1024, 666),
                                side = trap(0, 644, 24, -86, 24, 666, 24, 0, 24, 644),
                                crossed = trap(0, 9, 30, 0, 30, 9, 20, 0, 20, 9),
                                flat = trap(0, 9, 0, 3, 5, 3, 9, 0, 9, 9),
                                low = trap(5, 5, 0, 0, 0, 9, 9, 0, 9, 9),
                                half = trap(0, 9.5, 0, 0, 0, 9, 9, 0, 9, 9),
                                slope = trap(0, 9, 0, 0, 1, 9, 9, 0, 9, 9),
                                far = trap(0, 9, 0, 0, 0, 9, 16385, 0, 16385, 9);
    CHECK(poulsback_trap_box(&body, &box) && box.x1 == 0 && box.y1 == 0 && box.x2 == 1024 &&
          box.y2 == 666 && !poulsback_trap_empty(&body));
    CHECK(poulsback_trap_empty(&side) && !poulsback_trap_box(&side, &box));
    CHECK(poulsback_trap_empty(&crossed) && poulsback_trap_empty(&flat) &&
          poulsback_trap_empty(&low));
    CHECK(!poulsback_trap_empty(&half) && !poulsback_trap_box(&half, &box));
    CHECK(!poulsback_trap_empty(&slope) && !poulsback_trap_box(&slope, &box));
    CHECK(!poulsback_trap_box(&far, &box));
    const struct poulsback_trap neg = trap(-20, -4, -30, 0, -30, 9, -2, 0, -2, 9);
    CHECK(poulsback_trap_box(&neg, &box) && box.x1 == -30 && box.y1 == -20 && box.x2 == -2 &&
          box.y2 == -4);
    /* The largest box of at least 4096 pixels; empties and the box left out, order kept; the
     * sources anchored at the first trapezoid's left top point, (0, -86) here. */
    struct poulsback_trap list[5] = {side, trap(0, 63, 0, 0, 0, 63, 64, 0, 64, 63), slope, body,
                                     crossed},
                          kept[5];
    struct poulsback_trap_plan plan;
    CHECK(poulsback_trap_plan(PIXMAN_OP_SRC, list, 5, 10, 20, kept, &plan) && plan.has_box &&
          plan.box.x2 == 1024 && plan.box_sx == 10 - 24 && plan.box_sy == 20 + 86 && plan.n == 2 &&
          !memcmp(&kept[0], &list[1], sizeof(kept[0])) &&
          !memcmp(&kept[1], &list[2], sizeof(kept[0])) && plan.kept_sx == 10 - 24 &&
          plan.kept_sy == 20 + 86 && plan.rest == POULSBACK_TRAP_REST_KEPT);
    CHECK(!poulsback_trap_plan(PIXMAN_OP_SRC, list + 1, 2, 0, 0, kept, &plan)); /* 64 x 63: small */
    CHECK(poulsback_trap_plan(PIXMAN_OP_SRC, &side, 1, 0, 0, kept, &plan) && !plan.has_box &&
          !plan.n && plan.rest == POULSBACK_TRAP_REST_CLEAR);
    CHECK(poulsback_trap_plan(PIXMAN_OP_OVER, &side, 1, 0, 0, kept, &plan) &&
          plan.rest == POULSBACK_TRAP_REST_NONE);
    CHECK(!poulsback_trap_plan(PIXMAN_OP_SRC, &slope, 1, 0, 0, kept, &plan));
    CHECK(!poulsback_trap_plan(PIXMAN_OP_ADD, list, 5, 0, 0, kept, &plan));
    CHECK(!poulsback_trap_plan(PIXMAN_OP_IN, list, 5, 0, 0, kept, &plan));
    CHECK(!poulsback_trap_plan(PIXMAN_OP_SRC, list, 0, 0, 0, kept, &plan));
    /* An offset of 30000 + 10000 wraps in X's 16 bits, though the box's own origin fits. */
    const struct poulsback_trap left = trap(0, 100, -10000, 0, -10000, 100, -9900, 0, -9900, 100);
    CHECK(!poulsback_trap_plan(PIXMAN_OP_SRC, &left, 1, 30000, 0, kept, &plan));
    CHECK(poulsback_trap_plan(PIXMAN_OP_SRC, &left, 1, -12000, 0, kept, &plan) &&
          plan.box_sx == -12000);
    CHECK(!poulsback_trap_plan(PIXMAN_OP_SRC, list, 5, 0, 32700, kept,
                               &plan)); /* 32786: past X's 16 bits */
    struct poulsback_trap many[POULSBACK_TRAP_SPLIT_MAX + 1];
    for (int i = 0; i <= POULSBACK_TRAP_SPLIT_MAX; i++)
        many[i] = body;
    CHECK(poulsback_trap_plan(PIXMAN_OP_SRC, many, POULSBACK_TRAP_SPLIT_MAX, 0, 0, kept_many(),
                              &plan) &&
          plan.n == POULSBACK_TRAP_SPLIT_MAX - 1);
    CHECK(!poulsback_trap_plan(PIXMAN_OP_SRC, many, POULSBACK_TRAP_SPLIT_MAX + 1, 0, 0, kept_many(),
                               &plan));
}

static unsigned seed = 12345;
static unsigned rnd(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

/* One request onto a W x H target of FORMAT holding random pixels, through CLIP: pixman whole, and
 * as the DDX splits it; X anchors the source at the first trapezoid's left top point. */
static void request(pixman_op_t op, pixman_image_t *src, pixman_format_code_t format, int w, int h,
                    const pixman_box32_t *clip, int clip_count, const struct poulsback_trap *traps,
                    int count, int sx, int sy)
{
    const int bpp = (int)(PIXMAN_FORMAT_BPP(format) / 8), stride = (w * bpp + 3) & ~3;
    uint8_t *a = malloc((size_t)stride * (size_t)h), *b = malloc((size_t)stride * (size_t)h);
    CHECK(a && b);
    for (int i = 0; i < stride * h; i++)
        a[i] = b[i] = (uint8_t)rnd();
    pixman_image_t *whole = pixman_image_create_bits(format, w, h, (uint32_t *)(void *)a, stride),
                   *split = pixman_image_create_bits(format, w, h, (uint32_t *)(void *)b, stride);
    pixman_region32_t region, rest;

    pixman_region32_init_rects(&region, clip, clip_count);
    pixman_image_set_clip_region32(whole, &region);
    const int ax = sx - (traps[0].left_x1 >> 16), ay = sy - (traps[0].left_y1 >> 16);
    pixman_composite_trapezoids(op, src, whole, PIXMAN_a8, ax, ay, 0, 0, count,
                                (const pixman_trapezoid_t *)traps);
    struct poulsback_trap kept[POULSBACK_TRAP_SPLIT_MAX];
    struct poulsback_trap_plan plan;
    if (!poulsback_trap_plan((uint8_t)op, traps, count, sx, sy, kept, &plan)) {
        /* no split: X draws the request as it is */
        pixman_image_set_clip_region32(split, &region);
        pixman_composite_trapezoids(op, src, split, PIXMAN_a8, ax, ay, 0, 0, count,
                                    (const pixman_trapezoid_t *)traps);
    } else {
        pixman_region32_init(&rest);
        pixman_region32_copy(&rest, &region);
        if (plan.has_box) {
            const struct poulsback_trap_box *box = &plan.box;
            pixman_image_set_clip_region32(split, &region);
            pixman_image_composite32(op, src, NULL, split, plan.box_sx, plan.box_sy, 0, 0, box->x1,
                                     box->y1, box->x2 - box->x1, box->y2 - box->y1);
            pixman_region32_t inside;
            pixman_region32_init_rect(&inside, box->x1, box->y1, (unsigned)(box->x2 - box->x1),
                                      (unsigned)(box->y2 - box->y1));
            pixman_region32_subtract(&rest, &rest, &inside);
            pixman_region32_fini(&inside);
            splits++;
        }
        if (pixman_region32_not_empty(&rest) && plan.rest != POULSBACK_TRAP_REST_NONE) {
            pixman_image_set_clip_region32(split, &rest);
            /* fb anchors the kept trapezoids' source at kept[0]'s left top point */
            if (plan.rest == POULSBACK_TRAP_REST_KEPT)
                pixman_composite_trapezoids(op, src, split, PIXMAN_a8,
                                            plan.kept_sx - (kept[0].left_x1 >> 16),
                                            plan.kept_sy - (kept[0].left_y1 >> 16), 0, 0, plan.n,
                                            (const pixman_trapezoid_t *)kept);
            else
                pixman_image_composite32(PIXMAN_OP_CLEAR, src, NULL, split, 0, 0, 0, 0, 0, 0, w, h);
        }
        pixman_region32_fini(&rest);
    }
    /* xRGB's padding byte is no part of the picture: pixman writes it 0 when it stores a pixel the
     * operator leaves as it was, so only a pixel it stores tells. */
    if (format == PIXMAN_x8r8g8b8)
        for (int i = 0; i < w * h; i++) {
            ((uint32_t *)(void *)a)[i] &= 0xffffffu;
            ((uint32_t *)(void *)b)[i] &= 0xffffffu;
        }
    if (memcmp(a, b, (size_t)stride * (size_t)h)) {
        fprintf(stderr, "op %d format %x %dx%d: %d trapezoids\n", op, format, w, h, count);
        CHECK(!"the split's pixels differ from pixman's");
    }
    checks++;
    pixman_region32_fini(&region);
    pixman_image_unref(whole);
    pixman_image_unref(split);
    free(a);
    free(b);
}

static void gtk(void)
{
    /* The background: a box down to 666 and five rows of rounded corners below it. */
    struct poulsback_trap rounded[6] = {trap(0, 666, 0, -86, 0, 666, 1024, -86, 1024, 666)};
    for (int k = 1; k <= 5; k++) {
        const double y1 = 666 + 1.6 * (k - 1), y2 = 666 + 1.6 * k, in1 = 0.3 * (k - 1) * (k - 1),
                     in2 = 0.3 * k * k;
        rounded[k] = trap(y1, y2, in1, y1, in2, y2, 1024 - in1, y1, 1024 - in2, y2);
    }
    pixman_color_t white = {0xf0f0, 0xf0f0, 0xf0f0, 0xffff};
    pixman_image_t *solid = pixman_image_create_solid_fill(&white);
    const pixman_box32_t all = {0, 0, 1024, 674}, part = {10, 20, 990, 670},
                         two[2] = {{0, 0, 1024, 666}, {0, 666, 512, 674}};
    request(PIXMAN_OP_SRC, solid, PIXMAN_a8r8g8b8, 1024, 674, &all, 1, rounded, 6, 0, -86);
    request(PIXMAN_OP_SRC, solid, PIXMAN_a8r8g8b8, 1024, 674, &part, 1, rounded, 6, 0, -86);
    request(PIXMAN_OP_SRC, solid, PIXMAN_a8r8g8b8, 1024, 674, two, 2, rounded, 6, 0, -86);
    request(PIXMAN_OP_OVER, solid, PIXMAN_x8r8g8b8, 1024, 674, &all, 1, rounded, 6, 0, -86);
    pixman_image_unref(solid);
    /* A shadow side: Src of a repeating 74 x 1 gradient through a trapezoid of no width. */
    uint8_t ramp[76];
    for (int i = 0; i < 76; i++)
        ramp[i] = (uint8_t)(i * 3);
    pixman_image_t *gradient =
        pixman_image_create_bits(PIXMAN_a8, 74, 1, (uint32_t *)(void *)ramp, 76);
    pixman_image_set_repeat(gradient, PIXMAN_REPEAT_NORMAL);
    const pixman_box32_t side = {0, 0, 24, 644}, inner = {3, 5, 18, 600};
    for (int x = 0; x <= 24; x += 12) {
        const struct poulsback_trap edge = trap(0, 644, x, -86, x, 666, x, 0, x, 644);
        request(PIXMAN_OP_SRC, gradient, PIXMAN_a8, 24, 644, &side, 1, &edge, 1, 49, -86);
        request(PIXMAN_OP_SRC, gradient, PIXMAN_a8, 24, 644, &inner, 1, &edge, 1, 49, -86);
        request(PIXMAN_OP_OVER, gradient, PIXMAN_a8, 24, 644, &side, 1, &edge, 1, 49, -86);
    }
    pixman_image_unref(gradient);
}

static void random_requests(void)
{
    enum { W = 157, H = 113 };
    static const pixman_op_t ops[] = {PIXMAN_OP_SRC, PIXMAN_OP_OVER, PIXMAN_OP_SRC, PIXMAN_OP_OVER,
                                      PIXMAN_OP_ADD};
    static const pixman_format_code_t formats[] = {PIXMAN_a8, PIXMAN_a8r8g8b8, PIXMAN_x8r8g8b8};
    uint32_t *pixels = malloc(W * H * 4);
    CHECK(pixels);
    for (int i = 0; i < W * H; i++)
        pixels[i] = rnd() * 2654435761u;
    for (int it = 0; it < 4000; it++) {
        struct poulsback_trap traps[6];
        const int count = 1 + (int)(rnd() % 6);
        for (int i = 0; i < count; i++) {
            const int x1 = (int)(rnd() % (W / 2 + 5)) - 5, x2 = W / 3 + (int)(rnd() % W),
                      y1 = (int)(rnd() % (H / 2 + 5)) - 5, y2 = y1 + (int)(rnd() % H);
            const double a = (rnd() % 200) / 7.0;
            switch (rnd() % 5) {
            case 0: /* a box, its edges' points anywhere on them */
                traps[i] = trap(y1, y2, x1, y1 - 3, x1, y2 + 7, x2, y1, x2, y2);
                break;
            case 1: /* vertical edges at or past each other */
                traps[i] = trap(y1, y2, x2, -86, x2, 666, x1, 0, x1, 644);
                break;
            case 2: /* sloped, off whole pixels */
                traps[i] = trap(y1 + a / 9, y2, x1 + a / 3, y1, x1, y2, x2, y1, x2 - a / 5, y2);
                break;
            case 3: /* a horizontal edge */
                traps[i] = trap(y1, y2, x1, y1, x1, y1, x2, y1, x2, y2);
                break;
            default: /* vertical, off whole pixels */
                traps[i] = trap(y1, y2 + 0.5, x1 + 0.25, 0, x1 + 0.25, 9, x2, 0, x2, 9);
            }
        }
        pixman_image_t *src;
        if (rnd() % 2) {
            const uint16_t alpha = rnd() % 3 ? (uint16_t)rnd() : 0xffff;
            pixman_color_t c = {(uint16_t)((rnd() & 0xffff) * alpha / 0xffff),
                                (uint16_t)((rnd() & 0xffff) * alpha / 0xffff),
                                (uint16_t)((rnd() & 0xffff) * alpha / 0xffff), alpha};
            src = pixman_image_create_solid_fill(&c);
        } else {
            src = pixman_image_create_bits(PIXMAN_a8r8g8b8, W, H, pixels, W * 4);
            if (rnd() % 2)
                pixman_image_set_repeat(src, PIXMAN_REPEAT_NORMAL);
        }
        const pixman_box32_t clip = {(int)(rnd() % 10), (int)(rnd() % 10), W - (int)(rnd() % 10),
                                     H - (int)(rnd() % 10)};
        const pixman_box32_t two[2] = {{0, 0, W, H / 2}, {W / 3, H / 2, W, H}};
        const bool split_clip = rnd() % 4 == 0;
        request(ops[it % 5], src, formats[it % 3], W, H, split_clip ? two : &clip,
                split_clip ? 2 : 1, traps, count, (int)(rnd() % 20) - 10, (int)(rnd() % 20) - 10);
        pixman_image_unref(src);
    }
    free(pixels);
}

int main(void)
{
    rules();
    gtk();
    random_requests();
    CHECK(splits > 800); /* about one request in four has a box */
    printf("PASS: DDX trapezoid split (%lu checks, %lu boxes)\n", checks, splits);
    return 0;
}
