// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_render_tile.h"

static int lesser(int a, int b)
{
    return a < b ? a : b;
}

static int greater(int a, int b)
{
    return a > b ? a : b;
}

bool poulsback_render_extent(const struct poulsback_render_rect *rect, uint32_t count, int width,
                             int height, struct poulsback_render_box *out)
{
    struct poulsback_render_box e = {width, height, 0, 0};
    for (uint32_t i = 0; i < count; i++) {
        const struct poulsback_render_rect *q = &rect[i];
        const int x1 = greater(q->dx, 0), y1 = greater(q->dy, 0);
        const int x2 = lesser(q->dx + q->width, width), y2 = lesser(q->dy + q->height, height);
        if (x1 >= x2 || y1 >= y2)
            continue;
        e = (struct poulsback_render_box){lesser(e.x1, x1), lesser(e.y1, y1), greater(e.x2, x2),
                                          greater(e.y2, y2)};
    }
    *out = e;
    return e.x1 < e.x2;
}

bool poulsback_render_tile(const struct poulsback_render_box *extent, int max, uint32_t i,
                           struct poulsback_render_box *out)
{
    const uint32_t across = (uint32_t)((extent->x2 - extent->x1 + max - 1) / max);
    const uint32_t down = (uint32_t)((extent->y2 - extent->y1 + max - 1) / max);
    if (extent->x1 >= extent->x2 || extent->y1 >= extent->y2 || i >= across * down)
        return false;
    const int x = extent->x1 + (int)(i % across) * max, y = extent->y1 + (int)(i / across) * max;
    *out = (struct poulsback_render_box){x, y, lesser(x + max, extent->x2),
                                         lesser(y + max, extent->y2)};
    return true;
}

/* The texel coordinate at pixel P of a span of SIZE pixels from D0 whose texels run from T0 to T1.
 * Exact for Render's integer corners (T1 - T0 == SIZE). */
static float texel_at(float t0, float t1, int d0, int size, int p)
{
    return p == d0 ? t0 : p == d0 + size ? t1 : t0 + (t1 - t0) * (float)(p - d0) / (float)size;
}

uint32_t poulsback_render_clip(const struct poulsback_render_rect *rect, uint32_t count,
                               const struct poulsback_render_box *tile,
                               struct poulsback_render_rect *out,
                               struct poulsback_render_box *touched)
{
    uint32_t n = 0;
    *touched = (struct poulsback_render_box){tile->x2, tile->y2, tile->x1, tile->y1};
    for (uint32_t i = 0; i < count; i++) {
        const struct poulsback_render_rect *q = &rect[i];
        const int x1 = greater(q->dx, tile->x1), y1 = greater(q->dy, tile->y1);
        const int x2 = lesser(q->dx + q->width, tile->x2), y2 = lesser(q->dy + q->height, tile->y2);
        if (x1 >= x2 || y1 >= y2)
            continue;
        const int left = x1 - q->dx, top = y1 - q->dy;
        struct poulsback_render_rect *p = &out[n++];
        *p = (struct poulsback_render_rect){.sx = q->sx + left,
                                            .sy = q->sy + top,
                                            .mx = q->mx + left,
                                            .my = q->my + top,
                                            .dx = x1,
                                            .dy = y1,
                                            .width = x2 - x1,
                                            .height = y2 - y1};
        const int from[2] = {x1, y1}, to[2] = {x2, y2}, d0[2] = {q->dx, q->dy},
                  size[2] = {q->width, q->height};
        for (unsigned t = 0; t < 2; t++)
            for (unsigned axis = 0; axis < 2; axis++) {
                const float t0 = q->tc[t][0][axis], t1 = q->tc[t][1][axis];
                p->tc[t][0][axis] = texel_at(t0, t1, d0[axis], size[axis], from[axis]);
                p->tc[t][1][axis] = texel_at(t0, t1, d0[axis], size[axis], to[axis]);
            }
        *touched =
            (struct poulsback_render_box){lesser(touched->x1, x1), lesser(touched->y1, y1),
                                          greater(touched->x2, x2), greater(touched->y2, y2)};
    }
    return n;
}

