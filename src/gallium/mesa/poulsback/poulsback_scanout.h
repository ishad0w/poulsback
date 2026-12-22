// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SCANOUT_H
#define POULSBACK_SCANOUT_H
#include <stdbool.h>
#include <stdint.h>

#define POULSBACK_IMAGE_FORMAT_XRGB8888 0x34325258U
#define POULSBACK_IMAGE_FORMAT_ARGB8888 0x34325241U

/* The display ignores the alpha byte and the KMS framebuffer is always added as XRGB8888, so an
 * alpha config's back buffers flip too. */
static inline bool poulsback_scanout_format_same(uint32_t layout_format, uint32_t display_format)
{
    uint32_t a = layout_format == POULSBACK_IMAGE_FORMAT_ARGB8888 ? POULSBACK_IMAGE_FORMAT_XRGB8888
                                                                  : layout_format;
    uint32_t b = display_format == POULSBACK_IMAGE_FORMAT_ARGB8888 ? POULSBACK_IMAGE_FORMAT_XRGB8888
                                                                   : display_format;
    return a == b;
}

static inline bool poulsback_scanout_layout_matches(uint32_t layout_width, uint32_t layout_height,
                                                    uint32_t layout_stride, uint32_t layout_format,
                                                    uint32_t width, uint32_t height,
                                                    uint32_t stride, uint32_t format)
{
    return width && layout_width == width && layout_height == height && layout_stride == stride &&
           poulsback_scanout_format_same(layout_format, format);
}

/* On an empty lease (wlroots' allocator fd) only output primaries, cursors and multi-GPU blits are
 * bound for scanout, and their SCANOUT BOs never use the display reserve, so any size may be one.
 * Without a lease the cursor size is 0 x 0. */
static inline bool poulsback_scanout_lease_candidate(bool bind_scanout, bool bgr32,
                                                     uint32_t cursor_width, uint32_t cursor_height)
{
    return bind_scanout && bgr32 && cursor_width && cursor_height;
}
#endif
