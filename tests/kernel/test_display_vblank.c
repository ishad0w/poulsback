// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The vblank count and the flip completion it gives (HW-DISP-004): a flip's
 * event is due at the first interrupt after the count read that follows its
 * BASE store whose count is past that read. Never before the latch, at most
 * one frame after it. */
#include "../../kernel/display/poulsback_display_vblank.h"

#include <stdio.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "display-vblank check %u line %d: %s\n", checks, __LINE__, #x);        \
        }                                                                                          \
    } while (0)

/* The Dell's panel mode: 1419 x 823 pixel clocks per frame. */
#define HTOTAL 0x058a04ffu
#define VBLANK 0x0336031fu
#define WIDTH 1419u
#define FRAME (WIDTH * 823u)
#define THRESHOLD (799u * WIDTH)

static poulsback_u32 count_at(poulsback_u64 t)
{
    return poulsback_display_vblank_count((poulsback_u32)(t / FRAME) & 0xffffff,
                                          (poulsback_u32)(t % FRAME), HTOTAL, VBLANK, 0);
}

/* Index of the vblank at which an interrupt delivers a flip stored at ts whose
 * count was read at tr; the interrupt of vblank k runs latency clocks after
 * the vblank start at k * FRAME + latch. */
static poulsback_u64 delivered(poulsback_u64 tr, poulsback_u32 latch, poulsback_u32 latency)
{
    poulsback_u32 target = (count_at(tr) + 1) & 0xffffff;
    for (poulsback_u64 k = tr / FRAME - 1;; k++) {
        poulsback_u64 ti = k * FRAME + latch + latency;
        if (ti > tr && ((count_at(ti) - target) & 0xffffff) < 0x800000)
            return k;
    }
}

/* HW-TNC-012: 1024x768 on Tunnel Creek's pipe B. The counter runs at 200 MHz, not at the 65 MHz of
 * the mode, stops at the hsync start of the line before the vblank and goes on when the vblank
 * starts. T counts 200 MHz clocks from a vblank's start; the interrupt runs 52 us after it. */
#define B_HTOTAL 0x053f03ffu
#define B_VBLANK 0x032502ffu
#define B_HSYNC 0x049f0417u
#define B_WIDTH 1344u
#define B_LINES 806u
#define B_FRAME 3343400u
#define B_PARK (767u * B_WIDTH + 1047u)
#define B_LATENCY 10400u
static poulsback_u32 parked_count(poulsback_u64 t, poulsback_u32 past)
{
    poulsback_u32 vblank = (poulsback_u32)(t / B_FRAME), clock = (poulsback_u32)(t % B_FRAME);
    poulsback_u32 pixel = B_PARK + 1 + clock, total = B_WIDTH * B_LINES;

    if (pixel < total) /* the frame before's lines of vblank */
        return poulsback_display_vblank_count(vblank, pixel, B_HTOTAL, B_VBLANK, past);
    pixel = pixel - total < B_PARK ? pixel - total : B_PARK;
    return poulsback_display_vblank_count(vblank + 1, pixel, B_HTOTAL, B_VBLANK, past);
}
/* A flip stored T clocks after vblank 5: the first interrupt whose count has reached the target. */
static poulsback_u64 parked_delivery(poulsback_u64 t, poulsback_u32 past)
{
    poulsback_u32 target = parked_count(5ull * B_FRAME + t, past) + 1;

    for (poulsback_u64 k = 5;; k++)
        if ((k * B_FRAME + B_LATENCY > 5ull * B_FRAME + t) &&
            parked_count(k * B_FRAME + B_LATENCY, past) >= target)
            return k;
}
static void parked(void)
{
    poulsback_u32 past = (B_HSYNC & 0x1fff) + 1, late = 0;

    for (poulsback_u32 t = 0; t < B_FRAME; t += 97) {
        CHECK(parked_delivery(t, past) == 6);
        late += parked_delivery(t, 0) != 6;
    }
    /* Without it the wait counts as the vblank: every store in it is a frame late. */
    CHECK(late > B_FRAME / 97 / 2);
}

int main(void)
{
    static const poulsback_u32 latches[] = {THRESHOLD, 799u * WIDTH + 1328u, 800u * WIDTH};
    static const poulsback_u32 latencies[] = {0, 2318, 30000, 500000};
    static const poulsback_u32 delays[] = {0, 60, 2500};
    static const poulsback_u64 starts[] = {5, 0xfffffe};
    unsigned exact = 0, late = 0;

    CHECK(poulsback_display_vblank_count(10, 0, HTOTAL, VBLANK, 0) == 10);
    CHECK(poulsback_display_vblank_count(10, THRESHOLD - 1, HTOTAL, VBLANK, 0) == 10);
    CHECK(poulsback_display_vblank_count(10, THRESHOLD, HTOTAL, VBLANK, 0) == 11);
    CHECK(poulsback_display_vblank_count(10, FRAME - 1, HTOTAL, VBLANK, 0) == 11);
    CHECK(poulsback_display_vblank_count(0xffffff, 0, HTOTAL, VBLANK, 0) == 0xffffff);
    CHECK(poulsback_display_vblank_count(0xffffff, THRESHOLD, HTOTAL, VBLANK, 0) == 0);

    parked();
    for (unsigned s = 0; s < sizeof(starts) / sizeof(starts[0]); s++)
        for (unsigned l = 0; l < sizeof(latches) / sizeof(latches[0]); l++)
            for (unsigned i = 0; i < sizeof(latencies) / sizeof(latencies[0]); i++)
                for (unsigned d = 0; d < sizeof(delays) / sizeof(delays[0]); d++)
                    for (poulsback_u64 p = 0; p < 2 * FRAME; p += 97) {
                        poulsback_u64 ts = starts[s] * FRAME + p, tr = ts + delays[d];
                        /* The store latches at the first vblank start after it. */
                        poulsback_u64 k_latch = ts / FRAME + (ts % FRAME >= latches[l]);
                        poulsback_u64 k = delivered(tr, latches[l], latencies[i]);
                        CHECK(k >= k_latch);
                        CHECK(k <= k_latch + 1);
                        if (k == k_latch)
                            exact++;
                        else
                            late++;
                    }
    /* Late deliveries come only from reads in the margin before the vblank
     * start or across it: a small share. */
    CHECK(late * 50 < exact);
    printf("display-vblank: %u checks, %u failures (%u exact, %u one frame late)\n", checks,
           failures, exact, late);
    return failures != 0;
}
