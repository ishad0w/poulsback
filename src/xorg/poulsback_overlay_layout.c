// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_overlay_layout.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define FOURCC(a, b, c, d)                                                                         \
    ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

void poulsback_overlay_client(enum poulsback_overlay_image image, unsigned width, unsigned height,
                              struct poulsback_overlay_client *out)
{
    struct poulsback_video_layout layout;
    poulsback_video_layout((enum poulsback_video_format)image, width, height, &layout);
    *out = (struct poulsback_overlay_client){.width = layout.width,
                                             .height = layout.height,
                                             .planes = layout.planes.count,
                                             .size = layout.size};
    memcpy(out->pitch, layout.pitch, sizeof(out->pitch));
    memcpy(out->offset, layout.offset, sizeof(out->offset));
}

int poulsback_overlay_answer(enum poulsback_overlay_image image, unsigned short *width,
                             unsigned short *height, int *pitches, int *offsets)
{
    struct poulsback_overlay_client c;
    poulsback_overlay_client(image, *width, *height, &c);
    *width = (unsigned short)c.width;
    *height = (unsigned short)c.height;
    if (pitches)
        memcpy(pitches, c.pitch, c.planes * sizeof(*pitches));
    if (offsets)
        memcpy(offsets, c.offset, c.planes * sizeof(*offsets));
    return c.size;
}

static unsigned plane_row(enum poulsback_overlay_image image, unsigned k, unsigned width)
{
    if (image == POULSBACK_OVERLAY_YUY2 || image == POULSBACK_OVERLAY_UYVY)
        return 2 * width;
    if (image == POULSBACK_OVERLAY_NV12)
        return width;
    return k ? width / 2 : width;
}

static uint32_t align64(uint32_t n)
{
    return (n + 63u) & ~63u;
}

void poulsback_overlay_frame(enum poulsback_overlay_image image, unsigned width, unsigned height,
                             struct poulsback_overlay_frame *out)
{
    static const uint32_t fourcc[] = {
        [POULSBACK_OVERLAY_YV12] = FOURCC('Y', 'V', '1', '2'),
        [POULSBACK_OVERLAY_I420] = FOURCC('Y', 'U', '1', '2'),
        [POULSBACK_OVERLAY_YUY2] = FOURCC('Y', 'U', 'Y', 'V'),
        [POULSBACK_OVERLAY_UYVY] = FOURCC('U', 'Y', 'V', 'Y'),
        [POULSBACK_OVERLAY_NV12] = FOURCC('N', 'V', '1', '2'),
    };
    static const unsigned planes[] = {3, 3, 1, 1, 2};
    uint32_t at = 0;
    *out = (struct poulsback_overlay_frame){
        .fourcc = fourcc[image], .width = width, .height = height, .planes = planes[image]};
    for (unsigned k = 0; k < out->planes; k++) {
        const unsigned rows = k ? height / 2 : height;
        out->pitch[k] = align64(plane_row(image, k, width));
        out->offset[k] = at;
        at = align64(at + out->pitch[k] * rows);
    }
    out->size = ((size_t)at + 4095u) & ~(size_t)4095u;
}

/* Copies into the frame when TO_FRAME, else out of it. */
static void copy_planes(const struct poulsback_overlay_client *client,
                        const struct poulsback_overlay_frame *frame, unsigned char *client_bytes,
                        unsigned char *frame_bytes, bool to_frame)
{
    const enum poulsback_overlay_image image = frame->planes == 2   ? POULSBACK_OVERLAY_NV12
                                               : frame->planes == 3 ? POULSBACK_OVERLAY_I420
                                                                    : POULSBACK_OVERLAY_YUY2;
    for (unsigned k = 0; k < frame->planes; k++) {
        const unsigned rows = k ? frame->height / 2 : frame->height;
        const size_t row = plane_row(image, k, frame->width);
        for (unsigned y = 0; y < rows; y++) {
            unsigned char *f = frame_bytes + frame->offset[k] + (size_t)y * frame->pitch[k];
            unsigned char *c =
                client_bytes + client->offset[k] + (size_t)y * (size_t)client->pitch[k];
            memcpy(to_frame ? f : c, to_frame ? c : f, row);
        }
    }
}

void poulsback_overlay_copy(const struct poulsback_overlay_client *client,
                            const struct poulsback_overlay_frame *frame, const unsigned char *data,
                            unsigned char *dst)
{
    copy_planes(client, frame, (unsigned char *)(uintptr_t)data, dst, true);
}

void poulsback_overlay_uncopy(const struct poulsback_overlay_client *client,
                              const struct poulsback_overlay_frame *frame, const unsigned char *src,
                              unsigned char *data)
{
    copy_planes(client, frame, data, (unsigned char *)(uintptr_t)src, false);
}

/* 16.16 of N * NUM / DEN, rounded down; every product fits 64 bits. */
static uint32_t scaled(int64_t n, int64_t num, int64_t den)
{
    return (uint32_t)((n * num << 16) / den);
}

static int64_t even_up(int64_t n)
{
    return (n + 1) & ~(int64_t)1;
}
static int64_t even_down(int64_t n)
{
    return n & ~(int64_t)1;
}

