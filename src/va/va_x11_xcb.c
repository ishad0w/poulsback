// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The X transport of vaPutSurface (va_x11.c) on the xcb connection of the application's own
 * Display. xcb is thread-safe, so no Xlib display lock is taken. Every request is checked and
 * answered here: a destroyed window is a failure to the driver, never an X error in the
 * application's Xlib handler. Present events arrive on a special-event queue per window, apart from
 * the application's own event stream. */

#define _POSIX_C_SOURCE 200809L

#include "../../include/poulsback/poulsback_pbs1.h"
#include "poulsback_va.h"

#include <X11/Xlib-xcb.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>
#include <xcb/xfixes.h>

struct queue {
    xcb_special_event_t *events;
    uint32_t eid;
    uint32_t window;
};

static xcb_connection_t *conn_of(void *dpy)
{
    return dpy ? XGetXCBConnection((Display *)dpy) : NULL;
}

static bool geometry(void *user, void *dpy, uint32_t drawable, uint32_t *width, uint32_t *height,
                     uint32_t *depth, uint32_t *root_window, uint32_t *screen_width,
                     uint32_t *screen_height)
{
    xcb_connection_t *c = conn_of(dpy);
    (void)user;
    if (!c)
        return false;
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, drawable), NULL);
    if (!g)
        return false;
    xcb_get_geometry_reply_t *root = xcb_get_geometry_reply(c, xcb_get_geometry(c, g->root), NULL);
    *width = g->width;
    *height = g->height;
    *depth = g->depth;
    *root_window = g->root;
    *screen_width = root ? root->width : 0u;
    *screen_height = root ? root->height : 0u;
    free(root);
    free(g);
    return true;
}

static void *watch(void *user, void *dpy, uint32_t window)
{
    xcb_connection_t *c = conn_of(dpy);
    struct queue *q;
    (void)user;
    if (!c || !(q = calloc(1, sizeof(*q))))
        return NULL;
    q->eid = xcb_generate_id(c);
    q->window = window;
    /* The server takes no XFixes request (present()'s update regions) before the client's first
     * QueryVersion. */
    xcb_xfixes_query_version_reply_t *v = xcb_xfixes_query_version_reply(
        c, xcb_xfixes_query_version(c, XCB_XFIXES_MAJOR_VERSION, XCB_XFIXES_MINOR_VERSION), NULL);
    const bool regions = v && v->major_version >= 2;
    free(v);
    /* The queue first, so no Present event can reach the application's own event stream. */
    q->events = regions ? xcb_register_for_special_xge(c, &xcb_present_id, q->eid, NULL) : NULL;
    if (!q->events) {
        free(q);
        return NULL;
    }
    xcb_generic_error_t *e = xcb_request_check(
        c, xcb_present_select_input_checked(c, q->eid, window,
                                            XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY |
                                                XCB_PRESENT_EVENT_MASK_CONFIGURE_NOTIFY));
    if (e) {
        free(e);
        xcb_unregister_for_special_event(c, q->events);
        free(q);
        return NULL;
    }
    return q;
}

static void unwatch(void *user, void *dpy, uint32_t window, void *queue)
{
    xcb_connection_t *c = conn_of(dpy);
    struct queue *q = queue;
    (void)user;
    if (!q)
        return;
    if (c) {
        /* The window may be gone already: the checked request's error is ours to drop. */
        free(xcb_request_check(c, xcb_present_select_input_checked(c, q->eid, window, 0)));
        xcb_unregister_for_special_event(c, q->events);
    }
    free(q);
}

static uint32_t pixmap_from_fd(void *user, void *dpy, uint32_t window, int fd, uint32_t width,
                               uint32_t height, uint32_t pitch, uint32_t depth)
{
    xcb_connection_t *c = conn_of(dpy);
    (void)user;
    if (!c || width > UINT16_MAX || height > UINT16_MAX || pitch > UINT16_MAX) {
        close(fd);
        return 0;
    }
    const uint32_t pixmap = xcb_generate_id(c);
    /* xcb sends and closes FD with the request. */
    xcb_generic_error_t *e =
        xcb_request_check(c, xcb_dri3_pixmap_from_buffer_checked(
                                 c, pixmap, window, pitch * height, (uint16_t)width,
                                 (uint16_t)height, (uint16_t)pitch, (uint8_t)depth, 32, fd));
    if (e) {
        free(e);
        return 0;
    }
    return pixmap;
}

