// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* When a GLX swap tells the driver that its window covers the whole screen
 * (patches/whole-screen-swap.patch): the X11 loader of the locked Mesa over a server modelled here,
 * from the events of the Present extension to the flags of st's flush.
 *
 * usage: poulsback-swap-mark */
#include "gallium/frontends/dri/loader_dri3_helper.c"
#include "gallium/frontends/dri/dri_drawable.c"
#include "hud/hud_context.h"
#include "main/glthread.h"
#include "state_tracker/st_context.h"
#include <stdio.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* The server: the root window's size, where our window lies on it, and what it was asked. */
enum { ROOT = 7, WINDOW = 9, WIDTH = 1366, HEIGHT = 768 };
static struct {
    uint16_t width, height;
    int16_t x, y;
    bool answers;
    unsigned asked;
} server;
xcb_get_geometry_cookie_t xcb_get_geometry(xcb_connection_t *c, xcb_drawable_t drawable)
{
    CHECK(!c && drawable == ROOT);
    server.asked++;
    return (xcb_get_geometry_cookie_t){1};
}
xcb_get_geometry_reply_t *xcb_get_geometry_reply(xcb_connection_t *c,
                                                 xcb_get_geometry_cookie_t cookie,
                                                 xcb_generic_error_t **e)
{
    CHECK(!c && cookie.sequence == 1 && !e);
    if (!server.answers)
        return NULL;
    xcb_get_geometry_reply_t *r = calloc(1, sizeof(*r));
    CHECK(r);
    r->width = server.width, r->height = server.height;
    return r;
}
xcb_translate_coordinates_cookie_t xcb_translate_coordinates(xcb_connection_t *c, xcb_window_t from,
                                                             xcb_window_t to, int16_t x, int16_t y)
{
    CHECK(!c && from == WINDOW && to == ROOT && !x && !y);
    return (xcb_translate_coordinates_cookie_t){2};
}
xcb_translate_coordinates_reply_t *
xcb_translate_coordinates_reply(xcb_connection_t *c, xcb_translate_coordinates_cookie_t cookie,
                                xcb_generic_error_t **e)
{
    CHECK(!c && cookie.sequence == 2 && !e);
    if (!server.answers)
        return NULL;
    xcb_translate_coordinates_reply_t *r = calloc(1, sizeof(*r));
    CHECK(r);
    r->dst_x = server.x, r->dst_y = server.y;
    return r;
}

/* Mesa's part behind the DRI frontend: what st is asked to flush. */
static unsigned st_flags, invalidated;
void st_context_flush(struct st_context *st, unsigned flags, struct pipe_fence_handle **fence,
                      void (*before)(void *), void *args)
{
    CHECK(st);
    (void)fence, (void)before, (void)args;
    st_flags = flags;
}
void st_context_invalidate_state(struct st_context *st, unsigned flags)
{
    (void)st, (void)flags;
}
void _mesa_glthread_finish(struct gl_context *ctx)
{
    (void)ctx;
}
void hud_run(struct hud_context *hud, struct cso_context *cso, struct pipe_resource *r)
{
    (void)hud, (void)cso, (void)r;
}
void dri_invalidate_drawable(struct dri_drawable *drawable)
{
    (void)drawable;
    invalidated++;
}

static struct dri_context dri;
static void set_size(struct loader_dri3_drawable *draw, int width, int height)
{
    (void)draw, (void)width, (void)height;
}
static struct dri_context *get_context(struct loader_dri3_drawable *draw)
{
    (void)draw;
    return &dri;
}
static const struct loader_dri3_vtable vtable = {.set_drawable_size = set_size,
                                                 .get_dri_context = get_context};
static void completed(struct loader_dri3_drawable *draw, uint8_t mode, uint8_t kind)
{
    void *event = calloc(1, sizeof(xcb_present_complete_notify_event_t));
    xcb_present_complete_notify_event_t *e = event;
    CHECK(e);
    e->event_type = XCB_PRESENT_EVENT_COMPLETE_NOTIFY;
    e->kind = kind, e->mode = mode;
    CHECK(dri3_handle_present_event(draw, event));
}
static void shown(struct loader_dri3_drawable *draw, uint8_t mode)
{
    completed(draw, mode, XCB_PRESENT_COMPLETE_KIND_PIXMAP);
}
static void configured(struct loader_dri3_drawable *draw, uint16_t width, uint16_t height)
{
    void *event = calloc(1, sizeof(xcb_present_configure_notify_event_t));
    xcb_present_configure_notify_event_t *e = event;
    CHECK(e);
    e->event_type = XCB_PRESENT_EVENT_CONFIGURE_NOTIFY;
    e->width = width, e->height = height;
    CHECK(dri3_handle_present_event(draw, event));
}
/* Whether a flush for REASON says "whole screen"; its other flags are what they always were. */
static bool marked(struct loader_dri3_drawable *draw, enum __DRI2throttleReason reason)
{
    const bool swap = reason == __DRI2_THROTTLE_SWAPBUFFER;
    st_flags = ~0u;
    loader_dri3_flush(draw, __DRI2_FLUSH_DRAWABLE | __DRI2_FLUSH_CONTEXT, reason);
    CHECK((st_flags & ~(unsigned)ST_FLUSH_POULSBACK_WHOLE_SCREEN) ==
          (ST_FLUSH_FRONT | (swap ? ST_FLUSH_END_OF_FRAME : 0u)));
    return st_flags & ST_FLUSH_POULSBACK_WHOLE_SCREEN;
}
static bool swap(struct loader_dri3_drawable *draw)
{
    return marked(draw, __DRI2_THROTTLE_SWAPBUFFER);
}

