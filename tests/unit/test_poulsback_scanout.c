// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A window image's scanout role and pages as poulsback_resource.c decides them
 * (poulsback_ws_scanout_role, poulsback_ws_window_placement): an XRGB or ARGB 32-bit image of the
 * display's size, stride and format (alpha ignored), bound for scanout or shared, is a mode
 * candidate; bound for scanout on the master's fd, so is one of a listed mode's size; other
 * sizes, strides, formats and binds are not. On an empty lease an image bound for scanout is a
 * candidate at any size. On the master's fd one of the cursor plane's size is the pointer's. The
 * display is asked only for a candidate. The winsys queries are CPU stand-ins; the layout
 * comparison is the winsys' own (poulsback_scanout.h). */
#include "poulsback_image.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define XRGB POULSBACK_IMAGE_FORMAT_XRGB8888
#define ARGB POULSBACK_IMAGE_FORMAT_ARGB8888

struct poulsback_ws {
    struct poulsback_ws_layout display;   /* DISPLAY_INFO; width 0: no mode */
    uint32_t cursor_width, cursor_height; /* 0 x 0: not an empty lease */
    bool listed;                          /* a connected connector lists the layout's size */
    bool master_cursor;                   /* the master's file, and the cursor plane is 64 x 64 */
    unsigned asks;                        /* display queries made */
};

void poulsback_ws_lease_cursor_size(const struct poulsback_ws *ws, uint32_t *width,
                                    uint32_t *height)
{
    *width = ws->cursor_width;
    *height = ws->cursor_height;
}

bool poulsback_ws_scanout_matches(const struct poulsback_ws *ws,
                                  const struct poulsback_ws_layout *layout)
{
    ((struct poulsback_ws *)ws)->asks++;
    return poulsback_scanout_layout_matches(layout->width, layout->height, layout->stride,
                                            layout->format, ws->display.width, ws->display.height,
                                            ws->display.stride, ws->display.format);
}

bool poulsback_ws_scanout_size_listed(const struct poulsback_ws *ws,
                                      const struct poulsback_ws_layout *layout)
{
    ((struct poulsback_ws *)ws)->asks++;
    return ws->listed && layout->width && layout->height;
}

bool poulsback_ws_master_cursor_sized(const struct poulsback_ws *ws,
                                      const struct poulsback_ws_layout *layout)
{
    ((struct poulsback_ws *)ws)->asks++;
    return ws->master_cursor && layout->width == 64 && layout->height == 64;
}

static struct poulsback_ws_scanout_role role(struct poulsback_ws *ws, uint32_t width,
                                             uint32_t height, uint32_t stride, uint32_t format,
                                             bool scanout, bool shared, bool bgr32)
{
    const struct poulsback_ws_layout layout = {
        .width = width, .height = height, .stride = stride, .format = format};
    ws->asks = 0;
    return poulsback_ws_scanout_role(ws, &layout, scanout, shared, bgr32);
}

