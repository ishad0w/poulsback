// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_render_trap.h"

/* pixman's rule. */
static bool skipped(const struct poulsback_trap *t)
{
    return t->left_y1 == t->left_y2 || t->right_y1 == t->right_y2 || t->bottom <= t->top;
}

static bool vertical(const struct poulsback_trap *t)
{
    return t->left_x1 == t->left_x2 && t->right_x1 == t->right_x2;
}

bool poulsback_trap_empty(const struct poulsback_trap *t)
{
    return skipped(t) || (vertical(t) && t->left_x1 >= t->right_x1);
}

/* A whole pixel well inside X's 16-bit coordinates. */
static bool whole(int32_t f)
{
    return (f & 0xffff) == 0 && f >= -(16384 << 16) && f <= (16384 << 16);
}

bool poulsback_trap_box(const struct poulsback_trap *t, struct poulsback_trap_box *box)
{
    if (poulsback_trap_empty(t) || !vertical(t) || !whole(t->left_x1) || !whole(t->right_x1) ||
        !whole(t->top) || !whole(t->bottom))
        return false;
    box->x1 = t->left_x1 / 65536;
    box->x2 = t->right_x1 / 65536;
    box->y1 = t->top / 65536;
    box->y2 = t->bottom / 65536;
    return true;
}

/* X's source origins are 16 bits. */
static bool fits(long v)
{
    return v >= -32768 && v <= 32767;
}

bool poulsback_trap_mask_a8(uint32_t format, unsigned depth)
{
    return depth == 8 && (format | (uint32_t)depth << 24) == UINT32_C(0x08018000); /* PICT_a8 */
}

bool poulsback_trap_plan(uint8_t op, const struct poulsback_trap *traps, int count, int sx, int sy,
                         struct poulsback_trap *kept, struct poulsback_trap_plan *plan)
{
    /* Render's Src and Over. */
    if ((op != 1 && op != 3) || count < 1 || count > POULSBACK_TRAP_SPLIT_MAX)
        return false;
    struct poulsback_trap_box b;
    long area = POULSBACK_TRAP_BOX_MIN - 1;
    int found = -1;
    for (int i = 0; i < count; i++)
        if (poulsback_trap_box(&traps[i], &b) && (long)(b.x2 - b.x1) * (b.y2 - b.y1) > area) {
            area = (long)(b.x2 - b.x1) * (b.y2 - b.y1);
            plan->box = b;
            found = i;
        }
    plan->n = 0;
    for (int i = 0; i < count; i++)
        if (i != found && !poulsback_trap_empty(&traps[i]))
            kept[plan->n++] = traps[i];
    if (found < 0 && plan->n == count)
        return false;
    /* fb and EXA anchor the source at the first trapezoid's left top point, in whole pixels. */
    const long ax = (long)sx - (traps[0].left_x1 >> 16), ay = (long)sy - (traps[0].left_y1 >> 16);
    plan->has_box = found >= 0;
    plan->box_sx = plan->has_box ? (int)(ax + plan->box.x1) : 0;
    plan->box_sy = plan->has_box ? (int)(ay + plan->box.y1) : 0;
    plan->kept_sx = plan->n ? (int)(ax + (kept[0].left_x1 >> 16)) : 0;
    plan->kept_sy = plan->n ? (int)(ay + (kept[0].left_y1 >> 16)) : 0;
    plan->rest = plan->n   ? POULSBACK_TRAP_REST_KEPT
                 : op == 1 ? POULSBACK_TRAP_REST_CLEAR
                           : POULSBACK_TRAP_REST_NONE;
    /* X would wrap an offset beyond 16 bits: such a request stays whole. */
    return fits(ax) && fits(ay) &&
           (!plan->has_box || (fits(ax + plan->box.x1) && fits(ay + plan->box.y1))) &&
           (!plan->n || (fits(ax + (kept[0].left_x1 >> 16)) && fits(ay + (kept[0].left_y1 >> 16))));
}