/* The error (the object is gone already) is ours to drop. */
static void free_checked(void *dpy, uint32_t id,
                         xcb_void_cookie_t (*request)(xcb_connection_t *c, uint32_t id))
{
    xcb_connection_t *c = conn_of(dpy);
    if (c)
        free(xcb_request_check(c, request(c, id)));
}

static void free_pixmap(void *user, void *dpy, uint32_t pixmap)
{
    (void)user;
    free_checked(dpy, pixmap, xcb_free_pixmap_checked);
}

static bool present(void *user, void *dpy, uint32_t window, uint32_t pixmap, int16_t x, int16_t y,
                    uint32_t serial, const struct pb_va_rect *update, uint32_t update_count)
{
    xcb_connection_t *c = conn_of(dpy);
    xcb_rectangle_t rects[PB_VA_PRESENT_MAX_CLIPS];
    uint32_t region = 0;
    (void)user;
    if (!c || update_count > PB_VA_PRESENT_MAX_CLIPS)
        return false;
    if (update_count) {
        for (uint32_t i = 0; i < update_count; i++)
            rects[i] = (xcb_rectangle_t){(int16_t)update[i].x, (int16_t)update[i].y,
                                         (uint16_t)update[i].width, (uint16_t)update[i].height};
        region = xcb_generate_id(c);
        xcb_generic_error_t *e =
            xcb_request_check(c, xcb_xfixes_create_region_checked(c, region, update_count, rects));
        if (e) {
            free(e);
            return false;
        }
    }
    /* A flip shows the whole buffer whatever the update region: a region forces a copy. */
    xcb_generic_error_t *e = xcb_request_check(
        c, xcb_present_pixmap_checked(c, window, pixmap, serial, 0, region, x, y, 0, 0, 0,
                                      region ? XCB_PRESENT_OPTION_COPY : XCB_PRESENT_OPTION_NONE, 0,
                                      0, 0, 0, NULL));
    if (region)
        free(xcb_request_check(c, xcb_xfixes_destroy_region_checked(c, region)));
    if (e) {
        free(e);
        return false;
    }
    return true;
}

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* A round trip, which also reads any queued Present events. */
static bool alive(xcb_connection_t *c, uint32_t window)
{
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, window), NULL);
    free(g);
    return g != NULL;
}

static int next_event(void *user, void *dpy, void *queue, bool block, uint32_t *pixmap,
                      uint32_t *width, uint32_t *height)
{
    xcb_connection_t *c = conn_of(dpy);
    struct queue *q = queue;
    (void)user;
    if (!c || !q)
        return -1;
    /* Another thread of the application may read our events off the shared socket, so poll() alone
     * could miss them: the wait asks the queue at least every 20 ms and checks the window
     * between. */
    const int64_t deadline = block ? now_ms() + PB_VA_PRESENT_WAIT_MS : 0;
    for (;;) {
        xcb_generic_event_t *ev = xcb_poll_for_special_event(c, q->events);
        if (!ev && block) {
            if (xcb_connection_has_error(c) || now_ms() >= deadline)
                return -1;
            struct pollfd p = {.fd = xcb_get_file_descriptor(c), .events = POLLIN};
            (void)poll(&p, 1, 20);
            if (!alive(c, q->window))
                return -1;
            continue;
        }
        if (!ev)
            return xcb_connection_has_error(c) ? -1 : 0;
        const xcb_present_generic_event_t *g = (const xcb_present_generic_event_t *)ev;
        int kind = 0;
        if (g->evtype == XCB_PRESENT_EVENT_IDLE_NOTIFY) {
            *pixmap = ((const xcb_present_idle_notify_event_t *)ev)->pixmap;
            kind = 1;
        } else if (g->evtype == XCB_PRESENT_EVENT_CONFIGURE_NOTIFY) {
            const xcb_present_configure_notify_event_t *cn =
                (const xcb_present_configure_notify_event_t *)ev;
            if (cn->pixmap_flags & 1u /* PresentWindowDestroyed */) {
                free(ev);
                return -1;
            }
            *width = cn->width;
            *height = cn->height;
            kind = 2;
        }
        free(ev);
        if (kind)
            return kind;
    }
}