int main(void)
{
    static struct dri_screen screen;
    static struct st_context st;
    static struct dri_drawable drawable = {.screen = &screen};
    xcb_screen_t root = {.root = ROOT};
    struct loader_dri3_drawable draw = {.screen = &root,
                                        .dri_drawable = &drawable,
                                        .drawable = WINDOW,
                                        .type = LOADER_DRI3_DRAWABLE_WINDOW,
                                        .width = WIDTH,
                                        .height = HEIGHT,
                                        .vtable = &vtable};
    const uint8_t flip = XCB_PRESENT_COMPLETE_MODE_FLIP, copy = XCB_PRESENT_COMPLETE_MODE_COPY,
                  skip = XCB_PRESENT_COMPLETE_MODE_SKIP,
                  poor = XCB_PRESENT_COMPLETE_MODE_SUBOPTIMAL_COPY;
    dri = (struct dri_context){.st = &st, .screen = &screen, .draw = &drawable};
    screen.throttle = true;
    mtx_init(&draw.mtx, mtx_plain);
    server.width = WIDTH, server.height = HEIGHT, server.answers = true;

    /* before the server's first answer, and while it copies, nothing is asked or said */
    CHECK(!swap(&draw));
    shown(&draw, copy);
    CHECK(!swap(&draw) && !server.asked);
    /* flips: asked once, and said at every swap, at no other flush */
    for (unsigned i = 0; i < 100; i++) {
        shown(&draw, flip);
        CHECK(swap(&draw) && server.asked == 1);
    }
    CHECK(!marked(&draw, __DRI2_THROTTLE_COPYSUBBUFFER));
    CHECK(!marked(&draw, __DRI2_THROTTLE_FLUSHFRONT));
    /* a skipped frame tells nothing, nor does the answer to a wait */
    shown(&draw, skip);
    completed(&draw, copy, XCB_PRESENT_COMPLETE_KIND_NOTIFY_MSC);
    CHECK(swap(&draw));
    /* a copy ends it at once, whatever is skipped after it; the next flip asks anew */
    for (unsigned i = 0; i < 2; i++) {
        shown(&draw, i ? poor : copy);
        CHECK(!swap(&draw));
        shown(&draw, skip);
        CHECK(!swap(&draw) && server.asked == 1 + i);
        shown(&draw, flip);
        CHECK(swap(&draw) && server.asked == 2 + i);
    }
    /* a move or a new size ends it at once; under Xwayland the flips go on */
    server.x = 100;
    configured(&draw, WIDTH, HEIGHT);
    CHECK(!swap(&draw));
    shown(&draw, flip);
    CHECK(!swap(&draw) && server.asked == 4);
    server.x = 0, server.y = -20;
    configured(&draw, WIDTH, HEIGHT);
    shown(&draw, flip);
    CHECK(!swap(&draw));
    server.y = 0;
    configured(&draw, 640, 480);
    CHECK(!swap(&draw));
    shown(&draw, flip);
    CHECK(!swap(&draw));
    configured(&draw, WIDTH, 700);
    shown(&draw, flip);
    CHECK(!swap(&draw));
    configured(&draw, WIDTH, HEIGHT);
    CHECK(!swap(&draw));
    shown(&draw, flip);
    CHECK(swap(&draw) && invalidated == 5);
    /* a server that does not answer */
    server.answers = false;
    shown(&draw, copy);
    shown(&draw, flip);
    CHECK(!swap(&draw));
    server.answers = true;
    shown(&draw, copy);
    shown(&draw, flip);
    CHECK(swap(&draw));
    /* a swap of a window that the current context does not draw into */
    dri.draw = NULL;
    CHECK(!swap(&draw));
    dri.draw = &drawable;
    CHECK(swap(&draw));
    /* pbuffers and pixmaps are no windows */
    draw.type = LOADER_DRI3_DRAWABLE_PBUFFER;
    CHECK(!swap(&draw));
    draw.type = LOADER_DRI3_DRAWABLE_PIXMAP;
    CHECK(!swap(&draw));
    puts("poulsback-swap-mark: ok");
    return 0;
}
