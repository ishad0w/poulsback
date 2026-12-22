// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_video_layout.h"
#include <string.h>

/* Even, since chroma is subsampled by two each way. Xv clients are told the rounded size and send
 * data for it. */
static unsigned fit(unsigned n)
{
    const unsigned even = (n + 1) & ~1u;
    return even < POULSBACK_VIDEO_MAX_DIM ? even : POULSBACK_VIDEO_MAX_DIM;
}

void poulsback_video_layout(enum poulsback_video_format format, unsigned width, unsigned height,
                            struct poulsback_video_layout *out)
{
    const unsigned w = fit(width), h = fit(height);
    *out = (struct poulsback_video_layout){.width = w, .height = h};
    if (format == POULSBACK_VIDEO_YUY2 || format == POULSBACK_VIDEO_UYVY) {
        out->pitch[0] = (int)(2 * w);
        out->size = out->pitch[0] * (int)h;
        out->planes = (struct poulsback_video_planes){
            .count = 1, .depth = 32, .width = {w / 2}, .height = {h}};
        out->source =
            format == POULSBACK_VIDEO_YUY2 ? SGX535_RENDER_YUV_YUY2 : SGX535_RENDER_YUV_UYVY;
        return;
    }
    /* Rows are padded to four bytes. NV12's chroma rows hold a U, V pair per two pixels, so they
     * are as long as a luma row. */
    out->pitch[0] = (int)((w + 3) & ~3u);
    if (format == POULSBACK_VIDEO_NV12) {
        out->pitch[1] = out->pitch[0];
        out->offset[1] = out->pitch[0] * (int)h;
        out->size = out->offset[1] + out->pitch[1] * (int)(h / 2);
        out->from[1] = 1;
        out->planes = (struct poulsback_video_planes){
            .count = 2, .depth = 8, .width = {w, w}, .height = {h, h / 2}};
        out->source = SGX535_RENDER_YUV_NV12;
        return;
    }
    out->pitch[1] = out->pitch[2] = (int)((w / 2 + 3) & ~3u);
    out->offset[1] = out->pitch[0] * (int)h;
    out->offset[2] = out->offset[1] + out->pitch[1] * (int)(h / 2);
    out->size = out->offset[2] + out->pitch[2] * (int)(h / 2);
    out->from[1] = format == POULSBACK_VIDEO_YV12 ? 2 : 1;
    out->from[2] = format == POULSBACK_VIDEO_YV12 ? 1 : 2;
    out->planes = (struct poulsback_video_planes){
        .count = 3, .depth = 8, .width = {w, w / 2, w / 2}, .height = {h, h / 2, h / 2}};
    out->source = SGX535_RENDER_YUV_PLANAR;
}

bool poulsback_video_put_valid(const struct poulsback_video_put *put,
                               const struct poulsback_video_layout *layout)
{
    return put->src_w > 0 && put->src_h > 0 && put->drw_w > 0 && put->drw_h > 0 &&
           put->src_x >= 0 && put->src_y >= 0 &&
           (int64_t)put->src_x + put->src_w <= (int64_t)layout->width &&
           (int64_t)put->src_y + put->src_h <= (int64_t)layout->height;
}

/* Destination coordinate POS in the source, with one rounding. */
static double source_at(int src, int src_n, int drw, int drw_n, int pos)
{
    return src + (double)(pos - drw) * src_n / drw_n;
}

void poulsback_video_quad_of(const struct poulsback_video_put *put,
                             const struct poulsback_video_layout *layout, int origin_x,
                             int origin_y, int x1, int y1, int x2, int y2,
                             struct poulsback_video_quad *out)
{
    /* A packed frame's texel spans two pixels. */
    const double unit = layout->planes.count == 1 ? 0.5 : 1.0;
    float tc[2][2];
    const int xs[2] = {x1, x2}, ys[2] = {y1, y2};
    for (unsigned corner = 0; corner < 2; corner++) {
        tc[corner][0] =
            (float)(source_at(put->src_x, put->src_w, put->drw_x, put->drw_w, xs[corner]) * unit);
        tc[corner][1] =
            (float)source_at(put->src_y, put->src_h, put->drw_y, put->drw_h, ys[corner]);
    }
    *out = (struct poulsback_video_quad){.x = x1 - origin_x,
                                         .y = y1 - origin_y,
                                         .width = x2 - x1,
                                         .height = y2 - y1,
                                         .tc = {{tc[0][0], tc[0][1]}, {tc[1][0], tc[1][1]}}};
}

void poulsback_video_copy_plane(const struct poulsback_video_layout *layout, unsigned k,
                                const unsigned char *data, unsigned char *dst, size_t dst_pitch)
{
    const unsigned m = layout->from[k];
    const size_t row = (size_t)layout->planes.width[k] * layout->planes.depth / 8;
    for (unsigned y = 0; y < layout->planes.height[k]; y++)
        memcpy(dst + (size_t)y * dst_pitch,
               data + layout->offset[m] + (size_t)y * (size_t)layout->pitch[m], row);
}