static xcb_extension_t xv_ext = {"XVideo", 0};

/* The request's sequence number; 0 when the connection failed. */
static unsigned int xv_send(xcb_connection_t *c, uint8_t *bytes, size_t size, bool reply)
{
    struct iovec parts[3]; /* xcb uses the two before the request */
    const xcb_protocol_request_t req = {
        .count = 1, .ext = &xv_ext, .opcode = bytes[1], .isvoid = !reply};
    parts[2] = (struct iovec){.iov_base = bytes, .iov_len = size};
    return xcb_send_request(c, XCB_REQUEST_CHECKED, parts + 2, &req);
}

/* The caller frees the reply; NULL on an error. */
static uint8_t *xv_call(xcb_connection_t *c, uint32_t minor, uint32_t first, uint32_t second)
{
    uint8_t bytes[PB_XV_REQUEST_BYTES];
    const size_t size = pb_xv_request(bytes, minor, first, second);
    const unsigned int seq = xv_send(c, bytes, size, true);
    return seq ? xcb_wait_for_reply(c, seq, NULL) : NULL;
}

/* The X error code; 0 when done. */
static int xv_check(xcb_connection_t *c, uint8_t *bytes, size_t size)
{
    const unsigned int seq = xv_send(c, bytes, size, false);
    xcb_generic_error_t *e = seq ? xcb_request_check(c, (xcb_void_cookie_t){seq}) : NULL;
    const int code = e ? e->error_code : 0;
    free(e);
    return code;
}

static void xv_void(xcb_connection_t *c, uint32_t minor, uint32_t first, uint32_t second)
{
    uint8_t bytes[PB_XV_REQUEST_BYTES];
    const size_t size = pb_xv_request(bytes, minor, first, second);
    (void)xv_check(c, bytes, size); /* the window may be gone: the error is ours to drop */
}

static bool lists_pbs1(xcb_connection_t *c, uint32_t port)
{
    uint8_t *r = xv_call(c, PB_XV_LIST_IMAGE_FORMATS, port, 0);
    const bool found = r && pb_xv_lists_image(r, POULSBACK_PBS1_FOURCC);
    free(r);
    return found;
}

static int xv_open(void *user, void *dpy, uint32_t window, uint32_t root, uint32_t *port,
                   uint32_t *gc)
{
    xcb_connection_t *c = conn_of(dpy);
    uint32_t ports[PB_XV_MAX_PORTS];
    (void)user;
    const xcb_query_extension_reply_t *ext = c ? xcb_get_extension_data(c, &xv_ext) : NULL;
    if (!ext || !ext->present)
        return -1;
    uint8_t *a = xv_call(c, PB_XV_QUERY_ADAPTORS, root, 0);
    const uint32_t count = a ? pb_xv_image_ports(a, ports, PB_XV_MAX_PORTS) : 0;
    free(a);
    uint32_t found = 0;
    for (uint32_t i = 0; i < count && !found; i++)
        if (lists_pbs1(c, ports[i]))
            found = ports[i];
    if (!found)
        return -1;
    const uint32_t id = xcb_generate_id(c);
    xcb_generic_error_t *e = xcb_request_check(c, xcb_create_gc_checked(c, id, window, 0, NULL));
    if (e) {
        free(e);
        return -1;
    }
    *port = found;
    *gc = id;
    return 0;
}

/* The server answers another client's put on a grabbed port with Success and drops the frame; on an
 * ungrabbed port that put would replace our frame. */
static int xv_grab(void *user, void *dpy, uint32_t port, bool grab)
{
    xcb_connection_t *c = conn_of(dpy);
    (void)user;
    if (!c)
        return -1;
    if (!grab) {
        xv_void(c, PB_XV_UNGRAB_PORT, port, XCB_CURRENT_TIME);
        return 0;
    }
    uint8_t *g = xv_call(c, PB_XV_GRAB_PORT, port, XCB_CURRENT_TIME);
    const int result = g ? g[1] : -1; /* xvGrabPortReply.result */
    free(g);
    if (result != 0) /* XvSuccess; else XvAlreadyGrabbed or a failed reply */
        return result < 0 ? -1 : 1;
    return 0;
}

