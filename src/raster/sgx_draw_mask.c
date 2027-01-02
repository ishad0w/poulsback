// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx_draw_mask.h"
#include <string.h>

/* Pass type 3 (viewport), depth ALWAYS, no tag or depth write, ISPB and ISPC
 * present (EMGD's 0x07f00300); ISPB's UPASSCTL 15. */
#define MASK_ISPA UINT32_C(0x07f00300)
#define MASK_ISPB UINT32_C(0x000000f0)
#define MASK_SET (UINT32_C(1) << 25)

static bool empty(const struct sgx_rect *r)
{
    return r->x0 >= r->x1 || r->y0 >= r->y1;
}

static int object(struct sgx_mask_object *o, const struct sgx_rect *r, bool set)
{
    if (empty(r))
        return 0;
    *o = (struct sgx_mask_object){MASK_ISPA, MASK_ISPB, set ? MASK_SET : 0u, *r};
    return 1;
}

int sgx_draw_mask_objects(const struct sgx_draw_mask *from, struct sgx_draw_mask *to,
                          uint32_t width, uint32_t height,
                          struct sgx_mask_object out[SGX_MASK_OBJECTS])
{
    const struct sgx_rect whole = {0, 0, (int32_t)width, (int32_t)height};
    int n = 0;
    if (!out || !width || !height || width > 4096u || height > 4096u)
        return -1;
    if (!to)
        return object(out, from ? &from->box : &whole, true);
    if (!from) {
        n += object(&out[n], &to->box, false);
    } else {
        const struct sgx_rect old = from->box;
        struct sgx_rect *b = &to->box;
        b->x0 = b->x0 < old.x0 ? b->x0 : old.x0, b->y0 = b->y0 < old.y0 ? b->y0 : old.y0;
        b->x1 = b->x1 > old.x1 ? b->x1 : old.x1, b->y1 = b->y1 > old.y1 ? b->y1 : old.y1;
        const struct sgx_rect grown[4] = {{b->x0, b->y0, b->x1, old.y0},
                                          {b->x0, old.y1, b->x1, b->y1},
                                          {b->x0, old.y0, old.x0, old.y1},
                                          {old.x1, old.y0, b->x1, old.y1}};
        for (unsigned i = 0; i < 4u; i++)
            n += object(&out[n], &grown[i], false);
        if (!memcmp(&from->pass, &to->pass, sizeof(to->pass)))
            return n;
        n += object(&out[n], &from->pass, false);
    }
    return n + object(&out[n], &to->pass, true);
}
