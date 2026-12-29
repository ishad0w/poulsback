// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The draw-mask objects (src/raster/sgx535_draw_mask.c): EMGD-form word vectors
 * and the scissor sequence (docs/re/findings/fragment-state-and-textures.md#isp-state-and-epilogues) and
 * the refusals. CPU only. */
#include "sgx535_draw_mask.h"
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

static bool rect_is(const struct sgx535_rect *r, int x0, int y0, int x1, int y1)
{
    return r->x0 == x0 && r->y0 == y0 && r->x1 == x1 && r->y1 == y1;
}

int main(void)
{
    /* a: GL (16, 16, 32, 32) in the 256-high window, rows 208..240; b: GL (176, -16, 316, 96)
     * beyond the target; empty: GL (0, 64, 0, 0) */
    const struct sgx535_rect whole = {0, 0, 256, 256};
    const struct sgx535_draw_mask a = {{16, 208, 48, 240}, whole},
                                  b = {{176, 176, 492, 272}, whole},
                                  empty = {{0, 192, 0, 192}, whole};
    struct sgx535_draw_mask to = a;
    struct sgx535_mask_object o[SGX535_MASK_OBJECTS];
    /* from the whole target: clear it, set the scissor (EMGD's words) */
    CHECK(sgx535_draw_mask_objects(NULL, &to, 256, 256, o) == 2);
    CHECK(o[0].ispa == 0x07f00300 && o[0].ispb == 0xf0 && o[0].ispc == 0 &&
          rect_is(&o[0].rect, 0, 0, 256, 256));
    CHECK(o[1].ispa == 0x07f00300 && o[1].ispc == 0x02000000 &&
          rect_is(&o[1].rect, 16, 208, 48, 240));
    /* one scissor to the next: clear the old, set the new */
    to = b;
    CHECK(sgx535_draw_mask_objects(&a, &to, 256, 256, o) == 2 && o[0].ispc == 0 &&
          rect_is(&o[0].rect, 16, 208, 48, 240) && o[1].ispc == 0x02000000 &&
          rect_is(&o[1].rect, 176, 176, 492, 272));
    /* to an empty scissor: only the clear; from it: only the set */
    to = empty;
    CHECK(sgx535_draw_mask_objects(&b, &to, 256, 256, o) == 1 && o[0].ispc == 0);
    to = a;
    CHECK(sgx535_draw_mask_objects(&empty, &to, 256, 256, o) == 1 && o[0].ispc == 0x02000000);
    /* scissor off: the whole target set */
    CHECK(sgx535_draw_mask_objects(&a, NULL, 256, 256, o) == 1 && o[0].ispc == 0x02000000 &&
          rect_is(&o[0].rect, 0, 0, 256, 256));
    /* refusals */
    CHECK(sgx535_draw_mask_objects(NULL, &to, 0, 256, o) < 0);
    CHECK(sgx535_draw_mask_objects(NULL, &to, 256, 8192, o) < 0);
    CHECK(sgx535_draw_mask_objects(NULL, &to, 256, 256, NULL) < 0);
    /* a box: cleared in place of the target, set in its place */
    const struct sgx535_draw_mask small = {{100, 100, 164, 164}, {68, 68, 196, 196}};
    to = small;
    CHECK(sgx535_draw_mask_objects(NULL, &to, 256, 256, o) == 2 && o[0].ispc == 0 &&
          rect_is(&o[0].rect, 68, 68, 196, 196) && rect_is(&o[1].rect, 100, 100, 164, 164));
    CHECK(sgx535_draw_mask_objects(&small, NULL, 256, 256, o) == 1 && o[0].ispc == 0x02000000 &&
          rect_is(&o[0].rect, 68, 68, 196, 196));
    /* it grows on every side: the rows above and below, the columns beside the old one, the old cut,
     * the new cut */
    to = a;
    CHECK(sgx535_draw_mask_objects(&small, &to, 256, 256, o) == 6 &&
          rect_is(&to.box, 0, 0, 256, 256));
    CHECK(rect_is(&o[0].rect, 0, 0, 256, 68) && rect_is(&o[1].rect, 0, 196, 256, 256) &&
          rect_is(&o[2].rect, 0, 68, 68, 196) && rect_is(&o[3].rect, 196, 68, 256, 196) &&
          rect_is(&o[4].rect, 100, 100, 164, 164) && rect_is(&o[5].rect, 16, 208, 48, 240));
    for (unsigned i = 0; i < 6; i++)
        CHECK(o[i].ispc == (i == 5 ? 0x02000000u : 0));
    /* on one side, under the same cut: that side alone */
    to = (struct sgx535_draw_mask){small.pass, {100, 80, 220, 180}};
    CHECK(sgx535_draw_mask_objects(&small, &to, 256, 256, o) == 1 && o[0].ispc == 0 &&
          rect_is(&o[0].rect, 196, 68, 220, 196) && rect_is(&to.box, 68, 68, 220, 196));
    /* a box inside the old one keeps that */
    to = (struct sgx535_draw_mask){{110, 110, 120, 120}, {90, 90, 140, 140}};
    CHECK(sgx535_draw_mask_objects(&small, &to, 256, 256, o) == 2 &&
          rect_is(&to.box, 68, 68, 196, 196));
    printf("PASS: sgx535 draw mask (%lu checks)\n", checks);
    return 0;
}
