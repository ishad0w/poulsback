// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The geometry of the textured Xv adaptor: a client's image in memory, the pixmaps it goes to, and
 * what each clip box reads of it. */
#ifndef POULSBACK_VIDEO_LAYOUT_H
#define POULSBACK_VIDEO_LAYOUT_H

#include "sgx535_render.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* NV12 comes from the overlay adaptor only. */
enum poulsback_video_format {
    POULSBACK_VIDEO_YV12,
    POULSBACK_VIDEO_I420,
    POULSBACK_VIDEO_YUY2,
    POULSBACK_VIDEO_UYVY,
    POULSBACK_VIDEO_NV12
};

/* The advertised encoding's size, and the texture limit. */
#define POULSBACK_VIDEO_MAX_DIM 2048u
/* The largest target the 3D core draws into, each way (sgx535_background_stride_load_pitch). */
#define POULSBACK_VIDEO_TARGET_MAX 2048
#define POULSBACK_VIDEO_PLANES 3u

/* One pixmap per sampler. Chroma has half the size each way; NV12's interleaved chroma is an 8-bit
 * pixmap of the luma's width in bytes, sampled as half as many U8U8 texels; a packed frame is one
 * 32-bit pixmap with a texel per pixel pair. */
struct poulsback_video_planes {
    unsigned count, depth;
    unsigned width[POULSBACK_VIDEO_PLANES], height[POULSBACK_VIDEO_PLANES];
};

/* WIDTH and HEIGHT are the image's, rounded up to even and capped. pitch[m] and offset[m] are
 * bytes, for plane m in memory order; pixmap k takes plane from[k] (YV12 stores V second, I420 U).
 * SOURCE is the Render key's. */
struct poulsback_video_layout {
    unsigned width, height;
    int pitch[POULSBACK_VIDEO_PLANES], offset[POULSBACK_VIDEO_PLANES], size;
    unsigned from[POULSBACK_VIDEO_PLANES];
    struct poulsback_video_planes planes;
    uint8_t source;
};

void poulsback_video_layout(enum poulsback_video_format format, unsigned width, unsigned height,
                            struct poulsback_video_layout *out);

/* The source rectangle in the image, and the destination in the clip boxes' coordinates. */
struct poulsback_video_put {
    int src_x, src_y, src_w, src_h, drw_x, drw_y, drw_w, drw_h;
};

/* Whether both rectangles are non-empty and the source lies inside the layout's image. */
bool poulsback_video_put_valid(const struct poulsback_video_put *,
                               const struct poulsback_video_layout *);

/* A box in the target's pixels and the source position of its top-left and bottom-right corners,
 * tc[corner][axis], in the first sampler's texels. */
struct poulsback_video_quad {
    int x, y, width, height;
    float tc[2][2];
};

/* The quad of the box [x1, x2) x [y1, y2), in the destination's coordinates. A pixel's centre reads
 * source position src_x + (x - drw_x + 0.5) * src_w / drw_w (y likewise); a packed frame's x is
 * halved, a texel being two pixels. The target pixmap starts at (ORIGIN_X, ORIGIN_Y) in the same
 * coordinates. */
void poulsback_video_quad_of(const struct poulsback_video_put *,
                             const struct poulsback_video_layout *, int origin_x, int origin_y,
                             int x1, int y1, int x2, int y2, struct poulsback_video_quad *out);

/* Copies the plane for sampler K from the client's DATA to a pixmap's memory at DST. */
void poulsback_video_copy_plane(const struct poulsback_video_layout *, unsigned k,
                                const unsigned char *data, unsigned char *dst, size_t dst_pitch);

#endif