static int xv_put(void *user, void *dpy, uint32_t port, uint32_t gc, uint32_t window,
                  const struct poulsback_pbs1 *image, uint32_t width, uint32_t height,
                  const struct pb_va_rect *src, const struct pb_va_rect *dst)
{
    xcb_connection_t *c = conn_of(dpy);
    uint8_t bytes[PB_XV_PUT_IMAGE_BYTES];
    (void)user;
    if (!c)
        return -1;
    pb_xv_put_image(bytes, port, window, gc, image, width, height, src, dst);
    const int code = xv_check(c, bytes, sizeof(bytes));
    return xcb_connection_has_error(c) ? -1 : code;
}

static void xv_stop(void *user, void *dpy, uint32_t port, uint32_t window)
{
    xcb_connection_t *c = conn_of(dpy);
    (void)user;
    if (c)
        xv_void(c, PB_XV_STOP_VIDEO, port, window);
}

static void xv_close(void *user, void *dpy, uint32_t gc)
{
    (void)user;
    free_checked(dpy, gc, xcb_free_gc_checked);
}

/* The plane cannot blend, so a window with _NET_WM_WINDOW_OPACITY below opaque stays on the 3D
 * path. The window manager sets it on the client's top level, and a compositor may copy it to the
 * frame, so every ancestor below the root is read. */
static bool opaque(void *user, void *dpy, uint32_t window)
{
    static const char name[] = "_NET_WM_WINDOW_OPACITY";
    xcb_connection_t *c = conn_of(dpy);
    (void)user;
    if (!c)
        return false;
    xcb_intern_atom_reply_t *a = xcb_intern_atom_reply(
        c, xcb_intern_atom(c, 1 /* only if it exists */, sizeof(name) - 1u, name), NULL);
    if (!a)
        return false;
    const xcb_atom_t atom = a->atom;
    free(a);
    if (atom == XCB_ATOM_NONE) /* nobody has set it on this server */
        return true;
    for (uint32_t w = window, level = 0; level < 32u; level++) {
        const xcb_get_property_cookie_t pc =
            xcb_get_property(c, 0, w, atom, XCB_ATOM_CARDINAL, 0, 1);
        const xcb_query_tree_cookie_t tc = xcb_query_tree(c, w);
        xcb_get_property_reply_t *p = xcb_get_property_reply(c, pc, NULL);
        xcb_query_tree_reply_t *t = xcb_query_tree_reply(c, tc, NULL);
        uint32_t value = UINT32_MAX;
        if (p && p->format == 32u && xcb_get_property_value_length(p) >= 4)
            memcpy(&value, xcb_get_property_value(p), sizeof(value));
        const bool gone = !t;
        const uint32_t parent = t ? t->parent : 0u, root = t ? t->root : 0u;
        free(p);
        free(t);
        if (gone || value != UINT32_MAX)
            return false;
        if (parent == root || !parent)
            return true;
        w = parent;
    }
    return true;
}

static bool viewable(void *user, void *dpy, uint32_t window)
{
    xcb_connection_t *c = conn_of(dpy);
    (void)user;
    if (!c)
        return false;
    xcb_get_window_attributes_reply_t *a =
        xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, window), NULL);
    const bool shown = a && a->map_state == XCB_MAP_STATE_VIEWABLE;
    free(a);
    return shown;
}

static const struct pb_va_x11_ops xcb_ops = {
    .geometry = geometry,
    .watch = watch,
    .unwatch = unwatch,
    .pixmap_from_fd = pixmap_from_fd,
    .free_pixmap = free_pixmap,
    .present = present,
    .next_event = next_event,
    .xv_open = xv_open,
    .xv_grab = xv_grab,
    .xv_put = xv_put,
    .xv_stop = xv_stop,
    .xv_close = xv_close,
    .opaque = opaque,
    .viewable = viewable,
};

const struct pb_va_x11_ops *pb_va_x11_xcb_ops(void)
{
    return &xcb_ops;
}