/* [FROM, TO) of a span of LIMIT pixels rounded out to whole groups of STEP. */
static void whole_groups(int step, int limit, int *from, int *to)
{
    *from -= *from % step;
    *to = lesser(limit, (*to + step - 1) / step * step);
}

struct poulsback_render_band poulsback_render_band_of(const struct poulsback_render_rect *rect,
                                                      uint32_t count, int width, int height, int oy)
{
    int top = height, bottom = 0;
    for (uint32_t i = 0; i < count; i++) {
        top = lesser(top, greater(rect[i].dy - oy, 0));
        bottom = greater(bottom, lesser(rect[i].dy - oy + rect[i].height, height));
    }
    if (top >= bottom)
        top = 0, bottom = height;
    whole_groups(POULSBACK_RENDER_BAND_ROWS, height, &top, &bottom);
    return (struct poulsback_render_band){0, top, (uint32_t)width, (uint32_t)(bottom - top)};
}

void poulsback_render_band_columns(const struct poulsback_render_rect *rect, uint32_t count,
                                   struct poulsback_render_band *band)
{
    const int width = (int)band->width;
    int left = width, right = 0;
    for (uint32_t i = 0; i < count; i++) {
        left = lesser(left, greater(rect[i].dx, 0));
        right = greater(right, lesser(rect[i].dx + rect[i].width, width));
    }
    if (left >= right)
        return;
    whole_groups(POULSBACK_RENDER_BAND_COLUMNS, width, &left, &right);
    band->x = left;
    band->width = (uint32_t)(right - left);
}

void poulsback_render_vertices(const struct poulsback_render_rect *rect,
                               const struct poulsback_render_band *band, int ox, int oy,
                               const float size[2][2], float out[6][8])
{
    static const unsigned corner[6][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
    for (unsigned v = 0; v < 6; v++) {
        const int x = (int)corner[v][0] * rect->width, y = (int)corner[v][1] * rect->height;
        out[v][0] = 2.0f * (float)(rect->dx - ox - band->x + x) / (float)band->width - 1.0f;
        out[v][1] = 1.0f - 2.0f * (float)(rect->dy - oy - band->y + y) / (float)band->height;
        out[v][2] = 0;
        out[v][3] = 1;
        for (unsigned t = 0; t < 2; t++)
            for (unsigned axis = 0; axis < 2; axis++)
                out[v][4 + 2 * t + axis] =
                    size[t][axis] > 0 ? rect->tc[t][corner[v][axis]][axis] / size[t][axis] : 0;
    }
}

void poulsback_render_staged(const struct poulsback_render_stage_ops *ops, void *user,
                             const struct poulsback_render_rect *rect, uint32_t count,
                             struct poulsback_render_rect *parts, int width, int height,
                             struct poulsback_render_staged *counts)
{
    struct poulsback_render_box extent, tile, touched;
    if (!poulsback_render_extent(rect, count, width, height, &extent))
        return;
    for (uint32_t i = 0;
         !ops->held(user) && poulsback_render_tile(&extent, POULSBACK_RENDER_STAGE_MAX, i, &tile);
         i++) {
        const uint32_t n = poulsback_render_clip(rect, count, &tile, parts, &touched);
        uint32_t drawn = 0;
        if (!n)
            continue;
        if (ops->stage(user, touched.x2 - touched.x1, touched.y2 - touched.y1) &&
            ops->copy(user, false, &touched)) {
            drawn = ops->draw(user, parts, n, touched.x1, touched.y1);
            counts->tiles++;
            counts->quads += drawn;
            /* Pixels that do not reach the target are drawn again by fb. */
            if (drawn && !ops->held(user) && !ops->copy(user, true, &touched))
                drawn = 0;
        }
        if (drawn < n && !ops->held(user)) {
            ops->fallback(user, parts, drawn, n - drawn);
            counts->fb += n - drawn;
        }
    }
}