int main(void)
{
    static const struct poulsback_ws_layout display = {
        .width = 1280, .height = 800, .stride = 5120, .format = XRGB};
    struct poulsback_ws ws = {.display = display};
    struct poulsback_ws_scanout_role r;

    /* The display's layout, alpha ignored either side, bound for scanout or shared. */
    CHECK(role(&ws, 1280, 800, 5120, XRGB, true, false, true).mode);
    CHECK(role(&ws, 1280, 800, 5120, ARGB, true, false, true).mode);
    CHECK(role(&ws, 1280, 800, 5120, ARGB, false, true, true).mode);
    ws.display.format = ARGB;
    CHECK(role(&ws, 1280, 800, 5120, XRGB, true, false, true).mode);
    ws.display.format = XRGB;
    /* Not bound for scanout or shared, not BGRX/BGRA: no candidate, the display is not asked. */
    r = role(&ws, 1280, 800, 5120, XRGB, false, false, true);
    CHECK(!r.mode && !r.lease && !ws.asks);
    r = role(&ws, 1280, 800, 5120, XRGB, true, true, false);
    CHECK(!r.mode && !r.lease && !ws.asks);
    /* Other sizes, strides and formats, or no mode at all. */
    CHECK(!role(&ws, 1024, 768, 4096, XRGB, true, false, true).mode);
    CHECK(!role(&ws, 1280, 800, 5248, XRGB, true, false, true).mode);
    CHECK(!role(&ws, 1280, 800, 5120, 0x36314752U /* RG16 */, true, false, true).mode);
    ws.display = (struct poulsback_ws_layout){0};
    CHECK(!role(&ws, 1280, 800, 5120, XRGB, false, true, true).mode);
    /* A listed mode no CRTC shows yet counts only when bound for scanout. */
    ws.listed = true;
    CHECK(role(&ws, 1024, 768, 4096, XRGB, true, false, true).mode);
    r = role(&ws, 1024, 768, 4096, XRGB, false, true, true);
    CHECK(!r.mode && ws.asks == 1);
    /* The display's layout needs no mode list. */
    ws.display = display;
    r = role(&ws, 1280, 800, 5120, XRGB, true, false, true);
    CHECK(r.mode && ws.asks == 1);

    /* On an empty lease (cursor plane 64 x 64): bound for scanout and BGRX/BGRA at any size,
     * never through the mode list; a cursor is one of the cursor's size. */
    ws.cursor_width = ws.cursor_height = 64;
    r = role(&ws, 1024, 768, 4096, XRGB, true, false, true);
    CHECK(r.lease && !r.mode && !r.cursor && ws.asks == 1);
    r = role(&ws, 64, 64, 256, ARGB, true, false, true);
    CHECK(r.lease && r.cursor);
    CHECK(!role(&ws, 64, 64, 256, ARGB, false, true, true).lease);  /* SHARED alone */
    CHECK(!role(&ws, 64, 64, 256, ARGB, true, false, false).lease); /* not BGRX/BGRA */
    ws.cursor_width = ws.cursor_height = 0;
    CHECK(!role(&ws, 64, 64, 256, ARGB, true, false, true).lease); /* not a lease */

    /* On the master's file an image of the cursor plane's size is the pointer's, unless a mode or a
     * lease already claims it. */
    ws.listed = false;
    ws.master_cursor = true;
    r = role(&ws, 64, 64, 256, ARGB, true, false, true);
    CHECK(r.master_cursor && !r.mode && !r.lease && !r.cursor);
    CHECK(!role(&ws, 128, 64, 512, ARGB, true, false, true).master_cursor);
    r = role(&ws, 64, 64, 256, ARGB, false, true, true); /* SHARED alone */
    CHECK(!r.master_cursor && ws.asks == 1);
    r = role(&ws, 64, 64, 256, ARGB, true, false, false); /* not BGRX/BGRA */
    CHECK(!r.master_cursor && !ws.asks);
    ws.listed = true;
    r = role(&ws, 64, 64, 256, ARGB, true, false, true);
    CHECK(r.mode && !r.master_cursor);
    ws.listed = false;
    ws.cursor_width = ws.cursor_height = 64;
    r = role(&ws, 64, 64, 256, ARGB, true, false, true);
    CHECK(r.cursor && !r.master_cursor);

    /* Pages: a flippable image SCANOUT; a Wayland window's BGRX/BGRA image WC; else WB. */
    CHECK(poulsback_ws_window_placement(true, false, true) == POULSBACK_WS_PLACEMENT_SCANOUT);
    CHECK(poulsback_ws_window_placement(false, true, true) == POULSBACK_WS_PLACEMENT_WC);
    CHECK(poulsback_ws_window_placement(false, true, false) == POULSBACK_WS_PLACEMENT_WB);
    CHECK(poulsback_ws_window_placement(false, false, true) == POULSBACK_WS_PLACEMENT_WB);
    puts("scanout OK");
    return 0;
}
