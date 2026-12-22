// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "va_bob.h"

#include <string.h>

static bool surface_valid(const struct pb_va_bob_surface *s)
{
    return s->stride && !(s->stride & 3u) && s->stride <= PB_VA_BOB_MAX_STRIDE && s->width &&
           s->height && s->width <= s->stride &&
           (uint64_t)s->stride * s->height <= s->chroma_offset;
}

bool pb_va_bob_job_valid(const struct pb_va_bob_job *job)
{
    return job && surface_valid(&job->src) && surface_valid(&job->out) && job->field <= 1u &&
           !(job->x & 3u) && !(job->y & 3u) && job->width >= PB_VA_BOB_MIN_WIDTH &&
           job->height >= PB_VA_BOB_MIN_HEIGHT && job->x <= job->src.width &&
           job->width <= job->src.width - job->x && job->y <= job->src.height &&
           job->height <= job->src.height - job->y && job->width <= job->out.width &&
           job->height <= job->out.height &&
           /* The targets store pixel pairs, so other widths write past the region: only the
            * output's row padding may take that. */
           (!(job->width & 3u) || job->width == job->out.width);
}

/* The taps follow the field: a row of the field's own parity samples its field row a quarter texel
 * on either side of the centre, a row between two field rows samples both. */
static struct pb_va_bob_quad band(uint32_t y0, uint32_t y1, uint32_t field, uint32_t rows)
{
    struct pb_va_bob_quad q = {.y0 = (float)y0, .y1 = (float)y1};
    const uint32_t y[2] = {y0, y1};
    for (unsigned e = 0; e < 2; e++) {
        const double t = ((double)y[e] + 0.5 - field) / (2.0 * rows);
        q.t0[e] = (float)(t - 0.25 / rows);
        q.t1[e] = (float)(t + 0.25 / rows);
    }
    return q;
}

/* Both taps at the centre of field row ROW: the clamp at the field's edges. */
static struct pb_va_bob_quad edge(uint32_t y0, uint32_t y1, uint32_t row, uint32_t rows)
{
    const float t = (float)(((double)row + 0.5) / rows);
    return (struct pb_va_bob_quad){.y0 = (float)y0, .y1 = (float)y1, .t0 = {t, t}, .t1 = {t, t}};
}

bool pb_va_bob_plane(const struct pb_va_bob_job *job, bool chroma, struct pb_va_bob_plane *out)
{
    if (!pb_va_bob_job_valid(job) || !out)
        return false;
    const uint32_t step = job->copy ? 1u : 2u, p = job->copy ? 0u : job->field;
    const uint32_t rows = chroma ? (job->height + 1u) / 2u : job->height;
    const uint32_t first = (chroma ? job->y / 2u : job->y) + p;
    const uint32_t field_rows = (rows - p + step - 1u) / step;
    memset(out, 0, sizeof(*out));
    out->view_offset = (chroma ? job->src.chroma_offset : 0u) + first * job->src.stride + job->x;
    out->view_width = chroma ? (job->width + 1u) / 2u : job->width;
    out->view_height = field_rows;
    out->view_pitch = step * job->src.stride;
    out->target_offset = chroma ? job->out.chroma_offset : 0u;
    out->target_width = out->view_width;
    out->target_height = rows;
    out->target_stride = job->out.stride;
    if (job->copy) {
        out->quad[out->quad_count++] =
            (struct pb_va_bob_quad){.y1 = (float)rows, .t0 = {0, 1}, .t1 = {0, 1}};
        return true;
    }
    /* The bottom field's first output row has no field row above it. */
    if (p)
        out->quad[out->quad_count++] = edge(0, 1, 0, field_rows);
    /* Every tap of rows p .. p + 2 (field_rows - 1) - 1 lies inside the view. */
    if (field_rows >= 2u)
        out->quad[out->quad_count++] = band(p, p + 2u * field_rows - 2u, p, field_rows);
    out->quad[out->quad_count++] =
        edge(p + 2u * field_rows - 2u, rows, field_rows - 1u, field_rows);
    return true;
}

void pb_va_bob_vertices(const struct pb_va_bob_plane *plane, uint32_t quad, float out[6][8])
{
    /* The corners are numbered x + 2 y. */
    static const uint8_t order[6] = {0, 1, 3, 0, 3, 2};
    const struct pb_va_bob_quad *q = &plane->quad[quad];
    const float edge_y[2] = {q->y0, q->y1};
    for (unsigned v = 0; v < 6; v++) {
        const unsigned right = order[v] & 1u, bottom = order[v] >> 1;
        const float s = right ? 1.0f : 0.0f;
        const float vertex[8] = {right ? 1.0f : -1.0f,
                                 (float)(1.0 - 2.0 * edge_y[bottom] / plane->target_height),
                                 0.0f,
                                 1.0f,
                                 s,
                                 q->t0[bottom],
                                 s,
                                 q->t1[bottom]};
        memcpy(out[v], vertex, sizeof(vertex));
    }
}