enum poulsback_overlay_fallback poulsback_overlay_place(const struct poulsback_video_put *put,
                                                        unsigned image_w, unsigned image_h,
                                                        const struct poulsback_overlay_crtc *crtcs,
                                                        unsigned n, int pin, uint32_t downscale,
                                                        struct poulsback_overlay_place *out)
{
    const int64_t dx1 = put->drw_x, dy1 = put->drw_y, dx2 = dx1 + put->drw_w,
                  dy2 = dy1 + put->drw_h;
    unsigned reached = 0, chosen = 0;
    (void)image_w;
    (void)image_h;
    if ((unsigned)put->src_w > POULSBACK_OVERLAY_MAX_WIDTH ||
        (unsigned)put->src_h > POULSBACK_OVERLAY_MAX_HEIGHT)
        return POULSBACK_OVERLAY_TOO_LARGE;
    for (unsigned i = 0; i < n; i++) {
        const struct poulsback_overlay_crtc *c = &crtcs[i];
        const bool meets = dx1 < (int64_t)c->x + c->width && dx2 > c->x &&
                           dy1 < (int64_t)c->y + c->height && dy2 > c->y;
        if (pin >= 0 ? (unsigned)pin == i && meets : meets) {
            reached++;
            chosen = i;
        }
    }
    if (!reached)
        return POULSBACK_OVERLAY_OFFSCREEN;
    if (reached > 1)
        return POULSBACK_OVERLAY_STRADDLE;
    const struct poulsback_overlay_crtc *c = &crtcs[chosen];
    if (!c->usable)
        return POULSBACK_OVERLAY_UNUSABLE;
    /* The kernel takes edges that are even on the CRTC (HW-OVL-003). They are rounded inward, so
     * that the plane stays inside the window, and the source is cut in proportion. */
    const int64_t x1 = c->x + even_up((dx1 > c->x ? dx1 : c->x) - c->x),
                  y1 = c->y + even_up((dy1 > c->y ? dy1 : c->y) - c->y);
    const int64_t x2 =
        c->x + even_down((dx2 < (int64_t)c->x + c->width ? dx2 : (int64_t)c->x + c->width) - c->x);
    const int64_t y2 =
        c->y +
        even_down((dy2 < (int64_t)c->y + c->height ? dy2 : (int64_t)c->y + c->height) - c->y);
    if (x2 <= x1 || y2 <= y1)
        return POULSBACK_OVERLAY_SCALE;
    *out = (struct poulsback_overlay_place){
        .crtc = chosen,
        .dst_x = (int)(x1 - c->x),
        .dst_y = (int)(y1 - c->y),
        .dst_w = (int)(x2 - x1),
        .dst_h = (int)(y2 - y1),
        .src_x = ((uint32_t)put->src_x << 16) + scaled(x1 - dx1, put->src_w, put->drw_w),
        .src_y = ((uint32_t)put->src_y << 16) + scaled(y1 - dy1, put->src_h, put->drw_h),
        .src_w = scaled(x2 - x1, put->src_w, put->drw_w),
        .src_h = scaled(y2 - y1, put->src_h, put->drw_h),
    };
    /* The plane's minimum is 4 x 4 pixels of source and 2 x 2 of destination (HW-OVL-003). The
     * kernel rounds the scale up, so any excess is too much. */
    if ((out->src_w >> 16) < 4 || (out->src_h >> 16) < 4 || out->dst_w < 2 || out->dst_h < 2 ||
        out->src_w > (uint64_t)downscale * (unsigned)out->dst_w ||
        out->src_h > (uint64_t)downscale * (unsigned)out->dst_h)
        return POULSBACK_OVERLAY_SCALE;
    return POULSBACK_OVERLAY_PLACED;
}

int poulsback_overlay_pbs1_answer(unsigned short *width, unsigned short *height, int *pitches,
                                  int *offsets)
{
    *width = (unsigned short)((*width < POULSBACK_PBS1_MAX_WIDTH ? *width + 1u
                                                                 : POULSBACK_PBS1_MAX_WIDTH) &
                              ~1u);
    *height = (unsigned short)((*height < POULSBACK_PBS1_MAX_HEIGHT ? *height + 1u
                                                                    : POULSBACK_PBS1_MAX_HEIGHT) &
                               ~1u);
    if (pitches)
        pitches[0] = (int)POULSBACK_PBS1_SIZE;
    if (offsets)
        offsets[0] = 0;
    return (int)POULSBACK_PBS1_SIZE;
}

bool poulsback_overlay_pbs1_parse(const unsigned char *data, struct poulsback_pbs1 *out)
{
    memcpy(out, data, sizeof(*out));
    return out->magic == POULSBACK_PBS1_FOURCC && !(out->flags & ~POULSBACK_PBS1_FLAGS) &&
           !out->reserved[0] && !out->reserved[1] && !out->reserved[2];
}

void poulsback_overlay_pbs1_frame(const struct poulsback_pbs1 *surface, unsigned width,
                                  unsigned height, struct poulsback_overlay_frame *out)
{
    *out = (struct poulsback_overlay_frame){.fourcc = FOURCC('N', 'V', '1', '2'),
                                            .width = width,
                                            .height = height,
                                            .planes = 2,
                                            .pitch = {surface->pitch, surface->pitch},
                                            .offset = {0, surface->chroma_offset},
                                            .size = (size_t)surface->chroma_offset +
                                                    (size_t)surface->pitch * (height / 2)};
}

bool poulsback_overlay_pbs1_fits(const struct poulsback_overlay_frame *frame, uint64_t bo_size)
{
    const uint64_t luma = (uint64_t)frame->pitch[0] * frame->height;
    return frame->width && frame->height && !(frame->width % 2) && !(frame->height % 2) &&
           align64(frame->pitch[0]) == frame->pitch[0] && frame->pitch[0] >= frame->width &&
           align64(frame->offset[1]) == frame->offset[1] && frame->offset[1] >= luma &&
           frame->offset[1] + luma / 2 <= bo_size;
}

int poulsback_overlay_pbs1_refusal(enum poulsback_overlay_fallback why)
{
    return why == POULSBACK_OVERLAY_TOO_LARGE ? POULSBACK_PBS1_NEVER : POULSBACK_PBS1_NOT_NOW;
}
